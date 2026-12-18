# ServerPanel design

The stable reference: goals, screens, look, architecture and how to extend them. Current state and open work: [STATUS.md](STATUS.md). Commands and hard rules: [../CLAUDE.md](../CLAUDE.md).

## Goals
- A showpiece "command center" of 7" touch panels under the user's 45" LG ultrawide, plus the server area.
- Each panel runs the same firmware and picks its **Function** in settings (Server Stats, Jellyfin, Home, Network, Weather Radar, Spotify, Printer). No fixed left/centre/right roles (the user's explicit choice).
- At a glance: live and recent state of the PC, NAS, containers, 3D printer and local weather. Detail is one tap away, never crowded onto the main view.
- Polish matters: smooth graphs, consistent palette, no glitches, no stale or misleading data (offline states are explicit).
- Lean on resources: internal RAM is the tight budget (see Memory). Download only what's on screen.

## Hardware
Waveshare ESP32-P4-WIFI6-Touch-LCD-7B: P4 rev v3.2 (eco7 ROM), 32 MB PSRAM, 32 MB flash (16 MB used), 1024x600 EK79007 MIPI-DSI, GT911 touch (mounted 180°), ESP32-C6 for Wi-Fi over esp_hosted (SDIO), CH343 USB-UART (log + flashing), USB-A port for the macro pad (TinyUSB HID). Pins and quirks: CLAUDE.md.

## Screens
```
boot/wake -> Function (settings "Opens to") ─┬─ Server Stats: dock tabs Desktop | NAS | Storage | Docker, swipe L/R
                                             │    tap a reading/disk/container -> full-screen graph (back chevron)
                                             ├─ Printer: dock tabs Live | Temps | History | Timelapses
                                             │    Live: tap camera -> full-screen camera
                                             ├─ Jellyfin: dock tabs Now playing | Recently added
                                             ├─ Network: dock tabs Overview (Pi-hole) | Devices (router; tap = next page) | Speed
                                             ├─ Weather Radar: map + loop; place chip -> location sheet (ZIP keypad);
                                             │    alert banner -> alert sheet (tap = next alert)
                                             ├─ Spotify: album art + track, seek bar, transport, like, volume
                                             └─ Home: date, big clock, weather, systems list + 6 live app modules (2x3, full)
swipe up anywhere, or the dock's Home button -> Home. Sliders/gear (status line) -> Settings: a menu of
Display | Night | a page per app (the tab it opens on, its options, its sources) | About.
```
| Page | Content |
|---|---|
| Desktop (LHM) | 5 ring gauges (CPU, CPU temp, GPU, GPU temp, memory) + LOAD and TEMPERATURE graph cards |
| NAS (Glances) | 6 gauges (+ array) + NETWORK (down/up, sqrt axis, own peaks) + TEMPERATURE cards |
| Storage (Unraid API) | array summary + disk rows (temp pill, "asleep" when spun down) |
| Docker (Glances) | container rows (status dot, CPU %, memory), sorted by name |
| Printer app (Bambu P1S) | Live: camera 620x348 + progress module + column (job, nozzle/bed with target meters, fans). Temps: both now + graphs. History: the hub's print log in a table, totals, hours per day (14 days). Timelapses: the 6 newest `/timelapse` folders with their last frame (playback not yet) |
| Weather Radar | 1000x528 map: place chip, conditions card (now + 2 forecast periods or "No NWS alerts"), alert banner, zoom (Local/Regional/Wide), frame time + loop bar, dBZ legend + credits |
| Spotify | Dock tabs Now playing / Library / Devices. Player: art 420x420 left; right: state light + device, title (2 lines), artist / album, progress meter (tap or drag), times, 6 round buttons (like, shuffle, prev, play/pause lit, next, repeat), volume meter (drag; dimmed when the device has fixed volume) |
| Jellyfin | Now playing: the first stream big (poster 200x300, state light + device, title, episode, tags for direct play / transcode and resolution, viewer, progress meter); right column: the second stream (+N more), the NAS's CPU and outgoing rate, library counts. Recently added: 14 posters, 2 rows of 7, newest 3 marked |
| Network | Overview (Pi-hole): queries, blocked (meter), active clients, blocking light + Pause 5 min / Resume; queries as bars (allowed grey over blocked orange) over 1 h (1-minute bars), 12 h (10-minute) or 24 h (30-minute), switch in the card, opens on 12 h; top blocked domains and top clients. Devices (router): down/up today with the current rate, Wi-Fi and wired counts; table of devices (name, IP, link, signal meter, Pi-hole queries today), 8 per page, most queries first. Speed: down/up now, the window's peak, router CPU/memory; a chart (download a filled curve, upload a line) over 5 min / 1 h / 24 h / 7 d, the 5-minute one sliding smoothly (5 frames a second while it shows, held while a finger is down). All from the hub |

## Look ("Instrument", 2026-12-11; mockups in the Design canvas artifact, B boards)
- Flat black `#050505`, modules `#111112` with a 1 px `#1F1F21` border, radius 10 (`card`). Text `#EDEBE6`, muted `#85837E`, dim `#4A4946`. One accent, orange `#FF5B1F` (`C_CYAN` = series 1); series 2 is off-white/grey. Green `#5BE38A` is only for status lights (`led`); amber and red only for warn/crit. Palette `BASE[]` in ui.cpp, scaled for night mode.
- Type: JetBrains Mono (`tools/fonts/JetBrainsMono-VF.ttf`, borrowed family `mono` in mkfonts.py) for labels (`F_LABEL` 13 px, upper case, +2 px tracking, via `label()`), readings (`F_MONO`/`F_MONOM`/`F_MONOL`, `F_NUM` 72, `F_XL` 150 thin for Home's clock); Inter for names and body text. Icons: Material Symbols (`ICON_*`).
- Grid: margin 16, status line 0-44 (`TOP`=52), dock 64 px at the bottom (`STATS_BOTTOM` = 522).
- Components (ui.cpp): `statusBar` (dot + TITLE / SUB, state light, Wi-Fi bars, clock, sliders), `dock` (Home + tab pills), `card`, `meter` (LED segments), `led`, `label`, `heroCard`, `barCard`, `chart`, `segmented` (lit detent off-white), `toggle` (orange), `stepper`, `button`, `textFit`, `roundCorners`.
- Graphs: 360 points per window (15/30/60 min, 6 h / 24 h / 7 d), each point the mean of its slot's readings, display-only 9-point smoothing; gaps stay gaps. The server graphs' points come from the hub, which records around the clock, so they open full; the long windows add each slot's peak as a faint band above the line.

## Data sources
| Source | Protocol | Cadence | Task | Notes |
|---|---|---|---|---|
| Server stats (the hub: PC, NAS, Unraid, Docker) | hub `GET /api/v1/stats`, plain HTTP, Bearer token, keep-alive | 2 s | fetch (core 0, prio 1) | the PC pushes 5 readings every 2 s (`tools/pc_agent.py`, late ones after a drop backfilled; or the hub polls LibreHardwareMonitor), Glances (quicklook + network 2 s, sensors + GPU 6 s, containers 10 s) and the Unraid API (30 s); a source marked not `up` leaves the panel's last values, which its age checks blank |
| Printer P1S | the hub (`/api/v1/stats`, `printer`; the hub keeps one MQTT connection) | 2 s with the stats | fetch (prio 1) | |
| Printer camera | the hub (`/api/v1/printer/camera`, long poll; the hub keeps the printer's TLS 6000 stream, which allows only two clients) | ~1 fps 1280x720 | printer-cam (idle prio) | only while printer page/full camera shows; decoded at 1/2 on core 0 |
| Radar map | Esri World Dark Gray tiles (Base jpg + Reference png), HTTPS | once per place+zoom, kept | radar (idle prio) | CARTO now needs an API key (watermark) |
| Radar frames | NOAA MRMS `conus_bref_qcd` WMS GetMap PNG, HTTPS, `TIME=` | 10 frames x 6 min, every 5 min | radar | CONUS only |
| Weather | api.weather.gov `/points`, station obs, forecast, `/alerts/active?point=` | obs+forecast 10 min, alerts 2 min | radar | needs User-Agent; °F/mph |
| ZIP lookup | api.zippopotam.us (HTTP) | on demand | radar | saved in Settings |
| Spotify | Web API `GET /me/player` (HTTPS), controls `/me/player/*`, Liked Songs `/me/library` | 2 s playing, 5 s idle; 700 ms after a control | spotify (idle prio, only while shown) | token from `accounts.spotify.com` hourly; art from `i.scdn.co` over plain HTTP |
| Jellyfin | `/Sessions`, `/Items/Counts`, `/Items/Latest` (falls back to `/Users/<id>/Items/Latest`), poster `/Items/<id>/Images/Primary?fillWidth&fillHeight&format=Jpg`, plain HTTP, `Authorization: MediaBrowser Token=` | sessions 3 s shown, 15 s not; library 10 min and on opening | services (idle prio) | NAS load on its Now playing tab comes from Glances |
| Hub (Pi-hole 6 and the Netgear MR80, [HUB.md](HUB.md)) | `/api/v1/network`, `/api/v1/network/speed?window=`, `/api/v1/network/devices`, POST `/api/v1/network/pihole/blocking`; plain HTTP, `Authorization: Bearer` | network 5 s shown, 30 s not; speed just after each 5 s reading (5 min) or 60 s; devices 30 s on their tab | services | the hub polls the router (traffic meter every 5 s) and the Pi-holes once for all panels and keeps the history; per-device traffic would need Dynamic QoS (left off: it slows the router) |
| NTP | pool.ntp.org | system | - | TZ in config.h |

All panels poll on even wall-clock seconds and redraw on the second, so side-by-side panels match.

## Architecture
- `loop()` (core 1): touch every 20 ms; copies `shared`; redraws only on change (new data round, camera/radar frame, minute, touch) within a ~1/s budget, plus a follow-up redraw 200 ms after a tap; OTA; sleep/backlight/night.
- Image work stays in ui.cpp (platform-free, so the preview runs it): camera half-size decode `uiCamDecode`, radar `uiRadarLayer`/`uiRadarCompose`. Tasks decode on core 0 and hand finished sprites over under a mutex; `loop()` only try-locks (never waits).
- Hand-over pattern for a new background source: own task + lock-protected slot + `xxxPump()` called from `loop()` that calls a `ui*` setter and returns "redraw?".

## Memory (internal RAM is the budget)
- ~140 KB free after boot. mbedTLS allocates in PSRAM (allocator swapped in `setup()`), so a TLS connection costs ~10 KB of internal RAM, not ~35 KB (+30 KB per handshake) as before 2026-10-27. The older safeguard stays for now: camera, radar and Spotify take turns.
- Received TCP data queues in internal RAM (64 KB window per socket): a large fast download read by an idle-priority task dips it (Spotify album art did, to 40 KB; now 16 KB Range pieces).
- Everything big lives in PSRAM: sprites (`setPsram(true)`), JSON (`JsonDocument doc(&psram)`), buffers (`ps_malloc`), structs over 4 KB (heap).
- Library busy-waits (HTTPClient) + the 5 s task watchdog: keep network timeouts under 5 s above idle priority.
- The log's "RAM: new low" / "RAM free X KB, lowest Y KB" lines are the gauge. Healthy floor so far: ~66-75 KB before the PSRAM TLS swap; ~105 KB after (panel D, Spotify playing, printer connected).

## Extending
- **Page:** append to `Page` (saved by number), add a `draw*Page` + case in `uiDraw`, a `startL` label, history `Hist` if graphed (add to `ALL_HIST`), preview shot (gear tap moves 22 px left per page).
- **App:** append to `Function` (+ `fnL` label), module in `drawLauncher` `apps[]` (2x3 is full: a seventh needs a new layout), dispatch in `uiDraw` like `FN_RADAR`.
- **Setting:** append a field to `Settings` (never reorder), default in the `settings` initializer + config.h, clamp in `loadSettings`.
- **Network source:** its own task or the fetch task; timeouts < 5 s; TLS only if it fits the budget above; JSON via PSRAM allocator and an ArduinoJson filter.
- **Verify:** preview (`tools/build-preview.sh ... samples`; sample data via `tools/preview_data.py`), build, flash the test panel, read the log (`tools/serial_log.py`). The preview draws in the panel's real pixel format (rgb565_nonswapped), so format bugs show up there.
