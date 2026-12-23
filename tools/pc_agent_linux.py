"""ServerPanel PC agent for Linux: the same job as pc_agent.py (Windows). Sends this PC's CPU and GPU load and temperature,
RAM use and network rates to the hub every 2 s. Nothing listens on the PC. Readings it can't send (the hub or the network
is down) are kept, up to an hour, and sent when the hub is back, so the graphs have no gap.

Standard library only, and no root: load, RAM and network from /proc and /sys, the CPU temperature from the kernel's
coretemp driver (Intel), the GPU (NVIDIA) from the driver's own library, NVML. The hub's address and the agent's token
come from pc_agent.toml next to this file (template: pc_agent.example.toml); the hub needs  push = true  under [pc] in
hub.toml. When the PC suspends or shuts down, it tells the hub (the panels then show it asleep or off, not offline).
Run by systemd (tools/serverpanel-agent.service, docs/SETUP.md), it logs to the journal.
  python3 tools/pc_agent_linux.py          run
  python3 tools/pc_agent_linux.py --once   print one set of readings and exit
"""
import atexit, ctypes, http.client, json, signal, subprocess, sys, threading, time, tomllib, urllib.parse
from collections import deque
from pathlib import Path

HERE = Path(__file__).resolve().parent


def log(*a):
    print(*a, flush=True)


class Cpu:
    """Load over the time since the last reading, from /proc/stat's counters."""
    def __init__(self):
        self.last = self.times()

    @staticmethod
    def times():
        with open("/proc/stat") as f:
            t = [int(x) for x in f.readline().split()[1:9]]  # user nice system idle iowait irq softirq steal
        return t[3] + t[4], sum(t)

    def load(self):
        (i0, t0), (i1, t1) = self.last, self.times()
        self.last = (i1, t1)
        return round(min(max(100 * (1 - (i1 - i0) / (t1 - t0)), 0), 100), 1) if t1 > t0 else None


def ram():
    with open("/proc/meminfo") as f:
        m = {k: int(v.split()[0]) for k, v in (line.split(":") for line in f)}
    return round(100 * (m["MemTotal"] - m["MemAvailable"]) / m["MemTotal"], 1)


def cpu_temp():
    """The CPU package's temperature. hwmon numbers change between boots, so it's found by name."""
    for label in Path("/sys/class/hwmon").glob("hwmon*/temp*_label"):
        if label.read_text().startswith("Package id"):
            return int(label.with_name(label.name.replace("_label", "_input")).read_text()) / 1000
    raise OSError("no CPU package sensor (coretemp)")


class Net:
    """bit/s since the last reading, summed over the physical adapters (those with a device behind them; a VPN's or
    Docker's traffic crosses a physical one)."""
    def __init__(self, counter):
        self.counter, self.last = counter, None
        self.read()

    def read(self):
        now = time.monotonic()
        n = {p.name: int((p / "statistics" / self.counter).read_text())
             for p in Path("/sys/class/net").iterdir() if (p / "device").exists()}
        last, self.last = self.last, (now, n)
        if not last or now <= last[0]:
            return None
        # per adapter, so one that appears or resets its counter doesn't show as a spike
        return round(8 * sum(max(v - last[1].get(k, v), 0) for k, v in n.items()) / (now - last[0]), 1)


class Nvidia:
    """The first NVIDIA GPU, through NVML. Opened on the first reading, and again after a failed one: at boot the agent
    can be up before the driver."""
    class UTIL(ctypes.Structure):
        _fields_ = [("gpu", ctypes.c_uint), ("memory", ctypes.c_uint)]

    def __init__(self):
        self.lib = self.h = None

    def call(self, name, *args):
        if err := getattr(self.lib, name)(*args):
            self.h = None
            raise OSError(f"{name}: NVML error {err}")

    def open(self):
        if self.h is None:
            self.lib = self.lib or ctypes.CDLL("libnvidia-ml.so.1")
            self.call("nvmlInit_v2")
            h = ctypes.c_void_p()
            self.call("nvmlDeviceGetHandleByIndex_v2", 0, ctypes.byref(h))
            self.h = h
        return self.h

    def load(self):
        u = self.UTIL()
        self.call("nvmlDeviceGetUtilizationRates", self.open(), ctypes.byref(u))
        return float(u.gpu)

    def temp(self):
        t = ctypes.c_uint()
        self.call("nvmlDeviceGetTemperature", self.open(), 0, ctypes.byref(t))  # 0: the GPU's own sensor
        return float(t.value)


def sensors():
    gpu = Nvidia()
    return {"cpu": Cpu().load, "cpu_t": cpu_temp, "gpu": gpu.load, "gpu_t": gpu.temp, "ram": ram,
            "rx_bps": Net("rx_bytes").read, "tx_bps": Net("tx_bytes").read}


_failing = {}  # key -> the error last logged for it, so a sensor that keeps failing logs once


def reading(fns):
    v = {}
    for k, f in fns.items():
        try:
            v[k] = f()
            _failing.pop(k, None)
        except Exception as e:  # one bad sensor reads null; the others and the pushing go on
            v[k] = None
            if _failing.get(k) != repr(e):
                _failing[k] = repr(e)
                log(f"{k}: reading failed ({e!r})")
    return v


