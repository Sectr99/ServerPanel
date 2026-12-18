# Hub: design (step 1: Network; step 2: server stats; step 3: the printer)

A small Docker container on the Unraid host that polls the homelab's sources once, keeps their history, and serves
the panels everything they draw over plain HTTP with one token. Step 1 moved the Network app (router + Pi-holes) onto
it, step 2 the Server Stats pages (PC, NAS, Unraid, Docker), step 3 the printer's status (hub 0.4.0); later steps may
move the radar, Spotify and Jellyfin the same way. Hub 0.5.0 restreams the printer's camera too.

## Why

Today every panel polls every source itself and carries every credential:

- **Credentials:** `config.h` holds the router admin password, both Pi-hole app passwords and the other apps' keys.
  Changing one means reflashing every panel. With the hub, the app credentials live in the container's config and a
  panel holds only `HUB_URL` and `HUB_TOKEN`.
- **Polling three times over:** three panels each log in to the router as admin, and each polls both Pi-holes. The hub
  holds one router session and one Pi-hole session per instance.
- **History only while watched:** the Speed chart starts empty and records only while the Network app shows. The hub
  records around the clock, so the chart opens full, and 1 h / 24 h / 7 d views become possible.
- **TLS on the panel:** the router's HTTPS costs internal RAM and a task-watchdog-sensitive handshake. The hub speaks
  HTTPS to the router; panels speak plain HTTP to the hub.

Accepted trade-off: when the hub (the Unraid host) is down, the Network app shows "Hub offline". No direct fallback:
keeping both paths would undo the simplification. The container can move to a more reliable host later.

## Scope of step 1

In the hub: everything `services.cpp` does today for the Network app.

| Source | Calls | Hub polls |
|---|---|---|
| Router (Netgear SOAP, HTTPS 443) | `SOAPLogin`, `GetTrafficMeterStatistics` | every 5 s, always |
| | `GetSystemInfo` (CPU, memory) | every 30 s |
| | `GetAttachDevice2` (devices) | every 60 s |
| Pi-hole 6, one or more (HTTP, `X-FTL-SID`) | `/api/stats/summary`, `/api/dns/blocking` | every 10 s |
| | `/api/stats/top_domains?blocked=true`, `/api/stats/top_clients` | every 60 s |
| | `/api/history` | every 10 min |
| | `POST /api/dns/blocking` (pause / resume) | on request from a panel |

The hub does the work the panel does now: adds the Pi-holes together, computes speeds from the traffic meter's change
(over at least 15 s, then the same moving average the panel uses), and merges the router's device list with Pi-hole's
client names and query counts.

Not in step 1: Jellyfin (it shares `services.cpp` but stays direct until step 4), and every other app.

## The container

- **Python 3.12, standard library only:** `http.server` (`ThreadingHTTPServer`), `urllib`, `sqlite3`, `tomllib`,
  `threading`. No pip dependencies, so the image is `python:3.12-slim` plus one file, `hub/hub.py`.
- **Threads:** one poller per source (router, each Pi-hole) on its own timer, writing to an in-memory state guarded by
  a lock and appending samples to SQLite; the HTTP server reads the state. A source that fails keeps its last values,
  marked stale, with the error text for the panel's status line.
- **Config:** `/config/hub.toml` (Unraid: `/mnt/user/appdata/serverpanel-hub/hub.toml`), created from
  `hub/hub.example.toml` on first start:

  ```toml
  panel_token = ""            # long random string; the panels' HUB_TOKEN
  port = 8787

  [router]
  host = "192.168.1.1"
  password = ""               # admin

  [[pihole]]
  url = "http://192.168.1.2"
  password = ""               # app password

  [[pihole]]
  url = "http://192.168.1.3"
  password = ""
  ```

- **Data:** `hub.db` (SQLite) next to `hub.toml`, so the container has one volume, `/config`. Size stays small (see
  History).
- **Image:** built by a GitHub Actions workflow (`.github/workflows/hub.yml`) when a `hub-v*` tag is pushed (e.g.
  `hub-v0.1.0`), after `--selftest` passes, and published to GHCR as `ghcr.io/sectr99/serverpanel-hub:<version>` and
  `:latest`; ordinary pushes build nothing. The Unraid template is `hub/serverpanel-hub.xml`. `.dockerignore` lets only
  `hub.py` and `hub.example.toml` into the image. For development, `python hub/hub.py --config <path>` runs it
  straight on the PC.

