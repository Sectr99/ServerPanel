#!/usr/bin/env python3
"""ServerPanel hub: polls the router and the Pi-holes once for every panel, keeps their history, serves it over HTTP.

Standard library only. Design: docs/HUB.md. Run:  python hub.py --config /config/hub.toml
Self-check:  python hub.py --selftest
"""
import argparse, email.utils, hashlib, hmac, http.client, json, math, os, re, shutil, sqlite3, ssl, sys, threading, time, tomllib
import urllib.error, urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

VERSION = "0.1.3"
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
        fp = hashlib.sha256(der).hexdigest()
        want = self.pin or self.store.get("router_cert")
        if not want:
            self.store.put("router_cert", fp)
            log(f"router: certificate pinned, sha256 {fp}")
        elif fp != want:
            log(f"router: certificate changed to sha256 {fp}: refusing to log in. If the router really has a new one "
                f"(a reset or firmware update), put  cert = \"{fp}\"  under [router] in hub.toml and restart.")
            raise RuntimeError("Router certificate changed")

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


# ---------- what the panels ask for ----------
class Hub:
    def __init__(self, cfg, store):
        self.store = store
        self.router = Router(cfg["router"], store) if cfg.get("router", {}).get("host") else None
        self.pis = [PiHole(p, store, i + 1) for i, p in enumerate(p for p in cfg.get("pihole", []) if p.get("url"))]
        for p in self.pis:
            log(f"{p.name}: {p.url}")

    def start(self):
        for s in [self.router, *self.pis]:
            if s:
                threading.Thread(target=s.run, daemon=True, name=s.name).start()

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
                "sources": [s.health() for s in [self.router, *self.pis] if s]}


def handler(hub, token):
    class H(BaseHTTPRequestHandler):
        server_version = f"serverpanel-hub/{VERSION}"
        timeout = 10  # drop a connection that stalls, so idle ones can't pile up threads

        def reply(self, code, obj):
            b = json.dumps(obj, separators=(",", ":")).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(b)))
            self.end_headers()
            self.wfile.write(b)

        def authed(self):
            got = self.headers.get("Authorization", "")
            if hmac.compare_digest(got.encode(), f"Bearer {token}".encode()):
                return True
            self.reply(401, {"error": "token"})
            return False

        def do_GET(self):
            path, _, query = self.path.partition("?")
            if path == "/api/v1/health":
                return self.reply(200, hub.health())
            if not self.authed():
                return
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
            if not self.authed():
                return
            if self.path != "/api/v1/network/pihole/blocking":
                return self.reply(404, {"error": "not found"})
            try:
                n = max(0, int(self.headers.get("Content-Length") or 0))
                s = json.loads(self.rfile.read(min(n, 1024)) or b"{}").get("seconds")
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
    hub = Hub(cfg, Store(str(cfg_path.with_name("hub.db"))))
    hub.start()
    port = int(cfg.get("port", 8787))
    log(f"serverpanel-hub {VERSION} on port {port}: router {'on' if hub.router else 'off'}, {len(hub.pis)} Pi-hole(s)")
    ThreadingHTTPServer(("", port), handler(hub, token)).serve_forever()


if __name__ == "__main__":
    main()
