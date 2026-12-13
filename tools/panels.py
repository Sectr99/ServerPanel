#!/usr/bin/env python3
"""Find the panels on the network by mDNS, and flash them by name instead of by IP.

  python tools/panels.py                 list the panels: letter, mDNS name, IP, build
  python tools/panels.py flash A D       build once, then flash those panels over Wi-Fi
  python tools/panels.py flash all       every panel found

Each panel advertises _arduino._tcp as serverpanel-<last 4 hex of its Wi-Fi MAC> (main.cpp). Letters come from the
[panels] section of ota.ini (A = 1a2b ...). Standard library only. The upload's output is filtered: PlatformIO's debug
lines print the OTA password.
"""
import configparser, os, random, socket, struct, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SERVICE = "_arduino._tcp.local"


def name_at(buf, i):
    """A DNS name at offset i (with compression), and the offset after it."""
    labels, end = [], None
    for _ in range(64):
        n = buf[i]
        if n >= 0xC0:
            end = end or i + 2
            i = ((n & 0x3F) << 8) | buf[i + 1]
            continue
        if n == 0:
            return ".".join(labels), end or i + 1
        labels.append(buf[i + 1:i + 1 + n].decode("utf-8", "replace"))
        i += 1 + n
    raise ValueError("name loop")


def records(buf):
    """Every answer, authority and additional record: (name, type, data)."""
    _, _, qd, an, ns, ar = struct.unpack("!6H", buf[:12])
    i = 12
    for _ in range(qd):
        _, i = name_at(buf, i)
        i += 4
    out = []
    for _ in range(an + ns + ar):
        name, i = name_at(buf, i)
        typ, _, _, ln = struct.unpack("!HHIH", buf[i:i + 10])
        i += 10
        rd = buf[i:i + ln]
        if typ == 12:                                   # PTR
            data = name_at(buf, i)[0]
        elif typ == 33:                                 # SRV: priority, weight, port, target
            data = (struct.unpack("!H", rd[4:6])[0], name_at(buf, i + 6)[0])
        elif typ == 1:                                  # A
            data = socket.inet_ntoa(rd)
        elif typ == 16:                                 # TXT
            data, j = {}, 0
            while j < len(rd):
                k, _, v = rd[j + 1:j + 1 + rd[j]].decode("utf-8", "replace").partition("=")
                data[k] = v
                j += 1 + rd[j]
        else:
            data = None
        out.append((name.lower(), typ, data))
        i += ln
    return out


def lan_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1))  # no packet is sent: this only picks the interface with the default route
        return s.getsockname()[0]
    finally:
        s.close()


def discover(seconds=2.0):
    """{mdns host: {"ip", "build"}} for every panel that answers."""
    q = struct.pack("!6H", random.randint(0, 65535), 0, 1, 0, 0, 0)
    q += b"".join(bytes([len(p)]) + p.encode() for p in SERVICE.split(".")) + b"\0"
    q += struct.pack("!HH", 12, 0x8001)                 # PTR, class IN with the unicast-response bit
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    me = lan_ip()
    s.bind((me, 0))                                     # an ordinary port: answers come back to it directly
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(me))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
    recs = []
    end = time.time() + seconds
    for t in (0, 0.6):                                  # asked twice: one lost packet shouldn't hide a panel
        time.sleep(t)
        s.sendto(q, ("224.0.0.251", 5353))
    while time.time() < end:
        s.settimeout(max(0.05, end - time.time()))
        try:
            buf, addr = s.recvfrom(9000)
            recs += [(n, t, d, addr[0]) for n, t, d in records(buf)]
        except socket.timeout:
            break
        except (ValueError, struct.error, IndexError):
            continue
    s.close()
    panels = {}
    for inst in {d.lower() for n, t, d, _ in recs if t == 12 and n == SERVICE.lower()}:
        srv = next((d for n, t, d, _ in recs if t == 33 and n == inst), None)
        if not srv:
            continue
        host = srv[1].lower()
        ip = next((d for n, t, d, _ in recs if t == 1 and n == host), None)
        ip = ip or next(src for n, t, d, src in recs if n == inst)  # no A record: the address it answered from
        txt = next((d for n, t, d, _ in recs if t == 16 and n == inst), {})
        panels[host.removesuffix(".local")] = {"ip": ip, "build": txt.get("build", "")}
    return panels


def letters():
    """{"1a2b": "A", ...} from ota.ini's [panels] section."""
    ini = configparser.ConfigParser(inline_comment_prefixes=(";", "#"))
    ini.read(ROOT / "ota.ini")
    return {v.strip().lower(): k.upper() for k, v in (ini["panels"].items() if ini.has_section("panels") else [])}


def flash(ip):
    pio = Path(os.environ["USERPROFILE"] if os.name == "nt" else Path.home()) / ".platformio/penv" / (
        "Scripts/pio.exe" if os.name == "nt" else "bin/pio")
    env = dict(os.environ, PYTHONIOENCODING="utf-8", PYTHONUTF8="1")
    p = subprocess.Popen([str(pio), "run", "-e", "p4-ota", "-t", "upload", "--upload-port", ip], cwd=ROOT, env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")
    ok = False
    for line in p.stdout:  # only these: the rest includes auth=<password>
        if any(k in line for k in ("Result", "SUCCESS", "FAILED", "No response", "error:")):
            print("   ", line.rstrip())
            ok |= "SUCCESS" in line
    return p.wait() == 0 and ok


def main():
    found = discover()
    lt = letters()
    rows = sorted(((lt.get(h.rsplit("-", 1)[-1], "?"), h, v["ip"], v["build"]) for h, v in found.items()))
    if not rows:
        sys.exit("No panels answered (mDNS). Check this PC's firewall lets python receive on the LAN.")
    for r in rows:
        print(f"{r[0]:2} {r[1]:18} {r[2]:15} {r[3]}")
    if len(sys.argv) > 1 and sys.argv[1] == "flash":
        want = [w.upper() for w in sys.argv[2:]]
        if not want:
            sys.exit("Which panels? e.g. flash A D, or flash all")
        targets = [r for r in rows if "ALL" in want or r[0] in want or r[1].upper() in want]
        missing = [w for w in want if w != "ALL" and not any(w in (r[0], r[1].upper()) for r in rows)]
        if missing:
            print("Not found:", ", ".join(missing))
        failed = []
        for letter, host, ip, _ in targets:
            print(f"== {letter} {host} ({ip})")
            if not flash(ip):
                failed.append(letter if letter != "?" else host)
        sys.exit(f"Failed: {', '.join(failed)}" if failed else 0)


if __name__ == "__main__":
    main()