## History

| Table | What | Kept |
|---|---|---|
| `speed` | `ts, down, up`: every 5 s reading (bit/s) | 48 h |
| `speed_min` | 1-minute averages and peaks | 90 days |
| `pihole_10m` | 10-minute totals (queries, blocked) from each Pi-hole's `/api/history` | 90 days |
| `pihole_min` | 1-minute totals per Pi-hole, counted from `/api/queries` for the minute just ended (`recordsFiltered`, and the blocked statuses in the list), picked by the Pi-hole's own clock (its `Date` header: Unraid's was 292 s off) and filed under the hub's minute | 48 h |
| `stats_min` | Each graph series' per-minute average and peak (`grp`, `key`: `pc`/`cpu`, `docker`/`jellyfin/cpu`, `printer`/`noz`...), for the 6 h to 7 d graph windows | 8 days |
| `prints` | One row per print that finished or failed: `start, end, state, layers, name` (start from the printer's `gcode_start_time`). On first start with an empty table, a `prints.csv` next to `hub.toml` (the panels' old card log, same columns) is imported once | always |

About 35,000 rows a day at 5 s: a few MB. Pruning runs hourly. Pi-hole keeps only 24 h itself; the hub's own table is
what makes a 7-day query graph possible later.

## API

Plain HTTP on port 8787. Every request but `/api/v1/health` needs `Authorization: Bearer <panel_token>`, else 401. The
hub never returns a credential. JSON with integer arrays, oldest first; rates in bit/s in single values, and in units of
100 kb/s in chart arrays (as the panel stores them now, so a 7-day array stays small). `-1` in a chart array is a slot
with no reading (the hub wasn't running).

### `GET /api/v1/network`

The Overview tab, the Home tile and the status lines. Panels poll it every 5 s while the Network app shows, every 30 s
otherwise.

```json
{
  "pihole": {
    "n": 2, "up": 2, "error": "",
    "queries": 48210, "blocked": 6120, "pct": 12.7, "clients": 23,
    "blocking": true, "paused_s": 0,
    "history": {"slot_min": 10, "end": 1797112800, "total": [/* 144 */], "blocked": [/* 144 */]},
    "top_blocked": [{"name": "ads.example.com", "count": 812}],
    "top_clients": [{"name": "desktop", "count": 9120}]
  },
  "router": {
    "up": true, "error": "",
    "today_down_mb": 2402.0, "today_up_mb": 48.18,
    "down_bps": 18400000, "up_bps": 1200000,
    "cpu": 7, "mem": 53
  }
}
```

### `GET /api/v1/network/speed?window=5m|1h|24h|7d`

The Speed chart. `5m` is 61 points 5 s apart (the panel's scrolling chart); `1h` 60 x 1 min, `24h` 144 x 10 min,
`7d` 168 x 1 h, averaged, with the window's peak for the "Peak" tile. A slot holds the readings in (t - step, t], so the
longer windows' newest slot is the last complete one. `end` is the unix time of the last point, lined up
to the step, so panels draw the same chart. Polled every 5 s while the Speed tab shows (`5m`), every 60 s for the
longer windows. `now` is the hub's clock when it answered: the panel times its fetches and the chart's slide by the hub's
clock (the difference measured at each fetch), since the two clocks can disagree by minutes (Unraid's was 292 s off).

```json
{"step_s": 5, "end": 1797113425, "now": 1797113426.512, "down": [/* 61 */], "up": [/* 61 */], "peak_down": 1480, "peak_up": 42}
```

### `GET /api/v1/network/queries?window=1h|12h|24h`

The Overview's queries graph, all Pi-holes added: `1h` is 60 one-minute slots from `pihole_min` (ending 15 s back, so
the minute just ended has been counted); `12h` / `24h` are the newest 72 / 144 of Pi-hole's 10-minute slots. `-1` = no
count. Polled every 20 s for `1h`, every 60 s otherwise, while the Overview shows.

```json
{"slot_min": 1, "end": 1797121140, "total": [/* 60 */], "blocked": [/* 60 */]}
```

### `GET /api/v1/network/devices`

The Devices tab, polled every 30 s while it shows. Most DNS queries first, as now.

```json
{"wifi": 18, "wired": 6, "devices": [{"name": "desktop", "ip": "192.168.1.20", "link": "wired", "signal": -1, "queries": 9120}]}
```

### `POST /api/v1/network/pihole/blocking`

The pause button. Body `{"seconds": 300}`; `0` resumes. The hub applies it to every Pi-hole and answers with the new
`blocking` / `paused_s`.

### `POST /api/v1/pc`

Hub 0.9.0, `push = true` under `[pc]`: `tools/pc_agent.py` on the PC sends its readings every 2 s, so the PC opens no
port. Body `{"samples": [[time, {"cpu": 12.9, "cpu_t": 46.0, "gpu": 2.5, "gpu_t": 48.0, "ram": 39.5, "rx_bps": 31256.5, "tx_bps": 57962.4}], ...]}`, oldest
first, time in the PC's clock; reply `{"last": time}`, the newest sample taken. The agent keeps up to an hour of samples
until they are acknowledged, so after a network drop the backlog arrives in pieces of 300 and goes into the graph history
at its own times (the minutes already saved are worked out again). Samples at or before `last` are skipped (resends),
times are capped at the hub's clock, and samples over an hour old are acknowledged but dropped. `pc.up` goes false 10 s
after the newest sample.

Hub 0.10.0: with `agent_token` set in `hub.toml`, this endpoint takes only that token, and the agent's token opens nothing
else (without it, the panel token). The body may also carry `"state": "asleep"` or `"off"`, sent by the agent as Windows
suspends or shuts down (its last samples in the same body): `pc` then reads `{"up": false, "error": "PC asleep",
"away": "asleep", ...}` until a fresh reading, and the panels show the PC as asleep instead of offline.

### `GET /api/v1/stats`

Step 2 (hub 0.2.0): every Server Stats reading in one reply, polled by each panel every 2 s. The hub polls
LibreHardwareMonitor (`[pc]`: five sensor IDs, every 2 s; since hub 0.9.0 the PC can push instead, see `POST /api/v1/pc`), Glances (`[nas]`: quicklook and the network counters every
2 s, sensors and GPU every 6 s, containers every 10 s) and the Unraid API (`unraid_key`, every 30 s), like the panels
did. `up` is false when that source's last poll failed or is too old (10 s; 70 s Unraid; 30 s Docker); the values are
the last ones it got. `null` = unknown (a spun-down disk's temperature, no GPU).

```json
{"pc": {"up": true, "error": "", "cpu": 12.9, "cpu_t": 46.0, "gpu": 2.55, "gpu_t": 48.0, "ram": 39.55},
 "nas": {"up": true, "error": "", "cpu": 1.3, "cpu_t": 44.0, "gpu": 0.0, "gpu_t": 39.0, "ram": 31.1,
         "rx_bps": 94537.31, "tx_bps": 107531.32},
 "unraid": {"up": true, "error": "", "disks": [{"name": "disk1", "pct": 75.02, "size_tb": 9.999, "temp": null}],
            "array_size_kb": 39719878420.0, "array_free_kb": 9919878420.0},
 "docker": {"up": true, "error": "", "containers": [{"name": "jellyfin", "status": "running", "up_s": 21763,
                                                     "cpu": 0.01, "mem_mb": 155.9}]},
 "printer": {"up": true, "error": "", "noz": 22.1, "noz_t": 0, "bed": 19.3, "bed_t": 0, "pct": 0, "mins": 0, "layer": 0,
             "layers": 0, "stage": 0, "err": 0, "speed": 2, "state": "IDLE", "name": "", "fil": "PLA", "fan": [0, 0, 0]}}
```

**Printer** (hub 0.4.0, `[printer]`: host, serial, LAN access code): one MQTT connection to the printer's LAN broker
(TLS 8883, user `bblp`, certificate pinned on first use like the router's) instead of one per panel. Reports carry only
what changed, so the hub merges them; a `pushall` on connect fills in everything once, and a ping every 30 s keeps the
connection checked (`up` false after 90 s of silence). Fans in 10% steps as Bambu's app shows them. `?prints=1` adds
`"prints"`, the print log for the History tab: `{"total", "failed", "secs", "day_h": [14 values, hours printed per
day, the last the latest 24 h], "rows": [{"end", "secs", "ok", "name"}, 8, newest first]}`.

**Graph history** (hub 0.3.0): `?hist=pc|nas|disks|docker|printer|claude&window=15m|30m|1h|6h|24h|7d&since=<end>` adds that group's
series to the reply as `"hist"`: `{"group", "end", "slot_s", "n", "full", "series": {"cpu": {"avg": [...], "max":
[...]}}}`, 360 slots lined up with the clock (2.5 s, 5 s, 10 s, 1 min, 4 min, 28 min), oldest first, a slot covering
`[t, t + slot)`, `null` = no reading. `max` is the slot's highest reading: the long windows draw it as a band over the
average, so spikes don't vanish. With `since` = the `end` a panel already has, only the newer slots come (`full`:
false); a `since` that doesn't line up, or is more than a window old, gets the whole window. Keys: `cpu`, `cpu_t`,
`gpu`, `gpu_t`, `ram`, `rx_bps`, `tx_bps` (the PC's network only with the push agent); `<disk>/temp`, `<disk>/pct`; `<container>/cpu`,
`<container>/mem_mb`; the printer's `noz`, `bed`. Full windows run 20-75 KB (Docker the largest); an update is a few KB.

The hub records every series every 2 s (`StatsHistory`): the last hour in memory for the 15 min to 1 h windows (lost
when the hub restarts; they refill as it runs) and each minute's average and peak in the `stats_min` table (8 days) for
6 h to 7 d. Panels ask for the history of the group on screen only, and poll every 10 s instead of 2 s while asleep.

### `GET /api/v1/printer/camera?after=<frame>`

Hub 0.5.0: the printer's camera (P1 LAN liveview, TLS 6000, certificate pinned on first use as `camera_cert`). The
printer serves only two camera streams at once, so the hub keeps one open while any panel has asked in the last 30 s
and hands every panel the newest frame: a long poll that answers once there's a frame newer than `after` (`200`, a
1280x720 JPEG, ~46 KB, `X-Frame: <its number>`), or `204` after 2 s with none (the stream starting, or stopped: frames
over 5 s old aren't served). About 1 frame a second.

**Claude** (hub 0.7.0, no config): `"claude": {"up", "error", "level", "desc", "five_hour", "seven_day", "age_s"}` for
the Claude row on Home. `level` is status.claude.com's overall indicator, polled every minute (0 operational, 1 minor
or maintenance, 2 major, 3 critical); `desc` its text. `five_hour` and `seven_day` are the Claude plan's usage in
percent, `null` until Claude Code has posted one, 0 once a window's reset time passes; `age_s` is how old that post is.
Hub 0.8.0 adds `five_hour_reset_s` and `seven_day_reset_s` (seconds until that window resets, `null` if unknown) and
records both percentages as the `claude` history group (`?hist=claude`, keys `five_hour`, `seven_day`) for Server
Stats' Claude tab.

### `POST /api/v1/claude`

Hub 0.7.0: `tools/claude_statusline.py`, Claude Code's status line on the PC, posts the `rate_limits` object Claude
Code hands it (`{"five_hour": {"used_percentage", "resets_at"}, "seven_day": {...}}`, Pro/Max plans only) each time
the status line updates; the hub keeps the latest in memory (a restart forgets it until the next post). There's no
API for plan usage, so it only moves while Claude Code is running; use on claude.ai shows up at the next post.

### `GET /api/v1/proxy?url=<https URL, percent-encoded>` and `/api/v1/spotify/<path>`

Hub 0.6.0: HTTPS on the panels' behalf, so the panels open no TLS connection (each cost internal RAM they can't
spare). `proxy` GETs a URL on the radar app's hosts only (`services.arcgisonline.com`, `opengeo.ncep.noaa.gov`,
`api.weather.gov`; anything else: 400) and passes the reply on with its status and Content-Type. `spotify` forwards
GET/PUT/POST/DELETE to `https://api.spotify.com/v1/<path>` with the hub's access token (`[spotify]` in hub.toml:
client_id, client_secret and the refresh token from `tools/spotify_auth.py`; refreshed hourly, and once more on a
401), passing Retry-After through. A login problem comes back as 502 with Spotify's error shape
(`{"error": {"status", "message"}}`). Connections to each host are kept per server thread, and certificates are
verified against the system CAs.

