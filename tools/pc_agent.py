"""ServerPanel PC agent: sends this PC's CPU and GPU load and temperature, RAM use and network rates to the hub every 2 s, in place of
LibreHardwareMonitor's web server. Nothing listens on the PC. Readings it can't send (the hub or the network is down) are
kept, up to an hour, and sent when the hub is back, so the graphs have no gap.

Windows, standard library only. The CPU temperature needs admin and the PawnIO driver, with PawnIO's IntelMSR.bin module
next to this file (docs/SETUP.md); without them it's left out. The hub's address and the agent's token come from
pc_agent.toml next to this file (template: pc_agent.example.toml); the hub needs  push = true  under [pc] in hub.toml.
When Windows sleeps or shuts down, it tells the hub (the panels then show the PC asleep or off, not offline).
It logs to pc_agent.log next to this file (100 KB, plus one older file).
  python tools/pc_agent.py          run (the scheduled task in docs/SETUP.md starts it at boot)
  python tools/pc_agent.py --once   print one set of readings and exit

Uses PawnIO (https://github.com/namazso/PawnIO, Copyright (C) namazso): its user-mode library PawnIOLib (LGPL-2.1),
called from the installed copy, and its IntelMSR module from https://github.com/namazso/PawnIO.Modules (LGPL-2.1). Neither
is shipped here: install PawnIO from https://pawnio.eu.
"""
import ctypes, http.client, json, logging, logging.handlers, math, sys, threading, time, tomllib, urllib.parse
from collections import deque
from ctypes import byref, c_double, c_size_t, c_uint32, c_ulonglong, c_void_p, c_wchar_p
from pathlib import Path

HERE = Path(__file__).resolve().parent
k32 = ctypes.WinDLL("kernel32")
LOG = logging.getLogger("pc_agent")
KEEP = []  # ctypes callbacks Windows holds on to: they must outlive main()


def log(*a):
    LOG.info(" ".join(str(x) for x in a))


def log_setup(to_file):
    fmt = logging.Formatter("%(asctime)s %(message)s", "%Y-%m-%d %H:%M:%S")
    handlers = [logging.StreamHandler(sys.stdout)] if sys.stdout else []
    if to_file:
        handlers.append(logging.handlers.RotatingFileHandler(HERE / "pc_agent.log", maxBytes=100_000, backupCount=1,
                                                             encoding="utf-8"))
    for h in handlers:
        h.setFormatter(fmt)
        LOG.addHandler(h)
    LOG.setLevel(logging.INFO)
    sys.excepthook = lambda t, v, tb: LOG.error("crashed", exc_info=(t, v, tb))
    threading.excepthook = lambda a: LOG.error(f"{a.thread.name} crashed", exc_info=(a.exc_type, a.exc_value, a.exc_traceback))


class Cpu:
    """Load over the time since the last reading, from the system's idle/kernel/user times (kernel includes idle)."""
    def __init__(self):
        self.last = self.times()

    @staticmethod
    def times():
        i, k, u = c_ulonglong(), c_ulonglong(), c_ulonglong()
        k32.GetSystemTimes(byref(i), byref(k), byref(u))
        return i.value, k.value + u.value

    def load(self):
        (i0, t0), (i1, t1) = self.last, self.times()
        self.last = (i1, t1)
        return round(100 * (1 - (i1 - i0) / (t1 - t0)), 1) if t1 > t0 else None


def ram():
    class MEM(ctypes.Structure):
        _fields_ = [("len", c_uint32), ("load", c_uint32)] + [(n, c_ulonglong) for n in
                    ("total", "avail", "pagetotal", "pageavail", "virttotal", "virtavail", "extavail")]
    m = MEM(len=ctypes.sizeof(MEM))
    k32.GlobalMemoryStatusEx(byref(m))
    return round(100 * (m.total - m.avail) / m.total, 1)


