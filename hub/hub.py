#!/usr/bin/env python3
"""ServerPanel hub: polls the PC, the NAS, the printer, the router and the Pi-holes once for every panel, keeps their history,
serves it over HTTP.

Standard library only. Design: docs/HUB.md. Run:  python hub.py --config /config/hub.toml
Self-check:  python hub.py --selftest
"""
import argparse, base64, email.utils, hashlib, hmac, http.client, json, math, os, re, shutil, socket, sqlite3, ssl, sys, threading, time, tomllib
import urllib.error, urllib.parse, urllib.request
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

VERSION = "0.11.0"
STARTED = time.time()
STEP = 5          # s between router traffic readings (lined up with the clock)
RATE_WINDOW = 15  # s: speeds are taken over at least this (the meter moves in whole MB above 10 GB)
SMOOTH = 0.35     # moving average on the speeds: a flowing chart rather than exact accounting
UNIT = 1e5        # chart arrays are in 100 kb/s


def log(*a):
    print(time.strftime("%Y-%m-%d %H:%M:%S"), *a, flush=True)


class Source:
    """What every poller shares: up/down, last success, last error (shown on the panels' status lines)."""
    def __init__(self, name):
        self.name, self.ok_at, self.error = name, 0.0, "Starting"

    def good(self):
        self.ok_at, self.error = time.time(), ""

    def bad(self, msg):
        if msg != self.error:
            log(f"{self.name}: {msg}")
        self.error = msg

    def up(self, max_age):
        return not self.error and time.time() - self.ok_at < max_age

    def health(self):
        return {"name": self.name, "up": not self.error, "last_ok": int(self.ok_at), "error": self.error}


# ---------- history (SQLite) ----------
class Store:
    def __init__(self, path):
        self.db = sqlite3.connect(path, check_same_thread=False)
        self.lock = threading.Lock()
        with self.lock, self.db:
            self.db.execute("PRAGMA journal_mode=WAL")
            self.db.execute("CREATE TABLE IF NOT EXISTS speed (ts INTEGER PRIMARY KEY, down REAL, up REAL)")
            self.db.execute("CREATE TABLE IF NOT EXISTS speed_min (ts INTEGER PRIMARY KEY, down REAL, up REAL, "
                            "down_max REAL, up_max REAL)")
            self.db.execute("CREATE TABLE IF NOT EXISTS pihole_10m (ts INTEGER, inst TEXT, total INTEGER, "
                            "blocked INTEGER, PRIMARY KEY (ts, inst))")
            self.db.execute("CREATE TABLE IF NOT EXISTS pihole_min (ts INTEGER, inst TEXT, total INTEGER, "
                            "blocked INTEGER, PRIMARY KEY (ts, inst))")
            self.db.execute("CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT)")
            self.db.execute("CREATE TABLE IF NOT EXISTS prints (start INTEGER, end INTEGER PRIMARY KEY, state TEXT, "
                            "layers INTEGER, name TEXT)")
            self.db.execute("CREATE TABLE IF NOT EXISTS stats_min (ts INTEGER, grp TEXT, key TEXT, avg REAL, max REAL, "
                            "PRIMARY KEY (grp, ts, key))")

    def get(self, k):
        r = self.q("SELECT v FROM kv WHERE k = ?", (k,))
        return r[0][0] if r else None

    def put(self, k, v):
        self.q("INSERT OR REPLACE INTO kv VALUES (?, ?)", (k, v))

    def q(self, sql, args=()):
        with self.lock, self.db:
            return self.db.execute(sql, args).fetchall()

    def speed(self, ts, down, up):
        self.q("INSERT OR REPLACE INTO speed VALUES (?, ?, ?)", (ts, down, up))
        if ts % 60 == 0:  # a minute is complete: its average and peak, for the 7-day view
            self.q("INSERT OR REPLACE INTO speed_min SELECT ? - 60, AVG(down), AVG(up), MAX(down), MAX(up) FROM speed "
                   "WHERE ts > ? - 60 AND ts <= ? HAVING COUNT(*) > 0", (ts, ts - 60, ts))

    def prune(self, now):
        self.q("DELETE FROM speed WHERE ts < ?", (now - 48 * 3600,))
        self.q("DELETE FROM speed_min WHERE ts < ?", (now - 90 * 86400,))
        self.q("DELETE FROM pihole_10m WHERE ts < ?", (now - 90 * 86400,))
        self.q("DELETE FROM pihole_min WHERE ts < ?", (now - 48 * 3600,))

    def speed_window(self, window, now):
        """Slots oldest first, in 100 kb/s; -1 = no reading (the hub was down). end = the last slot's time."""
        step, n, table = {"5m": (5, 61, "speed"), "1h": (60, 60, "speed"), "24h": (600, 144, "speed"),
                          "7d": (3600, 168, "speed_min")}[window]
        end = int(now) // step * step
        start = end - (n - 1) * step
        if table == "speed":
            rows = self.q("SELECT (ts - ?) / ? AS s, AVG(down), AVG(up), MAX(down), MAX(up) FROM speed "
                          "WHERE ts > ? AND ts <= ? GROUP BY s", (start - step + 1, step, start - step, end))
            # a slot holds the readings in (t - step, t]
        else:
            rows = self.q("SELECT (ts - ?) / ? AS s, AVG(down), AVG(up), MAX(down_max), MAX(up_max) FROM speed_min "
                          "WHERE ts >= ? AND ts < ? GROUP BY s", (start - step, step, start - step, end))
        down, up = [-1] * n, [-1] * n
        pd = pu = 0.0
        for s, d, u, dm, um in rows:
            if 0 <= s < n:
                down[s], up[s] = round(d / UNIT), round(u / UNIT)
                pd, pu = max(pd, dm), max(pu, um)
        return {"step_s": step, "end": end, "down": down, "up": up, "peak_down": round(pd / UNIT), "peak_up": round(pu / UNIT)}


    def queries_window(self, window, now):
        """Pi-hole queries, all instances added, oldest first; -1 = no count for that slot. 1h: the hub's own
        per-minute counts; 12h / 24h: Pi-hole's 10-minute history."""
        if window == "1h":
            end = int(now - 15) // 60 * 60  # the minute just ended may still be on its way (counted every 10 s)
            rows = dict((ts, (t, b)) for ts, t, b in self.q(
                "SELECT ts, SUM(total), SUM(blocked) FROM pihole_min WHERE ts > ? AND ts <= ? GROUP BY ts", (end - 3600, end)))
            slots = [rows.get(t, (-1, -1)) for t in range(end - 59 * 60, end + 1, 60)]
            return {"slot_min": 1, "end": end, "total": [t for t, _ in slots], "blocked": [b for _, b in slots]}
        n = 72 if window == "12h" else 144
        rows = self.q("SELECT ts, SUM(total), SUM(blocked) FROM pihole_10m GROUP BY ts ORDER BY ts DESC LIMIT ?", (n,))[::-1]
        return {"slot_min": 10, "end": rows[-1][0] if rows else 0, "total": [r[1] for r in rows], "blocked": [r[2] for r in rows]}


# ---------- the router: Netgear SOAP over HTTPS ----------
class RateMeter:
    """Speeds from the traffic meter's MB-today counters: over at least RATE_WINDOW s, then a moving average."""
    def __init__(self):
        self.rd, self.down, self.up = [], math.nan, math.nan

    def add(self, t, down_mb, up_mb):
        if self.rd and (down_mb < self.rd[-1][1] or up_mb < self.rd[-1][2] or t - self.rd[-1][0] > 90):
            self.rd, self.down, self.up = [], math.nan, math.nan  # a new day (the meter restarts) or a long gap
        self.rd = (self.rd + [(t, down_mb, up_mb)])[-8:]
        old = next((r for r in reversed(self.rd[:-1]) if t - r[0] >= RATE_WINDOW), self.rd[0])
        if old is self.rd[-1]:
            return False
        s = t - old[0]
        d, u = (down_mb - old[1]) * 8388608 / s, (up_mb - old[2]) * 8388608 / s  # MB here is 2^20 bytes
        fresh = math.isnan(self.down)
        self.down = d if fresh else self.down + SMOOTH * (d - self.down)
        self.up = u if fresh else self.up + SMOOTH * (u - self.up)
        return True


def tag(x, name):
    m = re.search(f"<{name}>([^<]*)</", x)
    return m.group(1) if m else ""


def pin_check(store, name, pin, der, section=None, key="cert"):
    """Trust on first use for a self-signed certificate: remember its SHA-256, then refuse a different one before any
    password is sent (pin = the one hub.toml accepts instead: `key` under [section])."""
    fp = hashlib.sha256(der).hexdigest()
    want = pin or store.get(f"{name}_cert")
    if not want:
        store.put(f"{name}_cert", fp)
        log(f"{name}: certificate pinned, sha256 {fp}")
    elif fp != want:
        log(f"{name}: certificate changed to sha256 {fp}: refusing to log in. If it really has a new one (a reset or "
            f"firmware update), put  {key} = \"{fp}\"  under [{section or name}] in hub.toml and restart.")
        raise RuntimeError(f"{name.capitalize()} certificate changed")