### `GET /api/v1/health`

No token. Version, uptime, and per source: up, last success, last error. For the About page and for checking the
container from a browser.

## Panel changes

- **config.h:** `HUB_URL` (`http://192.168.1.10:8787`) and `HUB_TOKEN` replace `PIHOLE_URL`, `PIHOLE_PASSWORD`,
  `PIHOLE2_*`, `ROUTER_HOST`, `ROUTER_PASSWORD` (in `config.example.h` too).
- **services.cpp:** the Pi-hole and router code (sessions, SOAP, merging, rate maths, the TLS connection) is replaced
  by three plain-HTTP GETs and the pause POST into the same `NetStats`, so `ui.cpp` barely changes. `servicesWant`
  keeps saying what shows, which sets the poll rates above. Jellyfin stays in this task for now.
- **Speed tab:** opens full at once. A window switch (5 min / 1 h / 24 h / 7 d) in the chart card; the smooth scrolling
  stays on the 5-minute view (`livePhase` from the response's `end`). The 61-point arrays grow to fit the largest
  window (168 points), still `uint16_t`.
- **Status lines:** "Hub offline" when the hub doesn't answer; the source's own error (from `error`) when it answers
  but a source is down.
- **About page:** the hub's address and whether it answers.
- **Preview:** unchanged; it fills `NetStats` directly.

## Security

Reviewed 2026-12-12 (hub 0.1.2).

- **The token** goes over plain HTTP on the LAN, like the Jellyfin key does. It grants reading the dashboard data and
  the panels' own control (Pi-hole pause), never the router or Pi-hole credentials. Compared in constant time; every
  endpoint but `/api/v1/health` needs it. Since 0.10.0 the PC agent can have its own, `agent_token`, good only for
  `POST /api/v1/pc`. Browsers can't use it from another site: the `Authorization` header needs a
  CORS preflight the hub never allows.
- **Credentials:** `hub.toml` in appdata, outside the repo and the image (`.dockerignore` lets only `hub.py` and the
  example in). Created owner-only (600); the hub warns at start if others can read it. Never logged or served.
- **The router's certificate is pinned.** It is self-signed, so the hub remembers its SHA-256 on the first connection
  (in `hub.db`) and refuses to log in if it changes, before sending the admin password: a device on the LAN posing as
  the router doesn't get it. After a genuine change (a reset or firmware update) the log gives the new fingerprint to
  put in `hub.toml` as `cert = "..."` under `[router]`.
- **The health page** (no token) names sources `router`, `pihole 1`, `pihole 2`: no addresses.
- **Requests:** a connection that stalls is dropped after 10 s; POST bodies are capped at 1 KB and validated; SQL is
  parameterised.
- **The container** runs as `nobody:users` (99:100), not root, so `/config` on the host must belong to it. The Unraid
  template adds `--read-only --tmpfs /tmp:size=16m --cap-drop=ALL --security-opt=no-new-privileges`: a read-only
  filesystem except `/config`, no Linux capabilities, no privilege escalation. Not privileged, no Docker socket, bridge
  network with one port.
- **The image** has no pip packages. The workflow runs only GitHub's own checkout action, pinned to a commit, and the
  docker CLI; it rebuilds the newest release monthly on a freshly pulled base image for Debian's security fixes (once
  the workflow is on the default branch).