def watch_going(going, back):
    """Call going("asleep") before the PC suspends and going("off") before it shuts down, back() when it resumes, from
    logind's signals. A "delay" inhibitor makes logind wait (5 s at most) until the hub has been told."""
    lock = None

    def hold():
        nonlocal lock
        release()
        lock = subprocess.Popen(["systemd-inhibit", "--what=sleep:shutdown", "--mode=delay", "--who=ServerPanel agent",
                                 "--why=Tell the hub the PC is going away", "sleep", "infinity"], stdin=subprocess.DEVNULL)

    def release():
        nonlocal lock
        if lock:
            lock.terminate()
            lock.wait()
            lock = None

    while True:
        mon = None
        try:
            mon = subprocess.Popen(["gdbus", "monitor", "--system", "--dest", "org.freedesktop.login1", "--object-path",
                                    "/org/freedesktop/login1"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True)
            atexit.register(mon.terminate)
            atexit.register(release)
            hold()
            for line in mon.stdout:  # "...Manager.PrepareForSleep (true,)"
                for name, state in (("PrepareForSleep", "asleep"), ("PrepareForShutdown", "off")):
                    if f".{name} (true" in line:
                        try:
                            going(state)
                        finally:
                            release()
                    elif f".{name} (false" in line:
                        back()
                        hold()
        except OSError as e:
            log(f"sleep: can't watch for it ({e}); the hub will show the PC offline instead of asleep")
            return
        finally:
            release()
            if mon:
                mon.terminate()
                mon.wait()
                atexit.unregister(mon.terminate)
                atexit.unregister(release)
        time.sleep(30)  # logind or D-Bus restarted


def main():
    fns = sensors()
    if "--once" in sys.argv:
        time.sleep(1)  # the loads and rates are over this
        return print(json.dumps(reading(fns)))
    try:
        cfg = tomllib.loads((HERE / "pc_agent.toml").read_text(encoding="utf-8"))
        u, token = urllib.parse.urlsplit(cfg["hub"]), cfg["token"]
        if not u.hostname or not token:
            raise ValueError("hub or token is empty")
    except (OSError, KeyError, ValueError) as e:  # TOMLDecodeError is a ValueError
        sys.exit(f"tools/pc_agent.toml: {e!r}: copy pc_agent.example.toml to it and fill it in")
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))  # systemctl stop: run the atexit clean-up
    head = {"Content-Type": "application/json", "Authorization": f"Bearer {token}"}
    buf, lock, wake = deque(maxlen=1800), threading.Lock(), threading.Event()  # an hour of readings
    quiet = 0.0  # no sampling or sending before this time.monotonic() (which stands still while suspended)

    def going(state):
        """Tell the hub the PC is going away, with whatever it hasn't sent yet; on its own connection, quickly. Then keep
        quiet until it's back: a fresh reading would show the PC awake again. A minute at most, if the going is called off."""
        nonlocal quiet
        with lock:
            quiet = time.monotonic() + 60
            batch = list(buf)[:300]
        c = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=1.5)
        try:
            c.request("POST", "/api/v1/pc", json.dumps({"samples": batch, "state": state}), head)
            log(f"told the hub: {state} (HTTP {c.getresponse().status})")
        except (OSError, http.client.HTTPException) as e:
            log(f"couldn't tell the hub {state}: {e}")
        finally:
            c.close()

    def back():
        nonlocal quiet
        quiet = 0.0
    threading.Thread(target=watch_going, args=(going, back), daemon=True).start()

    def sample():  # on the clock's 2 s marks, whatever the sending is doing
        while True:
            time.sleep(2 - time.time() % 2)
            s = [round(time.time(), 2), reading(fns)]
            with lock:
                if time.monotonic() < quiet:
                    continue
                buf.append(s)
            wake.set()
    threading.Thread(target=sample, daemon=True).start()

    conn, down = None, None
    log(f"pushing {', '.join(fns)} to {u.hostname}:{u.port or 80}")
    while True:
        wake.wait()
        wake.clear()
        try:
            while True:
                with lock:
                    batch = [] if time.monotonic() < quiet else list(buf)[:300]  # a long drop's backlog goes in pieces
                if not batch:
                    break
                conn = conn or http.client.HTTPConnection(u.hostname, u.port or 80, timeout=3)
                conn.request("POST", "/api/v1/pc", json.dumps({"samples": batch}, separators=(",", ":")), head)
                r = conn.getresponse()
                body = r.read()
                if r.status != 200:
                    raise ValueError(f"HTTP {r.status}: {body[:120].decode(errors='replace')}")
                last = json.loads(body)["last"]
                with lock:
                    while buf and buf[0][0] <= last:
                        buf.popleft()
                if down:
                    log(f"hub back after {time.time() - down:.0f} s; sent the readings kept meanwhile")
                    down = None
                if len(batch) < 300:
                    break
        except (OSError, http.client.HTTPException, ValueError, KeyError) as e:
            if conn:
                conn.close()
            conn = None
            if not down:
                down = time.time()
                log(f"can't reach the hub ({e}): keeping readings until it's back")


if __name__ == "__main__":
    main()