class Router(Source):
    def __init__(self, cfg, store):
        super().__init__("router")
        self.host, self.password, self.store = cfg["host"], cfg["password"], store
        self.pin = cfg.get("cert", "").lower().replace(":", "")  # set in hub.toml to accept a new certificate
        # The router's certificate is self-signed, so it can't be verified the usual way: it is pinned instead. The
        # first connection remembers its SHA-256 (trust on first use); after that a different certificate is refused
        # before the password is sent, so a device on the LAN posing as the router doesn't get it.
        self.ctx = ssl.create_default_context()
        self.ctx.check_hostname, self.ctx.verify_mode = False, ssl.CERT_NONE
        self.cookie = ""
        self.meter = RateMeter()
        self.today_down = self.today_up = math.nan
        self.cpu = self.mem = -1
        self.devices = []  # {"name", "ip", "link", "signal"}

    def soap(self, service, method, params=""):
        """The SOAP ResponseCode (0 = fine, 401 = not logged in) and the reply. Logs in again on a 401."""
        for attempt in range(2):
            body = ('<?xml version="1.0" encoding="utf-8" ?><SOAP-ENV:Envelope '
                    'xmlns:SOAP-ENV="http://schemas.xmlsoap.org/soap/envelope/"><SOAP-ENV:Header>'
                    '<SessionID>A7D88AE69687E58D9A00</SessionID></SOAP-ENV:Header><SOAP-ENV:Body>'
                    f'<M1:{method} xmlns:M1="urn:NETGEAR-ROUTER:service:{service}:1">{params}</M1:{method}>'
                    '</SOAP-ENV:Body></SOAP-ENV:Envelope>')
            reply = self.post(body, {"SOAPAction": f"urn:NETGEAR-ROUTER:service:{service}:1#{method}",
                                     "Content-Type": "text/xml;charset=utf-8", "User-Agent": "SOAP Toolkit 3.0"})
            code = int(tag(reply, "ResponseCode") or -1)
            if code != 401 or method == "SOAPLogin" or attempt:
                return code, reply
            pw = self.password.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
            login, _ = self.soap("DeviceConfig", "SOAPLogin", f"<Username>admin</Username><Password>{pw}</Password>")
            if login != 0:
                raise RuntimeError(f"Router login refused ({login})")

    def post(self, body, headers):
        c = http.client.HTTPSConnection(self.host, 443, timeout=10, context=self.ctx)
        try:
            c.connect()
            self.check(c.sock.getpeercert(binary_form=True))
            if self.cookie:
                headers["Cookie"] = self.cookie
            c.request("POST", "/soap/server_sa/", body.encode(), headers)
            r = c.getresponse()
            if r.getheader("Set-Cookie"):
                self.cookie = r.getheader("Set-Cookie").split(";")[0]
            return r.read().decode("utf-8", "replace")
        finally:
            c.close()

    def check(self, der):
        pin_check(self.store, "router", self.pin, der)

    def traffic(self, slot):
        code, r = self.soap("DeviceConfig", "GetTrafficMeterStatistics")
        if code != 0:
            raise RuntimeError(f"Router traffic meter: {code}")
        self.today_down, self.today_up = float(tag(r, "NewTodayDownload") or "nan"), float(tag(r, "NewTodayUpload") or "nan")
        if self.meter.add(time.monotonic(), self.today_down, self.today_up):
            self.store.speed(slot, self.meter.down, self.meter.up)

    def system(self):
        code, r = self.soap("DeviceInfo", "GetSystemInfo")
        if code == 0:
            self.cpu = int(tag(r, "NewCPUUtilization") or -1)
            self.mem = int(tag(r, "NewMemoryUtilization") or -1)

    def attached(self):
        code, r = self.soap("DeviceInfo", "GetAttachDevice2")
        if code != 0:
            return
        devs = []
        for d in re.findall(r"<Device>(.*?)</Device>", r, re.S):
            link = tag(d, "ConnectionType")
            wired = link.lower() == "wired"
            devs.append({"name": tag(d, "Name"), "ip": tag(d, "IP"), "link": link,
                         "signal": -1 if wired else int(tag(d, "SignalStrength") or 0)})
        self.devices = devs

    def run(self):
        while True:
            slot = math.ceil(time.time() / STEP) * STEP  # lined up with the clock, so every reading has its slot
            time.sleep(max(0, slot - time.time()))
            try:
                self.traffic(slot)
                if slot % 30 == 0 or self.cpu < 0:
                    self.system()
                if slot % 60 == 0 or not self.devices:
                    self.attached()
                self.good()
            except OSError as e:
                self.bad("No answer from the router")
                log(f"router: {e}")
            except Exception as e:
                self.bad(str(e)[:47])
            if slot % 3600 == 0:
                self.store.prune(slot)


# ---------- Pi-hole 6: plain HTTP, app password -> session id ----------
class PiHole(Source):
    def __init__(self, cfg, store, n):
        super().__init__(f"pihole {n}")  # not the address: the health page needs no token
        self.url, self.password, self.store = cfg["url"].rstrip("/"), cfg.get("password", ""), store
        self.sid, self.lock = "", threading.Lock()
        self.last_min = 0
        self.offset = 0.0  # its clock minus the hub's, from its Date header: hosts' clocks can be minutes apart
        self.queries = self.blocked = self.clients = 0
        self.blocking, self.paused_s = True, 0
        self.top = []      # [(domain, count)]
        self.cl = []       # [(ip, name, count)]

    def call(self, method, path, body=None):
        with self.lock:
            for attempt in range(2):
                req = urllib.request.Request(self.url + path, None if body is None else json.dumps(body).encode(),
                                             {"X-FTL-SID": self.sid, "Content-Type": "application/json"}, method=method)
                try:
                    with urllib.request.urlopen(req, timeout=5) as resp:
                        if resp.headers.get("Date"):
                            self.offset = email.utils.parsedate_to_datetime(resp.headers["Date"]).timestamp() - time.time()
                        return json.load(resp)
                except urllib.error.HTTPError as e:
                    if e.code != 401 or attempt or not self.password:
                        raise RuntimeError(f"Pi-hole {path.split('?')[0]}: HTTP {e.code}")
                # no session yet, or it expired: log in and ask again
                req = urllib.request.Request(self.url + "/api/auth", json.dumps({"password": self.password}).encode(),
                                             {"Content-Type": "application/json"}, method="POST")
                try:
                    self.sid = json.load(urllib.request.urlopen(req, timeout=5))["session"]["sid"] or ""
                except (urllib.error.HTTPError, KeyError, TypeError):
                    self.sid = ""
                if not self.sid:
                    raise RuntimeError("Pi-hole login refused")

    def summary(self):
        s = self.call("GET", "/api/stats/summary")
        self.queries, self.blocked = s["queries"]["total"], s["queries"]["blocked"]
        self.clients = s["clients"]["active"]
        b = self.call("GET", "/api/dns/blocking")
        self.blocking = b.get("blocking") != "disabled"
        self.paused_s = 0 if self.blocking else int(b.get("timer") or 0)

    def tops(self):
        d = self.call("GET", "/api/stats/top_domains?blocked=true&count=10")
        self.top = [(x["domain"], x["count"]) for x in d.get("domains", [])]
        c = self.call("GET", "/api/stats/top_clients?count=40")
        self.cl = [(x["ip"], x.get("name") or x["ip"], x["count"]) for x in c.get("clients", [])]

    def history(self):
        h = self.call("GET", "/api/history").get("history", [])
        rows = [(int(x["timestamp"]), self.url, x["total"], x["blocked"]) for x in h]
        with self.store.lock, self.store.db:
            self.store.db.executemany("INSERT OR REPLACE INTO pihole_10m VALUES (?, ?, ?, ?)", rows)

    # Pi-hole's blocked statuses (FTL's query status names)
    BLOCKED = {"GRAVITY", "REGEX", "DENYLIST", "EXTERNAL_BLOCKED_IP", "EXTERNAL_BLOCKED_NULL", "EXTERNAL_BLOCKED_NXRA",
               "EXTERNAL_BLOCKED_EDE15", "GRAVITY_CNAME", "REGEX_CNAME", "DENYLIST_CNAME", "SPECIAL_DOMAIN"}

    def minute(self):
        """The queries of the minute just ended: Pi-hole's history only has 10-minute slots, too coarse for the 1 h
        graph. Counted from /api/queries for that minute (its total, and the blocked statuses in the list)."""
        m = int(time.time() + self.offset) // 60 * 60  # by the Pi-hole's clock: its queries carry its timestamps
        if m == self.last_min:
            return
        self.last_min = m
        q = self.call("GET", f"/api/queries?from={m - 60}&until={m - 0.001}&length=2000")
        blocked = sum(x.get("status") in self.BLOCKED for x in q.get("queries", []))
        ts = round((m - self.offset) / 60) * 60  # filed under the hub's minute, so the Pi-holes' counts line up
        self.store.q("INSERT OR REPLACE INTO pihole_min VALUES (?, ?, ?, ?)", (ts, self.url, q.get("recordsFiltered", 0), blocked))

    def set_blocking(self, seconds):
        body = {"blocking": seconds == 0}
        if seconds:
            body["timer"] = seconds
        self.call("POST", "/api/dns/blocking", body)
        log(f"{self.name}: {'pause ' + str(seconds) + ' s' if seconds else 'resume'}")
        self.summary()

    def run(self):
        n = 0
        while True:
            try:
                self.summary()
                if n % 6 == 0:
                    self.tops()
                if n % 60 == 0:
                    self.history()
                self.minute()
                self.good()
                n += 1
            except (OSError, urllib.error.URLError, ValueError):
                self.bad("No answer from Pi-hole")
                n = 0
            except Exception as e:
                self.bad(str(e)[:47])
                n = 0
            time.sleep(10)