- **Accepted:** plain HTTP between the panels and the hub (TLS would bring back the panels' internal RAM limits), and
  the hub's Pi-hole logins over plain HTTP, as the panels' were. Pi-hole can serve HTTPS if that changes.

### Upgrading an install from before 0.1.2

1. Stop the container. In the Unraid terminal: `chown -R 99:100 /mnt/user/appdata/serverpanel-hub` and
   `chmod 600 /mnt/user/appdata/serverpanel-hub/hub.toml`.
2. Edit the container (Advanced View), and set **Extra Parameters** to
   `--read-only --tmpfs /tmp:size=16m --cap-drop=ALL --security-opt=no-new-privileges`.
3. Apply: Unraid pulls the new image and starts it. The log shows `router: certificate pinned` once.

## Plan

1. `hub/hub.py` with the router and Pi-hole pollers, the state, SQLite history and the API; run it on the PC against
   the real router and Pi-holes, and check the responses against what the panels show now. One runnable check
   (`python hub/hub.py --selftest`) for the rate maths and the history rollups.
2. Dockerfile, Unraid template, GHCR workflow; install it on Unraid.
3. Panel: `services.cpp` switched to the hub, Speed tab windows; flash panel B, compare with A and D, then all panels.
4. Docs: SETUP.md (installing the hub), DESIGN.md, CLAUDE.md, STATUS.md.

## Open questions

- **Image:** GHCR built by GitHub Actions (anyone using the repo can install from the template), or built on the
  Unraid host from the repo (nothing published)?
- **Port:** 8787 unless something on the host already uses it.
- **Repo users without a Docker host:** step 1 drops the panel's direct Pi-hole/router code. Fine for this project, but
  the README would then list the hub as required for the Network app.