class PdhSum:
    """A Windows performance counter summed over its instances (a rate, over the time since the last reading). The GPU's
    "3D" load, as Task Manager shows it: every process's 3D engine counter. The network: every physical adapter
    (Windows lists no virtual ones, such as Tailscale's, under Network Interface; their traffic crosses a physical one)."""
    class ITEM(ctypes.Structure):
        _fields_ = [("name", c_wchar_p), ("status", c_uint32), ("value", c_double)]

    def __init__(self, path):
        self.pdh = ctypes.WinDLL("pdh")
        self.pdh.PdhGetFormattedCounterArrayW.restype = c_uint32
        self.q, self.c = c_void_p(), c_void_p()
        if self.pdh.PdhOpenQueryW(None, 0, byref(self.q)) or self.pdh.PdhAddEnglishCounterW(self.q, path, 0, byref(self.c)):
            raise OSError(f"no counter {path}")
        self.pdh.PdhCollectQueryData(self.q)  # a rate: the first reading only starts it

    def read(self):
        self.pdh.PdhCollectQueryData(self.q)
        size, n = c_uint32(0), c_uint32(0)
        if self.pdh.PdhGetFormattedCounterArrayW(self.c, 0x200, byref(size), byref(n), None) != 0x800007D2:  # MORE_DATA
            return 0.0  # no instances (no process using the 3D engine)
        buf = ctypes.create_string_buffer(size.value)
        if self.pdh.PdhGetFormattedCounterArrayW(self.c, 0x200, byref(size), byref(n), buf):
            return None
        items = ctypes.cast(buf, ctypes.POINTER(self.ITEM))
        return sum(items[i].value for i in range(n.value) if items[i].status in (0, 1))


class GpuTemp:
    """The GPU temperature Task Manager shows: the graphics kernel's adapter performance data (WDDM 2.4+, any vendor),
    from the first adapter that reports it. NVIDIA's own library (nvml.dll) gives the same number but costs ~20 MB."""
    class ADAPTER(ctypes.Structure):
        _fields_ = [("h", c_uint32), ("luid", c_uint32 * 2), ("sources", c_uint32),
                    ("precise", c_uint32)]

    class ENUM(ctypes.Structure):
        _fields_ = [("n", c_uint32), ("p", c_void_p)]

    class QUERY(ctypes.Structure):
        _fields_ = [("h", c_uint32), ("type", c_uint32), ("data", c_void_p), ("size", c_uint32)]

    class PERF(ctypes.Structure):  # D3DKMT_ADAPTER_PERFDATA; Temperature in tenths of a degree
        _fields_ = [("index", c_uint32)] + [(n, c_ulonglong) for n in ("memf", "maxmemf", "maxmemfoc", "membw", "pciebw")] + \
                   [("fan", c_uint32), ("power", c_uint32), ("temp", c_ulonglong)]

    def __init__(self):
        self.gdi = ctypes.WinDLL("gdi32")
        e = self.ENUM()
        self.gdi.D3DKMTEnumAdapters2(byref(e))
        adapters = (self.ADAPTER * e.n)()
        e.p = ctypes.cast(adapters, c_void_p)
        if self.gdi.D3DKMTEnumAdapters2(byref(e)):
            raise OSError("no graphics adapters")
        self.h = next((a.h for a in adapters[:e.n] if self.query(a.h) is not None), None)
        if self.h is None:
            raise OSError("no adapter reports a temperature")

    def query(self, h):
        p = self.PERF()
        q = self.QUERY(h, 62, ctypes.cast(byref(p), c_void_p), ctypes.sizeof(p))  # KMTQAITYPE_ADAPTERPERFDATA
        return None if self.gdi.D3DKMTQueryAdapterInfo(byref(q)) or not p.temp else p.temp / 10

    def read(self):
        return self.query(self.h)


class CpuTemp:
    """Intel package temperature from its thermal MSRs, read through the PawnIO driver and its signed IntelMSR module
    (what LibreHardwareMonitor does): TjMax (MSR 0x1A2, bits 23:16) minus the package's distance to it (0x1B1, 22:16)."""
    def __init__(self):
        self.lib = ctypes.WinDLL(r"C:\Program Files\PawnIO\PawnIOLib.dll")
        self.h = c_void_p()
        if self.lib.pawnio_open(byref(self.h)):
            raise OSError("PawnIO refused (not running as admin?)")
        blob = (HERE / "IntelMSR.bin").read_bytes()
        if self.lib.pawnio_load(self.h, blob, len(blob)):
            raise OSError("PawnIO didn't load IntelMSR.bin")
        self.tjmax = (self.msr(0x1A2) >> 16) & 0xFF

    def msr(self, index):
        inp, out, n = (c_ulonglong * 1)(index), (c_ulonglong * 1)(), c_size_t()
        if self.lib.pawnio_execute(self.h, b"ioctl_read_msr", inp, 1, out, 1, byref(n)):
            raise OSError(f"MSR {index:#x} read failed")
        return out[0]

    def read(self):
        return float(self.tjmax - ((self.msr(0x1B1) >> 16) & 0x7F))