# ---------- server stats: the PC (LibreHardwareMonitor), the NAS (Glances, the Unraid API) ----------
def get_json(url, body=None, headers=None):
    req = urllib.request.Request(url, None if body is None else json.dumps(body).encode(),
                                 {"Content-Type": "application/json", **(headers or {})})
    with urllib.request.urlopen(req, timeout=4) as resp:
        return json.load(resp)


def num(v):
    """A reading as a float, None when missing (GraphQL BigInts arrive as strings)."""
    try:
        f = float(v)
        return None if math.isnan(f) else f
    except (TypeError, ValueError):
        return None


class Poller(Source):
    """A source polled every `step` seconds, lined up with the clock."""
    step, down = 2, "No answer"

    def run(self):
        while True:
            try:
                self.poll()
                self.good()
            except (OSError, ValueError):  # no connection, timeouts, HTTP errors, bad JSON
                self.bad(self.down)
            except Exception as e:
                self.bad(str(e)[:47])
            time.sleep(self.step - time.time() % self.step)


class PC(Poller):
    KEYS = ("cpu", "cpu_t", "gpu", "gpu_t", "ram", "rx_bps", "tx_bps")  # rx/tx: bit/s, from the agent (no LHM sensor IDs)
    down = "No answer from LibreHardwareMonitor"

    def __init__(self, cfg):
        super().__init__("pc")
        self.url, self.ids = cfg["url"].rstrip("/"), {k: cfg.get(k, "") for k in self.KEYS}
        self.v = dict.fromkeys(self.KEYS)

    def poll(self):
        for k, sid in self.ids.items():
            if not sid:
                continue
            try:
                self.v[k] = num(get_json(f"{self.url}/Sensor?action=Get&id={urllib.parse.quote(sid)}").get("value"))
            except urllib.error.HTTPError:
                self.v[k] = None  # a wrong sensor ID only blanks that reading


class PCPush(Source):
    """The PC's readings as tools/pc_agent.py pushes them (POST /api/v1/pc, [pc] push = true): no port open on the PC.
    The agent keeps what it couldn't send through a network drop and sends it late, oldest first, so those readings go
    into the history at their own times (StatsHistory.add) and the graphs have no gap."""
    KEYS = PC.KEYS

    AWAY = {"asleep": "PC asleep", "off": "PC shut down"}

    def __init__(self):
        super().__init__("pc")
        self.v, self.last, self.lock = dict.fromkeys(self.KEYS), 0.0, threading.Lock()
        self.away = ""  # "asleep" / "off": the agent said so on its way out; cleared by the next fresh reading
        self.error = "Waiting for tools/pc_agent.py"

    def run(self):
        while True:
            time.sleep(5)
            if self.ok_at and time.time() - self.ok_at > 10 and not self.away:
                self.bad("No readings from tools/pc_agent.py")

    def post(self, body, now):
        """A push's new readings, [(time, {key: value})]. The agent resends whatever wasn't acknowledged (self.last, in
        its own clock): older ones are skipped. Times are capped at the hub's clock and kept rising, since the history
        needs them in order; readings over an hour old (its in-memory span) are dropped but still acknowledged."""
        out, last = [], self.last
        for t, vals in sorted(((float(s[0]), s[1]) for s in body["samples"]), key=lambda s: s[0]):
            if t <= last:
                continue
            last, at = t, min(t, now)
            if at >= now - 3600 and (not out or at > out[-1][0]):
                out.append((at, {k: num(vals.get(k)) for k in self.KEYS}))
        state = body.get("state", "")
        if state and state not in self.AWAY:
            raise ValueError("state")
        self.last = last  # only once the whole body read right
        if out and now - out[-1][0] < 10:
            self.v, self.away = out[-1][1], ""
            self.good()
        if state:  # after the samples: they're from before it went
            self.away = state
            self.bad(self.AWAY[state])
        return out


class NAS(Poller):
    """Glances: load and memory every 2 s, the network rate from its byte counters, temperatures and the GPU every 6 s."""
    down = "No answer from Glances"

    def __init__(self, cfg):
        super().__init__("nas")
        self.url = cfg["glances"].rstrip("/") + "/api/5/"
        self.iface, self.temp_label = cfg.get("iface", "eth0"), cfg.get("cpu_temp_label", "")
        self.v = dict.fromkeys(("cpu", "cpu_t", "gpu", "gpu_t", "ram", "rx_bps", "tx_bps"))
        self.last, self.n = None, 0  # (time, rx bytes, tx bytes) of the last network reading

    def poll(self):
        q = get_json(self.url + "quicklook")
        self.v |= {"cpu": num(q.get("cpu")), "ram": num(q.get("mem"))}
        n = get_json(self.url + "network/interface_name/value/" + urllib.parse.quote(self.iface))[self.iface][0]
        now, rx, tx = time.time(), n["bytes_recv_cumul"], n["bytes_sent_cumul"]
        if self.last and rx >= self.last[1] and tx >= self.last[2] and now - self.last[0] >= 0.5:  # not after a reset
            dt = now - self.last[0]
            self.v |= {"rx_bps": (rx - self.last[1]) * 8 / dt, "tx_bps": (tx - self.last[2]) * 8 / dt}
        self.last = (now, rx, tx)
        self.n += 1
        if self.n % 3 != 1:
            return
        temps = [x for x in get_json(self.url + "sensors").get("data", []) if x.get("type") == "temperature_core"]
        mine = [x for x in temps if x.get("label") == self.temp_label]
        self.v["cpu_t"] = num((mine or temps or [{}])[0].get("value"))  # the named sensor, else the first one
        g = get_json(self.url + "gpu").get("data") or [{}]  # empty unless Glances runs with --runtime=nvidia
        self.v |= {"gpu": num(g[0].get("proc")), "gpu_t": num(g[0].get("temperature"))}


class Docker(Poller):
    step, down = 10, "No answer from Glances"

    def __init__(self, cfg):
        super().__init__("docker")
        self.url, self.list = cfg["glances"].rstrip("/") + "/api/5/containers", []

    def poll(self):
        now, out = time.time(), []
        for c in get_json(self.url).get("data", []):
            started = num(c.get("started_at"))
            out.append({"name": c.get("name", "?"), "status": c.get("status", "?"),
                        "up_s": int(now - started) if started else None,
                        # like docker stats: 100% = one thread, so divide by the threads it may use; memory minus page cache
                        "cpu": round((num(c.get("cpu_percent")) or 0) / max(1, num(c.get("cpu_limit")) or 1), 2),
                        "mem_mb": round(((num(c.get("memory_usage")) or 0) - (num(c.get("memory_inactive_file")) or 0)) / 1048576, 1)})
        self.list = sorted(out, key=lambda c: c["name"].lower())


class Unraid(Poller):
    step, down = 30, "No answer from the Unraid API"
    QUERY = "{array{disks{name status temp fsSize fsFree} caches{name status temp fsSize fsFree}}}"

    def __init__(self, cfg):
        super().__init__("unraid")
        self.url, self.key = cfg.get("unraid", "").rstrip("/") + "/graphql", cfg.get("unraid_key", "")
        self.disks, self.size_kb, self.free_kb = [], 0.0, 0.0

    def poll(self):
        a = get_json(self.url, {"query": self.QUERY}, {"x-api-key": self.key}).get("data", {}).get("array")
        if not a:
            raise RuntimeError("Unraid API: no array (check the key)")
        disks, size, free = [], 0.0, 0.0
        for group in ("disks", "caches"):
            for k in a.get(group) or []:
                sz, fr = num(k.get("fsSize")) or 0, num(k.get("fsFree")) or 0
                if k.get("status") == "DISK_NP" or sz <= 0:
                    continue
                disks.append({"name": k.get("name", "?"), "pct": round(100 * (sz - fr) / sz, 2), "size_tb": round(sz / 1e9, 3),
                              "temp": num(k.get("temp"))})  # None while spun down
                if group == "disks":
                    size, free = size + sz, free + fr
        self.disks, self.size_kb, self.free_kb = disks, size, free


class Claude(Poller):
    """status.claude.com's overall indicator every minute, plus the Claude plan's usage (5-hour and weekly windows) that
    tools/claude_statusline.py posts from Claude Code's status line whenever it updates."""
    step, down = 60, "No answer from status.claude.com"
    LEVEL = {"none": 0, "maintenance": 1, "minor": 1, "major": 2, "critical": 3}

    def __init__(self):
        super().__init__("claude")
        self.level, self.desc, self.usage, self.usage_at = None, "", {}, 0.0

    def poll(self):
        s = get_json("https://status.claude.com/api/v2/summary.json")["status"]
        self.level, self.desc = self.LEVEL.get(s.get("indicator"), 2), str(s.get("description", ""))[:60]

    def post(self, rl):
        """rate_limits from Claude Code's status line input: {"five_hour": {"used_percentage", "resets_at"}, "seven_day": ...}"""
        u = {}
        for k in ("five_hour", "seven_day"):
            w = rl.get(k)
            if isinstance(w, dict) and num(w.get("used_percentage")) is not None:
                u[k] = (num(w["used_percentage"]), num(w.get("resets_at")) or 0)
        if not u:
            raise ValueError
        self.usage, self.usage_at = self.usage | u, time.time()

    def json(self, now):
        # a window that reset since the last post is empty again
        pct = {k: None if k not in self.usage else 0.0 if 0 < self.usage[k][1] <= now else round(self.usage[k][0], 1)
               for k in ("five_hour", "seven_day")}
        # seconds until each window resets (None: unknown, or already past)
        left = {k + "_reset_s": int(self.usage[k][1] - now) if k in self.usage and self.usage[k][1] > now else None
                for k in ("five_hour", "seven_day")}
        return {"level": self.level, "desc": self.desc, **pct, **left,
                "age_s": int(now - self.usage_at) if self.usage_at else None}


