"""Claude Code status line: shows the plan's 5-hour and weekly usage, and posts them to the hub for the panels.

Claude Code runs this whenever its status line updates, with the session as JSON on stdin; `rate_limits` is there for
Pro/Max plans after the session's first reply. The hub's address and token come from src/config.h.
Set it up in ~/.claude/settings.json:
  "statusLine": {"type": "command", "command": "python D:/Dev/ServerPanel/tools/claude_statusline.py"}
"""
import json, re, sys, urllib.request
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8")  # Claude Code reads UTF-8; Windows defaults to cp1252
d = json.load(sys.stdin)
rl = d.get("rate_limits") or {}
parts = [f"{name} {rl[k]['used_percentage']:.0f}%" for k, name in (("five_hour", "5h"), ("seven_day", "wk"))
         if isinstance(rl.get(k), dict) and rl[k].get("used_percentage") is not None]
print(" · ".join([d.get("model", {}).get("display_name", "")] + parts).strip(" ·"))

if parts:
    cfg = (Path(__file__).resolve().parent.parent / "src" / "config.h").read_text(encoding="utf-8")
    url, token = (re.search(rf'#define {k}\s+"([^"]*)"', cfg).group(1) for k in ("HUB_URL", "HUB_TOKEN"))
    try:
        urllib.request.urlopen(urllib.request.Request(url.rstrip("/") + "/api/v1/claude", json.dumps(rl).encode(),
                               {"Content-Type": "application/json", "Authorization": f"Bearer {token}"}), timeout=2)
    except OSError:
        pass  # the hub is away: the status line still shows