def sensors():
    """{key: () -> value} for every reading this PC can give; a missing one is logged and left out (null on the hub)."""
    out, cpu = {}, Cpu()
    out |= {"cpu": cpu.load, "ram": ram}

    def pdh(path, scale, cap=None):  # None stays None (a failed read)
        p = PdhSum(path)
        return lambda: None if (v := p.read()) is None else round(min(v * scale, cap or math.inf), 1)
    makers = {"gpu": lambda: pdh(r"\GPU Engine(*engtype_3D)\Utilization Percentage", 1, 100.0),
              "gpu_t": lambda: GpuTemp().read, "cpu_t": lambda: CpuTemp().read,
              "rx_bps": lambda: pdh(r"\Network Interface(*)\Bytes Received/sec", 8),  # bit/s, like the NAS's
              "tx_bps": lambda: pdh(r"\Network Interface(*)\Bytes Sent/sec", 8)}
    for key, make in makers.items():
        try:
            out[key] = make()
        except OSError as e:
            log(f"{key}: off ({e})")
    return out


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


def on_going(say):
    """Call say("asleep") as Windows suspends and say("off") as it shuts down. Windows gives a suspending process about
    2 s, and at shutdown the network may already be gone: best effort. A shutdown with Fast Startup hibernates instead,
    so it counts as asleep."""
    cb_t = ctypes.WINFUNCTYPE(c_uint32, c_void_p, c_uint32, c_void_p)

    class SUBSCRIBE(ctypes.Structure):
        _fields_ = [("callback", cb_t), ("context", c_void_p)]

    def power(context, kind, setting):
        if kind == 4:  # PBT_APMSUSPEND
            say("asleep")
        return 0
    ctrl_t = ctypes.WINFUNCTYPE(ctypes.c_int, c_uint32)

    def ctrl(event):
        if event == 6:  # CTRL_SHUTDOWN_EVENT (a SYSTEM task gets it; an interactive run doesn't)
            say("off")
        return 0  # then the usual handling
    sub, h = SUBSCRIBE(cb_t(power), None), c_void_p()
    KEEP.extend([sub, ctrl_t(ctrl)])
    if ctypes.WinDLL("powrprof").PowerRegisterSuspendResumeNotification(2, byref(sub), byref(h)):  # DEVICE_NOTIFY_CALLBACK
        log("sleep: can't watch for it (the hub will show the PC offline instead of asleep)")
    k32.SetConsoleCtrlHandler(KEEP[-1], True)


def main():
    once = "--once" in sys.argv
    log_setup(not once)
    fns = sensors()
    if once:
        time.sleep(1)  # the loads are rates over this
        return print(json.dumps(reading(fns)))
    try:
        cfg = tomllib.loads((HERE / "pc_agent.toml").read_text(encoding="utf-8"))
        u, token = urllib.parse.urlsplit(cfg["hub"]), cfg["token"]
    except (OSError, KeyError, tomllib.TOMLDecodeError) as e:
        LOG.error(f"tools/pc_agent.toml: {e!r}: copy pc_agent.example.toml to it and fill it in")
        sys.exit(1)
    head = {"Content-Type": "application/json", "Authorization": f"Bearer {token}"}
    buf, lock, wake = deque(maxlen=1800), threading.Lock(), threading.Event()  # an hour of readings

    def say(state):
        """Tell the hub the PC is going away, with whatever it hasn't sent yet; on its own connection, quickly."""
        with lock:
            batch = list(buf)[:300]
        c = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=1.5)
        try:
            c.request("POST", "/api/v1/pc", json.dumps({"samples": batch, "state": state}), head)
            log(f"told the hub: {state} (HTTP {c.getresponse().status})")
        except (OSError, http.client.HTTPException) as e:
            log(f"couldn't tell the hub {state}: {e}")
        finally:
            c.close()
    on_going(say)

    def sample():  # on the clock's 2 s marks, whatever the sending is doing
        while True:
            time.sleep(2 - time.time() % 2)
            with lock:
                buf.append([round(time.time(), 2), reading(fns)])
            wake.set()
    threading.Thread(target=sample, daemon=True).start()

    conn, down = None, None
    log(f"pushing {', '.join(fns)} to {u.hostname}:{u.port}")
    while True:
        wake.wait()
        wake.clear()
        try:
            while True:
                with lock:
                    batch = list(buf)[:300]  # a long drop's backlog goes in pieces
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