class Printer(Source):
    """A Bambu P1 printer's LAN MQTT broker (TLS 8883, user bblp, the LAN access code): one connection for every panel.
    Reports carry only what changed, so they're merged; a pushall on connect fills in everything once. Also the print
    log: each print that ends goes into the prints table."""
    FIELDS = {"nozzle_temper": "noz", "nozzle_target_temper": "noz_t", "bed_temper": "bed", "bed_target_temper": "bed_t",
              "mc_percent": "pct", "mc_remaining_time": "mins", "layer_num": "layer", "total_layer_num": "layers",
              "stg_cur": "stage", "print_error": "err", "spd_lvl": "speed", "gcode_state": "state", "subtask_name": "name"}
    FANS = ("cooling_fan_speed", "big_fan1_speed", "big_fan2_speed")

    def __init__(self, cfg, store, csv=None):
        super().__init__("printer")
        self.host, self.serial, self.code, self.store = cfg["host"], cfg["serial"], cfg["code"], store
        self.pin = cfg.get("cert", "").lower().replace(":", "")
        self.v, self.job = {}, None  # job: (start, name) of the print running
        if csv and csv.exists() and not store.q("SELECT 1 FROM prints LIMIT 1"):  # the panels' old card log, once
            rows = [l.split(",", 4) for l in csv.read_text(encoding="utf-8", errors="replace").splitlines()]
            rows = [(int(r[0]), int(r[1]), r[2], int(r[3]), r[4]) for r in rows if len(r) == 5 and r[0].isdigit() and r[1].isdigit()]
            store.db.executemany("INSERT OR IGNORE INTO prints VALUES (?, ?, ?, ?, ?)", rows)
            store.db.commit()
            log(f"printer: imported {len(rows)} prints from {csv.name}")

    def run(self):
        while True:
            try:
                self.session()
            except (OSError, ValueError):
                self.bad("No answer from the printer")
            except Exception as e:
                self.bad(str(e)[:47])
            time.sleep(10)

    def session(self):
        ctx = ssl.create_default_context()
        ctx.check_hostname, ctx.verify_mode = False, ssl.CERT_NONE  # Bambu-signed: pinned instead (pin_check)
        st = lambda x: len(x.encode()).to_bytes(2, "big") + x.encode()
        with socket.create_connection((self.host, 8883), timeout=10) as raw, ctx.wrap_socket(raw) as s:
            pin_check(self.store, "printer", self.pin, s.getpeercert(binary_form=True))
            def send(t, body):
                n, ln = len(body), b""
                while True:  # MQTT's remaining-length varint
                    ln += bytes([(n & 127) | (128 if n > 127 else 0)])
                    n >>= 7
                    if not n:
                        break
                s.sendall(bytes([t]) + ln + body)
            send(0x10, st("MQTT") + b"\x04\xc2" + (60).to_bytes(2, "big") + st("serverpanel-hub") + st("bblp") + st(self.code))
            t, body = self.packet(s)
            if t != 0x20 or len(body) < 2 or body[1]:
                raise RuntimeError(f"Printer refused the login ({body[1] if len(body) > 1 else '?'})")
            send(0x82, b"\x00\x01" + st(f"device/{self.serial}/report") + b"\x00")
            send(0x30, st(f"device/{self.serial}/request") + b'{"pushing":{"sequence_id":"0","command":"pushall"}}')
            log(f"printer: connected to {self.host}")
            pinged = time.time()
            while True:
                if time.time() - pinged >= 30:
                    send(0xC0, b"")
                    pinged = time.time()
                try:
                    t, body = self.packet(s)
                except TimeoutError:
                    if time.time() - self.ok_at > 90:
                        raise RuntimeError("The printer stopped answering")
                    continue
                if t >> 4 == 3:  # PUBLISH (QoS 0 from the broker): topic, then the JSON
                    n = int.from_bytes(body[:2], "big") + 2 + (2 if t & 6 else 0)
                    self.report(json.loads(body[n:]))
                self.good()  # any packet, a PINGRESP too: the connection is alive

    @staticmethod
    def packet(s):
        """One MQTT packet: (type byte, body). Waits 5 s for it to start (TimeoutError), so the caller can ping."""
        def exact(n):
            b = b""
            while len(b) < n:
                c = s.recv(n - len(b))
                if not c:
                    raise ConnectionError("closed")
                b += c
            return b
        s.settimeout(5)
        t = exact(1)[0]  # nothing is read if this times out
        s.settimeout(10)
        n, shift = 0, 0
        while True:
            c = exact(1)[0]
            n |= (c & 127) << shift
            shift += 7
            if c < 128:
                break
        return t, exact(n)

    def report(self, r):
        p = r.get("print")
        if not isinstance(p, dict):
            return  # other report types (system, info) carry nothing shown
        for k, name in self.FIELDS.items():
            if k in p:
                self.v[name] = p[k]
        if isinstance(p.get("vt_tray"), dict) and "tray_type" in p["vt_tray"]:
            self.v["fil"] = p["vt_tray"]["tray_type"]
        if any(k in p for k in self.FANS):  # strings "0".."15"; Bambu's app shows them in 10% steps
            self.v["fan"] = [(int(p[k]) * 100 // 15 + 5) // 10 * 10 if k in p else f
                             for k, f in zip(self.FANS, self.v.get("fan", [None] * 3))]
        if "gcode_start_time" in p:
            self.v["start"] = num(p["gcode_start_time"])
        self.jobs()

    def jobs(self):
        state, now = self.v.get("state", ""), time.time()
        busy = state in ("RUNNING", "PAUSE", "PREPARE")
        if busy and not self.job:
            start = self.v.get("start") or 0
            self.job = (int(start if now - 7 * 86400 < start <= now else now), self.v.get("name", ""))
            log(f"printer: print started: {self.job[1]}")
        elif not busy and self.job:
            if state in ("FINISH", "FAILED"):
                self.store.q("INSERT OR REPLACE INTO prints VALUES (?, ?, ?, ?, ?)",
                             (self.job[0], int(now), state, int(self.v.get("layers") or 0), self.job[1]))
            log(f"printer: print {state}: {self.job[1]}")
            self.job = None

    def log(self, now):
        """The History tab: totals, hours per day over 14 days ([13] = the last 24 h), the latest 8, newest first."""
        rows = self.store.q("SELECT start, end, state, name FROM prints ORDER BY end DESC")
        day_h = [0.0] * 14
        for a, e, _, _ in rows:
            ago = int((now - e) // 86400)
            if 0 <= ago < 14:
                day_h[13 - ago] += max(0, e - a) / 3600
        return {"total": len(rows), "failed": sum(r[2] != "FINISH" for r in rows),
                "secs": sum(max(0, e - a) for a, e, _, _ in rows), "day_h": [round(h, 2) for h in day_h],
                "rows": [{"end": e, "secs": max(0, e - a), "ok": st == "FINISH", "name": n} for a, e, st, n in rows[:8]]}


class Camera:
    """The printer's camera (P1 "LAN liveview": TLS 6000, an 80-byte login, then 16-byte headers each followed by a
    1280x720 JPEG, about 1/s), restreamed: the printer serves only two streams at once, so the hub keeps one open while
    any panel has asked for a frame in the last 30 s, and every panel long-polls it for the newest (get)."""
    def __init__(self, cfg, store):
        self.host, self.code, self.store = cfg["host"], cfg["code"], store
        self.pin = cfg.get("camera_cert", "").lower().replace(":", "")
        self.frame, self.seq, self.at, self.wanted, self.error = b"", 0, 0.0, 0.0, ""
        self.cv = threading.Condition()

    def get(self, after, wait=2.0):
        """The newest frame (seq, jpeg) once there is one newer than `after` (fresh: under 5 s old), else (seq, None)
        after `wait` seconds."""
        self.wanted = time.time()
        new = lambda: self.seq != after and time.time() - self.at < 5
        with self.cv:
            self.cv.wait_for(new, timeout=wait)
            return (self.seq, self.frame) if new() else (self.seq, None)

    def run(self):
        while True:
            if time.time() - self.wanted > 30:
                time.sleep(0.2)
                continue
            try:
                self.stream()
                err = ""
            except (OSError, ValueError):
                err = "No answer from the printer's camera (is LAN Only Liveview on?)"
            except Exception as e:
                err = str(e)[:60]
            if err != self.error:
                log(f"camera: {err or 'stopped'}")
                self.error = err
            if err:
                time.sleep(5)

    def stream(self):
        ctx = ssl.create_default_context()
        ctx.check_hostname, ctx.verify_mode = False, ssl.CERT_NONE  # Bambu-signed: pinned instead (pin_check)
        with socket.create_connection((self.host, 6000), timeout=10) as raw, ctx.wrap_socket(raw) as s:
            pin_check(self.store, "camera", self.pin, s.getpeercert(binary_form=True), "printer", "camera_cert")
            login = bytearray(80)
            login[0], login[5] = 0x40, 0x30  # payload size 0x40, type 0x3000 (little-endian)
            login[16:20] = b"bblp"
            login[48:48 + len(self.code[:32])] = self.code[:32].encode()
            s.sendall(login)
            log("camera: streaming")
            self.error = ""
            def exact(n):
                b = b""
                while len(b) < n:
                    c = s.recv(n - len(b))
                    if not c:
                        raise ConnectionError("closed")
                    b += c
                return b
            while time.time() - self.wanted < 30:
                h = exact(16)
                n = h[0] | h[1] << 8 | h[2] << 16
                if not 4 <= n <= 1 << 20:
                    raise ValueError("bad frame header")
                jpg = exact(n)
                if jpg[:2] == b"\xff\xd8":
                    with self.cv:
                        self.frame, self.seq, self.at = jpg, self.seq + 1, time.time()
                        self.cv.notify_all()


# The Server Stats graph windows: 360 slots each (the panels' HIST_N), lined up with the clock.
HIST_N = 360
WINDOWS = {"15m": 2.5, "30m": 5, "1h": 10, "6h": 60, "24h": 240, "7d": 1680}


class StatsHistory:
    """Every server reading every 2 s: the last hour in memory (the 15 min to 1 h windows), and each minute's average
    and peak in SQLite (6 h to 7 d), so a panel's graphs open full and the long ones can show the spikes an average
    hides. Series are (group, key): ("pc", "cpu"), ("disks", "disk1/temp"), ("docker", "jellyfin/cpu")..."""
    def __init__(self, hub, store):
        self.hub, self.store, self.lock = hub, store, threading.Lock()
        self.raw = {}               # (group, key) -> deque of (time, value), an hour of 2 s readings
        self.minute, self.acc = None, {}  # the minute being collected: (group, key) -> [sum, count, max]

    def readings(self):
        h, out = self.hub, []
        if isinstance(h.pc, PC) and h.pc.up(10):  # pushed readings go in with their own times: add()
            out += [("pc", k, v) for k, v in h.pc.v.items()]
        if h.nas and h.nas.up(10):
            out += [("nas", k, v) for k, v in h.nas.v.items()]
        if h.unraid and h.unraid.up(70):
            for d in h.unraid.disks:  # a spun-down disk's temperature is None: a gap
                out += [("disks", d["name"] + "/temp", d["temp"]), ("disks", d["name"] + "/pct", d["pct"])]
        if h.printer and h.printer.up(90):
            out += [("printer", "noz", num(h.printer.v.get("noz"))), ("printer", "bed", num(h.printer.v.get("bed")))]
        out += [("claude", k, v) for k, v in h.claude.json(time.time()).items() if k in ("five_hour", "seven_day")]
        if h.docker and h.docker.up(30):
            for c in h.docker.list:
                if c["status"] not in ("exited", "created"):
                    out += [("docker", c["name"] + "/cpu", c["cpu"]), ("docker", c["name"] + "/mem_mb", c["mem_mb"])]
        return [x for x in out if x[2] is not None]

    def roll(self, m):
        """Start minute m if it's a later one: the minute ending goes to SQLite as its average and peak. Holds self.lock."""
        if self.minute is not None and m <= self.minute:
            return
        if self.acc:
            rows = [(self.minute, g, k, s / n, mx) for (g, k), (s, n, mx) in self.acc.items()]
            with self.store.lock, self.store.db:
                self.store.db.executemany("INSERT OR REPLACE INTO stats_min VALUES (?, ?, ?, ?, ?)", rows)
        self.acc, self.minute = {}, m

    def put(self, g, k, t, v):
        self.raw.setdefault((g, k), deque(maxlen=1800)).append((t, v))
        a = self.acc.setdefault((g, k), [0.0, 0, v])
        a[0], a[1], a[2] = a[0] + v, a[1] + 1, max(a[2], v)

    def record(self, t, readings):
        with self.lock:
            self.roll(int(t // 60) * 60)
            for g, k, v in readings:
                self.put(g, k, t, v)

    def add(self, group, samples):
        """Readings pushed with their own times, [(time, {key: value})], rising and after the group's last ones (the
        pusher's job). Late ones from a network drop fill its gap: in memory, and the minutes already saved to SQLite
        are worked out again from memory (which may hold part of a minute from before the drop)."""
        past = set()
        with self.lock:
            for t, vals in samples:
                m = int(t // 60) * 60
                self.roll(m)
                for k, v in vals.items():
                    if v is None:
                        continue
                    if m == self.minute:
                        self.put(group, k, t, v)
                    else:
                        self.raw.setdefault((group, k), deque(maxlen=1800)).append((t, v))
                        past.add(m)
            rows = []
            for m in past:
                for (g, k), d in self.raw.items():
                    pts = [v for t, v in d if m <= t < m + 60] if g == group else None
                    if pts:
                        rows.append((m, g, k, sum(pts) / len(pts), max(pts)))
        if rows:
            with self.store.lock, self.store.db:
                self.store.db.executemany("INSERT OR REPLACE INTO stats_min VALUES (?, ?, ?, ?, ?)", rows)

    def run(self):
        n = 0
        while True:
            time.sleep(2 - time.time() % 2)
            try:
                self.record(time.time(), self.readings())
                n += 1
                if n % 1800 == 0:  # hourly
                    self.store.q("DELETE FROM stats_min WHERE ts < ?", (time.time() - 8 * 86400,))
            except Exception as e:
                log(f"stats history: {e}")

    def window(self, group, w, since, now):
        """A group's series over window w, oldest slot first: {"end", "slot_s", "n", "full", "series": {key: {"avg":
        [...], "max": [...]}}}, None = no reading. A slot covers [t, t + slot). since = the end a panel already has:
        only the slots after it (full = false), unless it doesn't line up or is too old."""
        slot = WINDOWS[w]
        long = slot >= 60
        end = math.floor((now - (5 if long else 0.5)) / slot) * slot  # the minute (or reading) just ended is in
        steps = (end - since) / slot if since else -1
        full = not (0 <= steps <= HIST_N and steps == int(steps))
        n = HIST_N if full else int(steps)
        start = end - n * slot
        acc = {}  # key -> per-slot [sum, count, max]
        def add(key, i, v, mx, cnt=1):
            a = acc.setdefault(key, [None] * n)
            if a[i] is None:
                a[i] = [0.0, 0, mx]
            a[i][0] += v * cnt
            a[i][1] += cnt
            a[i][2] = max(a[i][2], mx)
        if n and long:
            for ts, key, avg, mx in self.store.q("SELECT ts, key, avg, max FROM stats_min WHERE grp = ? AND ts >= ? "
                                                 "AND ts < ?", (group, start, end)):
                add(key, int((ts - start) // slot), avg, mx)
        elif n:
            with self.lock:
                series = [(k, list(d)) for (g, k), d in self.raw.items() if g == group]
            for key, pts in series:
                for t, v in pts:
                    if start <= t < end:
                        add(key, int((t - start) // slot), v, v)
        out = {k: {"avg": [round(x[0] / x[1], 1) if x else None for x in a], "max": [round(x[2], 1) if x else None for x in a]}
               for k, a in acc.items()}
        return {"end": end, "slot_s": slot, "n": n, "full": full, "series": out}


# ---------- HTTPS on the panels' behalf: the radar app's map, radar and weather, and the Spotify Web API ----------
# A panel's TLS connection costs internal RAM it can't spare, so the hub makes these requests and passes the replies on
# over plain HTTP. Verified against the system's CAs (unlike the self-signed router and printer, which are pinned).
PROXY_HOSTS = ("services.arcgisonline.com", "opengeo.ncep.noaa.gov", "api.weather.gov")
UA = "ServerPanel/1.0 (ESP32-P4 home dashboard)"
_https = threading.local()  # kept connections, per host and server thread (a panel's kept connection is one thread)


def https(method, url, body=None, headers=None):
    """(status, response, body bytes): the response for its headers. Retries once on a kept connection gone stale."""
    u = urllib.parse.urlsplit(url)
    pool = _https.__dict__.setdefault("pool", {})
    path = u.path + ("?" + u.query if u.query else "")
    for attempt in range(2):
        c = pool.get(u.hostname)
        if c is None:
            c = pool[u.hostname] = http.client.HTTPSConnection(u.hostname, timeout=10, context=ssl.create_default_context())
        try:
            c.request(method, path, body, {"User-Agent": UA, **(headers or {})})
            r = c.getresponse()
            return r.status, r, r.read()
        except (OSError, http.client.HTTPException):
            c.close()
            pool.pop(u.hostname, None)
            if attempt:
                raise


class Spotify:
    """The Spotify Web API for the panels: the hub holds the app's credentials and the refresh token ([spotify] in
    hub.toml, from tools/spotify_auth.py), refreshes the access token hourly, and forwards each call."""
    def __init__(self, cfg):
        self.auth = base64.b64encode(f"{cfg['client_id']}:{cfg['client_secret']}".encode()).decode()
        self.refresh, self.token, self.until, self.lock = cfg["refresh"], "", 0.0, threading.Lock()

    def access(self, force=False):
        with self.lock:
            if force or time.time() >= self.until:
                st, _, b = https("POST", "https://accounts.spotify.com/api/token",
                                 urllib.parse.urlencode({"grant_type": "refresh_token", "refresh_token": self.refresh}),
                                 {"Authorization": "Basic " + self.auth, "Content-Type": "application/x-www-form-urlencoded"})
                try:
                    j = json.loads(b or b"{}")
                except ValueError:
                    j = {}
                if st != 200 or "access_token" not in j:
                    e = j.get("error", "")
                    raise RuntimeError("Spotify login expired: run tools/spotify_auth.py again" if e == "invalid_grant" else
                                       "Spotify rejected client_id / client_secret in hub.toml" if e == "invalid_client" else
                                       f"Spotify login failed (HTTP {st})")
                self.token, self.until = j["access_token"], time.time() + j.get("expires_in", 3600) - 60
            return self.token

    def call(self, method, path, body):
        """(status, response, body) of api.spotify.com/v1/<path>; a 401 refreshes the token and tries once more."""
        for attempt in range(2):
            h = {"Authorization": "Bearer " + self.access(force=attempt > 0), "Content-Length": str(len(body))}
            if body:
                h["Content-Type"] = "application/json"
            st, r, b = https(method, "https://api.spotify.com/v1/" + path, body, h)
            if st != 401:
                break
        return st, r, b


# ---------- what the panels ask for ----------
class Hub:
    def __init__(self, cfg, store, csv=None):
        self.store = store
        self.router = Router(cfg["router"], store) if cfg.get("router", {}).get("host") else None
        self.pis = [PiHole(p, store, i + 1) for i, p in enumerate(p for p in cfg.get("pihole", []) if p.get("url"))]
        for p in self.pis:
            log(f"{p.name}: {p.url}")
        pc, nas = cfg.get("pc", {}), cfg.get("nas", {})
        self.pc = PCPush() if pc.get("push") else PC(pc) if pc.get("url") else None
        self.nas = NAS(nas) if nas.get("glances") else None
        self.docker = Docker(nas) if nas.get("glances") else None
        self.unraid = Unraid(nas) if nas.get("unraid") and nas.get("unraid_key") else None
        pr = cfg.get("printer", {})
        self.printer = Printer(pr, store, csv) if pr.get("host") and pr.get("code") else None
        self.camera = Camera(pr, store) if self.printer else None
        sp = cfg.get("spotify", {})
        self.spotify = Spotify(sp) if sp.get("refresh") and sp.get("client_id") else None
        self.claude = Claude()
        self.history = StatsHistory(self, store)

    def sources(self):
        return [s for s in (self.pc, self.nas, self.unraid, self.docker, self.printer, self.router, *self.pis, self.claude) if s]

    def start(self):
        for s in self.sources():
            if s:
                threading.Thread(target=s.run, daemon=True, name=s.name).start()
        threading.Thread(target=self.history.run, daemon=True, name="stats history").start()
        if self.camera:
            threading.Thread(target=self.camera.run, daemon=True, name="camera").start()

    def clients(self):
        """Pi-hole clients from every instance, merged by IP, most queries first."""
        m = {}
        for p in self.pis:
            if p.up(60):
                for ip, name, count in p.cl:
                    c = m.setdefault(ip, [name, 0])
                    c[1] += count
                    if c[0] == ip:
                        c[0] = name
        return sorted(((ip, n, c) for ip, (n, c) in m.items()), key=lambda x: -x[2])

    def network(self):
        up = [p for p in self.pis if p.up(60)]
        pi = {"n": len(self.pis), "up": len(up),
              "error": "" if up else ("No answer from either Pi-hole" if len(self.pis) > 1 else
                                      self.pis[0].error if self.pis else "No Pi-hole set up")}
        if up:
            q, b = sum(p.queries for p in up), sum(p.blocked for p in up)
            blocking = all(p.blocking for p in up)
            hist = self.store.q("SELECT ts, SUM(total), SUM(blocked) FROM pihole_10m GROUP BY ts ORDER BY ts DESC LIMIT 144")[::-1]
            top = {}
            for p in up:
                for dom, c in p.top:
                    top[dom] = top.get(dom, 0) + c
            cl = self.clients()
            pi |= {"queries": q, "blocked": b, "pct": round(100 * b / q, 1) if q else 0,
                   "clients": max([p.clients for p in up] + [len(cl)]),
                   "blocking": blocking, "paused_s": 0 if blocking else max(p.paused_s for p in up),
                   "history": {"slot_min": 10, "end": hist[-1][0] if hist else 0,
                               "total": [h[1] for h in hist], "blocked": [h[2] for h in hist]},
                   "top_blocked": [{"name": d, "count": c} for d, c in sorted(top.items(), key=lambda x: -x[1])[:5]],
                   "top_clients": [{"name": n, "count": c} for _, n, c in cl[:5]]}
        r = self.router
        ro = {"up": bool(r and r.up(30)), "error": r.error if r else "No router set up"}
        if r and r.ok_at:
            num = lambda v, f: None if math.isnan(v) else f(v)
            ro |= {"today_down_mb": num(r.today_down, lambda v: round(v, 2)), "today_up_mb": num(r.today_up, lambda v: round(v, 2)),
                   "down_bps": num(r.meter.down, round), "up_bps": num(r.meter.up, round), "cpu": r.cpu, "mem": r.mem}
        return {"pihole": pi, "router": ro}

    def devices(self):
        q = {ip: (n, c) for ip, n, c in self.clients()}
        devs = []
        for d in (self.router.devices if self.router else []):
            name, count = q.get(d["ip"], ("", 0))
            nm = d["name"] if d["name"] and d["name"] != "--" else name  # the router didn't learn a name; Pi-hole may have
            devs.append(d | {"name": nm or d["ip"], "queries": count})
        devs.sort(key=lambda d: (-d["queries"], d["name"].lower()))
        wired = sum(d["link"].lower() == "wired" for d in devs)
        return {"wifi": len(devs) - wired, "wired": wired, "devices": devs}

    def pause(self, seconds):
        for p in self.pis:
            try:
                p.set_blocking(seconds)
            except Exception as e:
                log(f"{p.name}: pause failed: {e}")
        return {k: v for k, v in self.network()["pihole"].items() if k in ("blocking", "paused_s")}

    def health(self):
        return {"version": VERSION, "uptime_s": int(time.time() - STARTED),
                "sources": [s.health() for s in self.sources()]}

    def stats(self):
        """Every server reading in one reply, for the Server Stats pages; None = unknown."""
        def part(s, max_age, **v):
            return {"up": bool(s and s.up(max_age)), "error": s.error if s else "Not set up", **(v if s and s.ok_at else {})}
        rnd = lambda d: {k: None if v is None else round(v, 2) for k, v in d.items()}
        return {"pc": part(self.pc, 10, **rnd(self.pc.v) if self.pc else {}) |
                      ({"away": self.pc.away} if getattr(self.pc, "away", "") else {}),
                "nas": part(self.nas, 10, **rnd(self.nas.v) if self.nas else {}),
                "unraid": part(self.unraid, 70, **({"disks": self.unraid.disks, "array_size_kb": self.unraid.size_kb,
                                                     "array_free_kb": self.unraid.free_kb} if self.unraid else {})),
                "docker": part(self.docker, 30, **({"containers": self.docker.list} if self.docker else {})),
                "printer": part(self.printer, 90, **(self.printer.v if self.printer else {})),
                "claude": part(self.claude, 180) | self.claude.json(time.time())}


def handler(hub, token, agent_token=""):
    class H(BaseHTTPRequestHandler):
        server_version = f"serverpanel-hub/{VERSION}"
        protocol_version = "HTTP/1.1"  # keep connections open: a new one every 2 s now and then failed on the panels
        timeout = 10  # drop a connection that stalls, so idle ones can't pile up threads

        def reply(self, code, obj):
            self.raw(code, json.dumps(obj, separators=(",", ":")).encode(), "application/json")

        def raw(self, code, body, ctype=None, **headers):
            self.send_response(code)
            if ctype:
                self.send_header("Content-Type", ctype)
            for k, v in headers.items():
                self.send_header(k.replace("_", "-"), v)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def body(self, limit=65536):
            n = max(0, int(self.headers.get("Content-Length") or 0))
            self.close_connection |= n > limit  # the rest stays unread: don't reuse the connection
            return self.rfile.read(min(n, limit))

        def spotify(self, method):
            """/api/v1/spotify/<path>: the same call to api.spotify.com/v1/<path>, with the hub's token."""
            if not self.authed():
                return
            body = self.body() if method != "GET" else b""
            if not hub.spotify:
                return self.reply(404, {"error": {"status": 404, "message": "Spotify isn't set up on the hub ([spotify] in hub.toml)"}})
            try:
                st, r, b = hub.spotify.call(method, self.path[len("/api/v1/spotify/"):], body)
            except RuntimeError as e:
                return self.reply(502, {"error": {"status": 502, "message": str(e)}})
            except (OSError, http.client.HTTPException):
                return self.reply(502, {"error": {"status": 502, "message": "no answer from Spotify"}})
            extra = {"Retry_After": r.getheader("Retry-After")} if r.getheader("Retry-After") else {}
            self.raw(st, b, r.getheader("Content-Type"), **extra)

        def pc_push(self):
            """The PC's readings, late ones after a drop included, and its going-away state (asleep / off)."""
            if not isinstance(hub.pc, PCPush):
                return self.reply(404, {"error": "set push = true under [pc] in hub.toml"})
            try:
                body = json.loads(self.body() or b"{}")
                with hub.pc.lock:  # in order: add() needs rising times
                    hub.history.add("pc", hub.pc.post(body, time.time()))
            except (ValueError, TypeError, KeyError, IndexError, AttributeError):
                return self.reply(400, {"error": "body: {\"samples\": [[time, {key: value}], ...], \"state\": \"asleep\" or \"off\" (optional)}"})
            self.reply(200, {"last": hub.pc.last})

        def do_PUT(self):
            if self.path.startswith("/api/v1/spotify/"):
                return self.spotify("PUT")
            self.authed() and self.reply(404, {"error": "not found"})

        def do_DELETE(self):
            if self.path.startswith("/api/v1/spotify/"):
                return self.spotify("DELETE")
            self.authed() and self.reply(404, {"error": "not found"})

        def authed(self, want=None):
            got = self.headers.get("Authorization", "")
            if hmac.compare_digest(got.encode(), f"Bearer {want or token}".encode()):
                return True
            self.reply(401, {"error": "token"})
            return False

        def do_GET(self):
            path, _, query = self.path.partition("?")
            if path == "/api/v1/health":
                return self.reply(200, hub.health())
            if path.startswith("/api/v1/spotify/"):
                return self.spotify("GET")
            if not self.authed():
                return
            if path == "/api/v1/proxy":
                # ?url=<https URL, encoded>: GET it for the panel (the radar app's hosts only)
                url = urllib.parse.parse_qs(query).get("url", [""])[0]
                u = urllib.parse.urlsplit(url)
                if u.scheme != "https" or u.hostname not in PROXY_HOSTS:
                    return self.reply(400, {"error": "url: https on " + ", ".join(PROXY_HOSTS)})
                try:
                    st, r, b = https("GET", url)
                except (OSError, http.client.HTTPException):
                    return self.reply(502, {"error": f"no answer from {u.hostname}"})
                return self.raw(st, b, r.getheader("Content-Type"))
            if path == "/api/v1/stats":
                # ?hist=<group>&window=<w>&since=<end>: also that group's graph history (only what's new after since)
                a = dict(p.partition("=")[::2] for p in query.split("&") if p)
                out = hub.stats()
                if a.get("hist"):
                    try:
                        if a["hist"] not in ("pc", "nas", "disks", "docker", "printer", "claude") or a.get("window", "15m") not in WINDOWS:
                            raise ValueError
                        since = float(a.get("since") or 0)
                    except ValueError:
                        return self.reply(400, {"error": "hist: pc, nas, disks, docker, printer or claude; window: " + ", ".join(WINDOWS)})
                    out["hist"] = hub.history.window(a["hist"], a.get("window", "15m"), since, time.time()) | {"group": a["hist"]}
                if a.get("prints") and hub.printer:  # ?prints=1: the print log, for the printer's History tab
                    out["prints"] = hub.printer.log(time.time())
                return self.reply(200, out)
            if path == "/api/v1/printer/camera":
                # ?after=<frame>: the newest camera frame once there's one after that (waits up to 2 s; 204 if none)
                if not hub.camera:
                    return self.reply(404, {"error": "no printer set up"})
                try:
                    after = int(dict(p.partition("=")[::2] for p in query.split("&") if p).get("after") or 0)
                except ValueError:
                    return self.reply(400, {"error": "after: a frame number"})
                seq, jpg = hub.camera.get(after)
                return self.raw(200 if jpg else 204, jpg or b"", "image/jpeg" if jpg else None, X_Frame=str(seq))
            if path == "/api/v1/network":
                return self.reply(200, hub.network())
            if path == "/api/v1/network/queries":
                w = dict(p.partition("=")[::2] for p in query.split("&") if p).get("window", "24h")
                if w not in ("1h", "12h", "24h"):
                    return self.reply(400, {"error": "window: 1h, 12h or 24h"})
                return self.reply(200, hub.store.queries_window(w, time.time()))
            if path == "/api/v1/network/devices":
                return self.reply(200, hub.devices())
            if path == "/api/v1/network/speed":
                w = dict(p.partition("=")[::2] for p in query.split("&") if p).get("window", "5m")
                if w not in ("5m", "1h", "24h", "7d"):
                    return self.reply(400, {"error": "window: 5m, 1h, 24h or 7d"})
                now = time.time()  # the hub's clock, so panels can time the chart's slide by it whatever theirs says
                return self.reply(200, hub.store.speed_window(w, now) | {"now": round(now, 3)})
            self.reply(404, {"error": "not found"})

        def do_POST(self):
            if self.path.startswith("/api/v1/spotify/"):
                return self.spotify("POST")
            if self.path == "/api/v1/pc":  # tools/pc_agent.py: agent_token only, once set (it opens nothing else)
                if self.authed(agent_token or token):
                    self.pc_push()
                return
            if not self.authed():
                return
            if self.path == "/api/v1/claude":  # from tools/claude_statusline.py: Claude Code's rate_limits
                try:
                    hub.claude.post(json.loads(self.body(4096) or b"{}"))
                except (ValueError, AttributeError):
                    return self.reply(400, {"error": "body: Claude Code's rate_limits object"})
                return self.reply(200, hub.claude.json(time.time()))
            if self.path != "/api/v1/network/pihole/blocking":
                return self.reply(404, {"error": "not found"})
            try:
                s = json.loads(self.body(1024) or b"{}").get("seconds")
                if not isinstance(s, int) or not 0 <= s <= 86400:
                    raise ValueError
            except (ValueError, AttributeError):
                return self.reply(400, {"error": "body: {\"seconds\": 0..86400}"})
            self.reply(200, hub.pause(s))

        def log_message(self, fmt, *args):  # only errors, not every 5 s poll
            if len(args) > 1 and str(args[1])[0] in "45":
                log(f"http {self.address_string()}: {fmt % args}")

    return H


def selftest():
    m = RateMeter()
    assert not m.add(0, 100, 10)                        # one reading: no speed yet
    assert m.add(5, 101, 10) and abs(m.down - 8388608 / 5) < 1   # until one is 15 s old: over the oldest
    first = m.down
    assert m.add(15, 104, 10.5)                         # 4 MB over the 15 s since the first reading
    assert abs(m.down - (first + SMOOTH * (4 * 8388608 / 15 - first))) < 1  # smoothed, not jumped
    assert not m.add(25, 1, 0)                          # the meter restarted: start over
    s = Store(":memory:")
    for t in range(1000, 1300 + 1, 5):
        s.speed(t, 50e6, 2e6)
    w = s.speed_window("5m", 1300)
    assert w["end"] == 1300 and len(w["down"]) == 61 and w["down"] == [500] * 61 and w["peak_up"] == 20, w
    w = s.speed_window("5m", 1700)
    assert w["down"][0] == -1 and w["down"].count(-1) == 61     # nothing recorded in that window
    w = s.speed_window("1h", 1320)
    assert w["down"][-1] == 500 and w["down"][-6] == 500 and w["down"][-7] == -1, w["down"][-9:]
    w = s.speed_window("7d", 3600)
    assert w["down"][-1] == 500, w["down"][-3:]  # the minutes 960..1260 roll up into the hour before 3600
    for m in range(3600, 7200 + 1, 60):
        s.q("INSERT INTO pihole_min VALUES (?, 'a', 10, 1)", (m,))
        s.q("INSERT INTO pihole_min VALUES (?, 'b', 5, 2)", (m,))
    q = s.queries_window("1h", 7200 + 20)
    assert q["end"] == 7200 and len(q["total"]) == 60 and q["total"] == [15] * 60 and q["blocked"][-1] == 3, q
    q = s.queries_window("1h", 7200 + 600)
    assert q["total"][-1] == -1 and q["total"][-50] == 15, q["total"][-52:]
    r = Router({"host": "router", "password": ""}, s)
    r.check(b"cert A")                                  # first sight: pinned
    r.check(b"cert A")
    try:
        r.check(b"cert B")                              # a different certificate is refused
        assert False, "a changed certificate was accepted"
    except RuntimeError:
        pass
    r.pin = hashlib.sha256(b"cert B").hexdigest()       # cert = "..." in hub.toml accepts the new one
    r.check(b"cert B")
    assert num("12.5") == 12.5 and num(None) is None and num("x") is None and num(float("nan")) is None
    hb = Hub({}, s)
    h = hb.history
    for i in range(1800):                               # an hour of readings every 2 s ending at 7200
        t = 3600 + i * 2
        h.record(t, [("pc", "cpu", 10.0 + (i % 30 == 0) * 80)])  # a spike every minute
    h.record(7200, [])                                  # closes the last minute
    w = h.window("pc", "15m", 0, 7200.6)
    a = w["series"]["cpu"]
    assert w["full"] and w["end"] == 7200 and w["n"] == 360 and len(a["avg"]) == 360 and a["avg"][-1] is not None, w["end"]
    w2 = h.window("pc", "15m", 7200 - 5, 7200.6)        # since two slots ago: only the two new slots
    assert not w2["full"] and w2["n"] == 2 and w2["series"]["cpu"]["avg"] == a["avg"][-2:], w2
    assert h.window("pc", "15m", 7200, 7200.6)["n"] == 0  # nothing new
    assert h.window("pc", "15m", 7201, 7200.6)["full"]  # doesn't line up: the whole window again
    w = h.window("pc", "6h", 0, 7200 + 10)
    a = w["series"]["cpu"]
    assert w["end"] == 7200 and a["avg"][-1] == round((29 * 10 + 90) / 30, 1) and a["max"][-1] == 90, (a["avg"][-1], a["max"][-1])
    assert a["avg"][-61] is None and a["avg"][-60] is not None   # the hour before has no readings
    st = hb.stats()
    assert st["pc"] == {"up": False, "error": "Not set up"} and not st["docker"]["up"], st
    # the printer: merged reports, a print ending goes into the log, MQTT packets split right
    import tempfile
    pr, now = Printer({"host": "x", "serial": "S", "code": "c"}, Store(":memory:")), time.time()
    pr.report({"print": {"gcode_state": "RUNNING", "subtask_name": "cube", "nozzle_temper": 220.5,
                         "cooling_fan_speed": "15", "gcode_start_time": str(int(now) - 600)}})
    assert pr.v["noz"] == 220.5 and pr.v["fan"] == [100, None, None] and abs(pr.job[0] - (now - 600)) < 2
    pr.report({"print": {"total_layer_num": 50, "big_fan1_speed": "7"}})
    assert pr.v["fan"] == [100, 50, None] and pr.v["state"] == "RUNNING"
    pr.report({"info": {}})  # not a print report: ignored
    pr.report({"print": {"gcode_state": "FINISH"}})
    lg = pr.log(time.time())
    assert pr.job is None and lg["total"] == 1 and lg["failed"] == 0 and lg["rows"][0]["name"] == "cube"
    assert lg["rows"][0]["ok"] and abs(lg["rows"][0]["secs"] - 600) < 3 and abs(lg["day_h"][13] - 600 / 3600) < 0.01
    with tempfile.TemporaryDirectory() as d:
        csv = Path(d) / "prints.csv"
        csv.write_text("1700000000,1700003600,FINISH,100,a, with comma\n1700010000,1700011800,FAILED,20,b\njunk\n")
        lg = Printer({"host": "x", "serial": "S", "code": "c"}, Store(":memory:"), csv).log(1700012000)
        assert lg["total"] == 2 and lg["failed"] == 1 and lg["rows"][1]["name"] == "a, with comma" and lg["secs"] == 5400
    cam = Camera({"host": "x", "code": "c"}, Store(":memory:"))
    assert cam.get(0, wait=0.01) == (0, None)                   # nothing yet
    cam.frame, cam.seq, cam.at = b"\xff\xd8jpg", 3, time.time()
    assert cam.get(0, wait=0.01) == (3, b"\xff\xd8jpg") and cam.get(3, wait=0.01) == (3, None)  # seen: wait for the next
    threading.Timer(0.05, lambda: (setattr(cam, "seq", 4), setattr(cam, "at", time.time()),
                                   cam.cv.__enter__(), cam.cv.notify_all(), cam.cv.__exit__(None, None, None))).start()
    assert cam.get(3, wait=1)[0] == 4                           # a new frame wakes the waiting panel
    cam.at = time.time() - 10
    assert cam.get(0, wait=0.01)[1] is None                     # stale (the stream stopped): no frame
    a, b = socket.socketpair()
    body = b"\x00\x03top" + b"x" * 200
    a.sendall(b"\x30" + bytes([len(body) & 127 | 128, len(body) >> 7]) + body)
    assert Printer.packet(b) == (0x30, body)
    a.close(); b.close()
    # the PC agent's pushes: resent readings skipped, a drop's late batch fills its gap in memory and in saved minutes
    p, s2 = PCPush(), Store(":memory:")
    hp = Hub({}, s2).history
    for t in range(9000, 9030, 2):                      # live pushes for half a minute, then the network drops
        hp.add("pc", p.post({"samples": [[t, {"cpu": 20, "junk": 1}]]}, t + 0.3))
    assert p.last == 9028 and p.v["cpu"] == 20 and "junk" not in p.v and p.up(10)
    assert p.post({"samples": [[9029, {"cpu": 20, "rx_bps": 8e6, "tx_bps": 1e6}]]}, 9029.2) and p.v["rx_bps"] == 8e6
    p.last = 9028  # (as before this check, for the ones below)
    assert p.post({"samples": [[9028, {"cpu": 99}]]}, 9029) == [] and p.last == 9028   # a resend: skipped
    hp.record(9130, [])                                 # the hub moves on through the drop: minute 9000 is saved
    late = [[t, {"cpu": 40}] for t in range(9030, 9130, 2)]
    hp.add("pc", p.post({"samples": late}, 9130.5))     # back: the buffered readings arrive at once
    rows = dict(((ts, k), (a, mx)) for ts, _, k, a, mx in s2.q("SELECT * FROM stats_min WHERE grp = 'pc'"))
    assert rows[(9000, "cpu")] == (30, 40), rows       # half live readings (20), half late ones (40)
    assert rows[(9060, "cpu")] == (40, 40), rows
    w = hp.window("pc", "15m", 0, 9130.6)["series"]["cpu"]["avg"]
    assert w[-1] == 40 and w[-30] == 40 and None not in w[-50:], w[-50:]   # no gap in the short window either
    try:
        p.post({"samples": [[9200, {"cpu": 1}], [9202, "x"]]}, 9203)
        assert False
    except AttributeError:
        assert p.last == 9128                           # a bad body acknowledges nothing
    assert p.post({"samples": [[99999, {"cpu": 5}]]}, 9200)[0][0] == 9200   # a clock ahead: capped at the hub's
    p2 = PCPush()  # going away: the last readings count, then the state shows until a fresh reading
    p2.post({"samples": [[100, {"cpu": 7}]], "state": "asleep"}, 100.5)
    assert p2.away == "asleep" and p2.error == "PC asleep" and not p2.up(10) and p2.v["cpu"] == 7 and p2.last == 100
    p2.post({"samples": [[200, {"cpu": 8}]]}, 200.2)
    assert p2.away == "" and p2.up(10)
    try:
        p2.post({"samples": [], "state": "gone"}, 201)
        assert False
    except ValueError:
        assert p2.away == ""
    c = Claude()  # plan usage: a window past its reset time reads 0, a window not posted stays unknown
    c.post({"five_hour": {"used_percentage": 42.25, "resets_at": 1000}, "seven_day": {"used_percentage": 18}})
    j = c.json(999)
    assert j["five_hour"] == 42.2 and j["seven_day"] == 18 and c.json(1000)["five_hour"] == 0.0
    c.post({"five_hour": {"used_percentage": 5, "resets_at": 9000}})   # a post with one window keeps the other
    assert c.json(2000)["seven_day"] == 18 and c.json(2000)["five_hour"] == 5
    assert c.json(2000)["five_hour_reset_s"] == 7000 and c.json(2000)["seven_day_reset_s"] is None
    try:
        c.post({"cost": 1})
        assert False
    except ValueError:
        pass
    print("selftest ok")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--config", default="/config/hub.toml")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    cfg_path = Path(a.config)
    if os.name == "posix" and cfg_path.parent.exists() and not (os.access(cfg_path.parent, os.W_OK) and
                                                               (not cfg_path.exists() or os.access(cfg_path, os.R_OK))):
        sys.exit(f"Can't use {cfg_path.parent} as user {os.getuid()}:{os.getgid()} (the hub doesn't run as root). On the "
                 "host: chown -R 99:100 /mnt/user/appdata/serverpanel-hub")
    if not cfg_path.exists():
        cfg_path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(Path(__file__).with_name("hub.example.toml"), cfg_path)
        cfg_path.chmod(0o600)  # it will hold the credentials: owner only
        sys.exit(f"Wrote {cfg_path}: fill in panel_token and the sources, then start the hub again.")
    if os.name == "posix" and cfg_path.stat().st_mode & 0o077:
        log(f"warning: {cfg_path} can be read by other users of the host; it holds credentials: chmod 600 it")
    cfg = tomllib.loads(cfg_path.read_text(encoding="utf-8"))
    token = cfg.get("panel_token", "")
    if len(token) < 16:
        sys.exit(f"{cfg_path}: panel_token must be at least 16 characters (it is the panels' HUB_TOKEN).")
    agent_token = cfg.get("agent_token", "")
    if agent_token and (len(agent_token) < 16 or agent_token == token):
        sys.exit(f"{cfg_path}: agent_token must be at least 16 characters and not the panel_token.")
    hub = Hub(cfg, Store(str(cfg_path.with_name("hub.db"))), cfg_path.with_name("prints.csv"))
    hub.start()
    port = int(cfg.get("port", 8787))
    log(f"serverpanel-hub {VERSION} on port {port}: " + ", ".join(s.name for s in hub.sources()))
    ThreadingHTTPServer(("", port), handler(hub, token, agent_token)).serve_forever()


if __name__ == "__main__":
    main()
