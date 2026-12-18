# Status (2026-12-12)

Where things stand, to resume from. Update this file at the end of a session. Design and how-tos: [DESIGN.md](DESIGN.md).

## Panels
| Panel | Build | Notes |
|---|---|---|
| A | `main` 2026-12-12 (3d9ae3d): stats, graph history and the printer from the hub (hub 0.4.0) | `p4-ota` default target |
| B (test panel) | `main` 2026-12-12 (3d9ae3d): stats, graph history and the printer from the hub (hub 0.4.0) | records the timelapse (`TIMELAPSE_MAC`); on Wi-Fi now, logs on its card |
| D | `main` 2026-12-12 (3d9ae3d): stats, graph history and the printer from the hub (hub 0.4.0) | added 2026-10-25 (USB flash on COM12, factory demo's NVS erased first); first-boot defaults |

Panel C was faulty and returned. IPs and MACs: comments in `ota.ini` (git-ignored). Flash any panel by IP: `pio run -e p4-ota -t upload --upload-port <ip>`. Location (radar ZIP) and settings are per panel.

## New: PC agent log, its own token, asleep state (2026-12-18; hub 0.10.0 written, firmware built, neither deployed yet)
- The agent logs to `tools/pc_agent.log` (100 KB + one old file), including crashes and a sensor that starts failing.
- Settings moved from `src/config.h` to the git-ignored `tools/pc_agent.toml` (template `pc_agent.example.toml`); its token is the hub's new `agent_token`, the only token `POST /api/v1/pc` takes once set, and good for nothing else.
- As Windows suspends (PowerRegisterSuspendResumeNotification) or shuts down (CTRL_SHUTDOWN_EVENT), the agent posts `"state": "asleep"/"off"`; the hub's `pc` gets `away` and the error "PC asleep"/"PC shut down" until a fresh reading; the firmware (`Data.pcAway`) shows "ASLEEP / 5 min ago" with a muted light on the PC page and its details instead of a red OFFLINE. Fast Startup shutdowns hibernate, so they read as asleep.
- Tested: hub selftest; end to end with a test hub (agent token only on /pc, panel token refused there, asleep shown and cleared by the next reading, the agent's own suspend callback fired by hand). Not yet tested: a real sleep or shutdown, the firmware on a panel.

## New: PC agent replaces LibreHardwareMonitor's web server (2026-12-18; hub 0.9.0 written, not released yet)
- `tools/pc_agent.py` (standard library, Windows) pushes cpu, cpu_t, gpu (D3D 3D via PDH, like Task Manager), gpu_t (the graphics kernel's adapter perf data, as Task Manager; NVML cost ~20 MB more) and ram to the hub's new `POST /api/v1/pc` every 2 s; the PC opens no port. It keeps up to an hour of unacknowledged readings and sends them after a drop; the hub (`PCPush`, `StatsHistory.add`) files them at their own times and rewrites the saved minutes, so graphs have no gap. Opt in with `push = true` under `[pc]`; the LibreHardwareMonitor poller stays for anyone without it.
- CPU package temperature: PawnIO's `IntelMSR.bin` (copied from LibreHardwareMonitor 0.9.6's embedded resources into `tools/`, git-ignored) through the installed `PawnIOLib.dll`; needs admin, so the agent runs as a SYSTEM scheduled task (docs/SETUP.md). PawnIO attribution is in the README and the agent's docstring.
- Tested: hub selftest (resends, backfill into memory and stats_min, bad bodies, clock ahead); end to end on the PC through a relay with a 20 s fake drop: no gaps in the 15 m window. Readings match LibreHardwareMonitor's. Not yet tested: the CPU temperature (needs an admin run), the scheduled task, GPU 3D load under real load, hub 0.9.0 on Unraid.
- Running as a SYSTEM scheduled task since 2026-12-18; the hub on Unraid is on 0.9.0 with push = true and gets readings. About 23 MB private memory. The task must point at the real python.exe (`sys.executable`): SYSTEM can't start the WindowsApps alias (task result 0x80070780).
- Found: on this PC `/intelcpu/0/temperature/8` is "CPU Core #7", not the package as hub.example.toml claimed; the agent reads the package.

## New: Claude on Home and in Server Stats (2026-12-14; hub 0.8.0 released; on all three panels)
- Server Stats has a fifth tab, CLAUDE (`PAGE_CLAUDE`, after the old `PAGE_PRINTER` number; not a start page; `statsTab`/`tabPage` map dock index to page): 5-hour and weekly tiles with reset countdowns, the status, and two bar charts (5-hour, weekly; 45 bars, each its stretch's highest reading) over 24 h or 7 d from the hub's `claude` history group (its own window, `claudeWin`, not the global graph setting). Tapping Home's Claude row opens it. Needs hub 0.8.0: an older hub answers `?hist=claude` with 400, which fails the whole stats poll while the tab shows.
- Wi-Fi recovery in loop(): after 30 s down, `WiFi.disconnect(); WiFi.begin()` every 30 s; after 10 min, reboot. On 2026-12-13 at 21:46 and 21:50 the Wi-Fi dropped twice and all three panels stayed offline until reset by hand.
- The PC's firewall flipped the Ethernet adapter to Public at 02:06 on 2026-12-14 (Windows saw a second network identity on the cable: likely an IPv6 router advertisement from another device, maybe the AT&T gateway in front of the Netgear), which blocked LibreHardwareMonitor and OTA until the adapter was restarted. Suggested to the user: LocalSubnet-scoped allow rules on every profile.
- Home's Systems list has a fourth row, CLAUDE: a light for status.claude.com's overall indicator (the hub polls it every minute) and the plan's 5-hour and weekly usage, amber from 75%, red from 90%.
- Usage has no API: `tools/claude_statusline.py` is Claude Code's status line on the PC and posts its `rate_limits` to the hub's `POST /api/v1/claude`; it only moves while Claude Code runs. The `statusLine` entry is in the user's `~/.claude/settings.json` (SETUP.md).
- Also 2026-12-13/14: the dead mbedTLS PSRAM allocator swap and the unused `PRINTER_SUB` define removed.
- The usage also comes from a Claude Code mod, `serverpanel-usage` (the user's dev-mods folder, not in this repo): its `session.measure` hook posts the rate limits to the hub. The hub keeps the latest usage in memory only, so a hub restart blanks it until the next post.

## New: firmware optimization pass (2026-12-13; on all three panels)
- Internal RAM: graph points share the PSRAM pool with the peaks (`Hist::v` is a pointer); `Data` (shared and loop's copy) and services' Jellyfin/NetStats copies in PSRAM via `psNew<T>()` (psram_json.h). Static internal RAM 229 KB -> 83 KB; free internal RAM after boot ~170 KB -> ~300 KB, lowest ~200 KB with camera, radar and Spotify all used.
- Task stacks cut to measured peaks (the "stacks free" log line every 10 min; Spotify logs its own when it stops): loop 24->18 KB (peak ~9.6), fetch 12->8 (2.6), printer-cam 16->8 (1.8), services 16->10 (2.5), spotify 16->10 (album art decodes fine), radar stays 16 (8.7).
- Loop watchdog (`enableLoopWDT`, fed during OTA): B froze once mid-OTA on 2026-12-12 with nothing in its log; a hang now reboots with a core dump.
- Every app has a settings gear that opens its own Settings page (`SEC_OF[app]`); the radar got a Home button in its strip.
- SPOTIFY_* removed from the user's config.h (the hub holds the login).
- Maybe later: drop the camera/radar/Spotify turn-taking in main.cpp now there's no TLS (kept for now, it costs nothing).

## New: no TLS on the panels: the radar's and Spotify's HTTPS through the hub (2026-12-12; hub 0.6.0, released and on all panels)
- The hub makes the radar app's HTTPS requests (`/api/v1/proxy?url=`, Esri/NOAA/weather.gov only) and Spotify's Web API calls (`/api/v1/spotify/<path>`, with the login in `[spotify]` in hub.toml and the token refreshed on the hub); the panels talk plain HTTP to it. The panels now open no TLS connection at all. `tools/spotify_auth.py` prints the hub.toml block instead of writing config.h. The camera/radar/Spotify turn-taking stays for now (check on B whether it's still needed).
- Crash fix (in the same firmware): at 23:07 all three panels crashed when the hub restarted for 0.5.0. The fetch task's stack overflowed: `Data` (9.6 KB, 552 B more with the print log) lived on its 12 KB stack, and an HTTP error's log line needed more. Its copy is in PSRAM now; the "hub: stats -> HTTP" line logs the task's least free stack. A and D still run the old firmware and will crash again whenever the hub restarts.
- Tested: local hub against the live services (tiles, radar, weather, Spotify player and devices; other hosts refused); self-test; firmware build (internal RAM 70.0%); preview.
- Next: the user adds `[spotify]` to hub.toml (values from config.h's SPOTIFY_*, then delete those lines), release 0.6.0, update the container, flash B, test radar, Spotify, camera and the rest on B, then A and D.

## New: the hub restreams the printer's camera (2026-12-12; hub 0.5.0 written, not released or flashed yet)
- The printer serves only two camera streams: with three panels on the Printer app, one got no camera (A's log: `camera connect failed`; a third connection from the PC timed out too). The hub now keeps one stream while any panel watches and long-polls the newest frame to each (`/api/v1/printer/camera`); panels fetch over plain HTTP, no TLS. Tested from a local hub against the real printer: 14 frames in 15 s, ~46 KB each.
- Next: release 0.5.0, update the container, flash B, check all three show the camera, then A and D.

## New: the hub, step 4: the printer (2026-12-12; hub 0.4.0 on Unraid, all panels on it)
- The hub keeps one MQTT connection to the printer (`[printer]` in hub.toml: host, serial, code; certificate pinned on first use) and serves its status in `/api/v1/stats`, its nozzle/bed graph history like the server series, and the print log (`prints` table, `?prints=1`). A `prints.csv` next to hub.toml is imported once into an empty log (the panels' old card file).
- Panels: no MQTT (PubSubClient removed); the printer arrives with the stats every 2 s. The camera and B's timelapse stay direct. No graph records on the panel any more: the tiers, the card history file and `uiSample` are gone (`setLive` keeps the detail's "Now"). Internal RAM use 71.1% -> 70.2% at build.
- Cleanup: the 18 unused PC/NAS/Unraid/Pi-hole/router defines removed from config.h (backup in the session scratchpad); `PRINTER_SN` stays until it's copied into hub.toml.
- Tested: hub self-test; a local hub against the real printer (state, temps, history); firmware build; preview.
- Done: `[printer]` in hub.toml, 0.4.0 on Unraid (all 8 sources up), all panels flashed. B's boot: lowest internal RAM 132 KB (59 KB with the panel's own MQTT). The print log starts empty (D's one-line prints.csv not imported). Timelapse off: the user cleared `TIMELAPSE_MAC` (it named neither B nor D).

## New: the hub, steps 2 and 3: server stats and graph history (2026-12-12)
- Hub 0.2.0 (on Unraid, all panels on it): the hub polls the PC (LibreHardwareMonitor), the NAS (Glances, the Unraid API) and Docker; panels read `/api/v1/stats`. The PC/NAS addresses, sensor IDs and the Unraid key moved into `hub.toml`.
- Hub 0.3.0 (tagged, to install on Unraid): records every server series every 2 s (the last hour in memory, minute avg/max in `stats_min` for 8 days) and serves the graph on screen with the stats (`?hist=&window=&since=`: the whole window first, then only new points). Long windows draw the minute peaks as a band; the detail's Max is the real peak. HTTP/1.1 keep-alive for the occasional `hub: stats -> HTTP -1`. Panels poll every 10 s while asleep; the card's history file holds only the printer series now (`HIST_VERSION` 2).
- Next: update the container, flash B, check the log (no more -1s) and the graphs (open full, bands on 6 h+), then A and D.

## New: the hub, step 1: the Network app's router and Pi-holes (2026-12-12; hub 0.1.3 on Unraid, all panels on it)
- `hub/` ([HUB.md](HUB.md)): a Docker container on Unraid (`ghcr.io/sectr99/serverpanel-hub`, port 8787, appdata `/mnt/user/appdata/serverpanel-hub`) polls the router and both Pi-holes once for every panel, keeps history (speed every 5 s for 48 h, 1-minute averages and Pi-hole 10-minute totals for 90 days) and serves JSON with one token. The router and Pi-hole credentials moved into its `hub.toml`; `config.h` has `HUB_URL` / `HUB_TOKEN` (the old `PIHOLE_*` / `ROUTER_*` lines in config.h are unused: delete once A and D are on the hub).
- All three panels run the hub build. Tested on D (which this session first called B by mistake): the user confirmed the Speed chart slides smoothly. The Overview's queries graph has 1 h / 12 h / 24 h views (opens on 12 h); 1 h uses the hub's per-minute counts (hub 0.1.3).
- Releases: `hub-v0.1.0` (first), `0.1.1` (sends its clock: Unraid's clock is 292 s behind and made the chart jump), `0.1.2` (security review: runs as 99:100, read-only container with no capabilities, router certificate pinned on first use, `hub.toml` 600, connection timeouts, no addresses on the health page, workflow without third-party actions and a monthly rebuild once on `main`). `0.1.3` (per-minute Pi-hole counts for the 1 h queries graph, each Pi-hole's minutes picked by its own clock). Committed and pushed on `ui-refresh`.
- Plan for later steps (each its own decision): PC/NAS stats, radar frames built on the hub, Spotify and Jellyfin, the printer's MQTT status.
- Unraid's clock is 292 s slow: the panels time the chart by the hub's clock, but the hub's history is stamped with it. The user was told to turn on NTP in Unraid (Settings > Date and Time).

## New: Network Speed tab (2026-12-12; on all panels)
- Down/up now, the window's peak, the router's CPU and memory, and a chart over 5 min / 1 h / 24 h / 7 d (switch in the chart card). The user asked for less frequent polling with smoothing ("a flowing curve"): speeds over at least 15 s plus a moving average, drawn as a Catmull-Rom curve.
- The 5-minute view runs one reading behind and slides smoothly: 5 frames a second while it shows (a frame takes ~70 ms; skipped while a finger is down so swipes aren't cut short), fetched 1.5 s after each hub reading, timed by the hub's clock. The panel backs off 3 s after a failed fetch (it retried every 200 ms while the hub restarted).

## New: radar loading (2026-12-12; on all panels)
- The map shows as soon as it loads (before any radar frame); the newest frame is fetched first and shown at once, then the rest; failed frames are dropped from the loop. The loop speed is a setting (1.6 / 1 / 0.5 s a frame). The saved place's base map is read from the card once, 20 s after boot, while the radar is closed.
- Reading the base map from the card still takes 6-7 s (~330 KB/s). A 16 KB internal DMA bounce buffer for the reads didn't help (6.4-7.2 s) and was reverted; 64-byte-aligned buffers are untried.

## New: settings menu with a page per app; poster cache (2026-12-12; on all panels, not yet tried by touch)
- Settings has a menu on the left: Display (Opens to, brightness, sleep, photos while asleep, clock), Night, then a page per app (Server Stats, Printer, Weather Radar, Spotify, Jellyfin, Network) and About (Wi-Fi, IP, uptime, RAM, build time, restart). Each app page picks the tab the app opens on (`Settings.appTab[]`, by Function; Jellyfin has Auto) and shows its sources' state.
- New settings (appended to `Settings`): photos while asleep (`photoFrame`), wake onto the printer when a print finishes or fails, not at night (`printWake`, main.cpp), the radar's loop speed (`radarSpeed`) and zoom, the Network pause length (`netPauseMin`: 1/5/30/60 min). The radar location button opens the radar's ZIP sheet.
- Jellyfin posters are cached decoded on the card (`/jellyfin/<width>/<item id>.raw`, 30 days, never pruned). Seen on D's card: 13 posters of 46 KB.

## New: Jellyfin and Network apps replace the macro pad and Stream Deck (2026-12-12; on panels A, B and D)
- Jellyfin (Now playing / Recently added) and Network (Pi-hole Overview / router Devices) apps, in `src/services.cpp` (one idle-priority task) and ui.cpp. Mocked up first on the Design canvas (bottom row).
- They took over the Function numbers 1 and 3, so a panel set to open to the macro pad or Stream Deck opens to Jellyfin or Network. The USB keyboard (TinyUSB HID), `companion.cpp` and `MACRO_KEYS` / `COMPANION_*` are gone (internal RAM use 76% -> 70% at build).
- Router: the MR80 answers SOAP on HTTPS 443 (`LoginMethod 2.0`, SOAP 3.78); tested 2026-12-12 with a scratch script: login, `GetAttachDevice2` (29 devices with names, band, signal, brand/type, mesh node), `GetTrafficMeterStatistics` (traffic meter is on), `WANIPConnection#GetInfo` all answer. Per-device Upload/Download are 0 and `GetCurrentBandwidthByMAC` returns 402: they need Dynamic QoS, which the user wants left off (it slows the router). Current speed = the traffic meter's change over 30 s.
- Keys are in config.h (Pi-hole's API is at the NAS, port 8155). Flashed to B 2026-12-12: the user confirmed the device table, today's traffic and the Jellyfin posters show; no errors or crashes in the log; internal RAM low 100 KB. Jellyfin uses the newer `/Items/Latest` route.
- A second Pi-hole (`PIHOLE2_URL`/`PIHOLE2_PASSWORD`, 2026-12-12): both are polled and summed in `piMerge` (histories matched by timestamp, top lists by domain/IP); the status line says "1 of 2 answering" when one is silent. Builds; not tried with a second instance yet (its address is unknown).
- Flashed to A and D 2026-12-12. To do: cache posters on the card.

## New: Instrument theme and app model (2026-12-11; on panel B, not yet tried by touch)
The user chose mockup B "Instrument" (Design canvas artifact https://claude.ai/artifact/1Q3LMMjAJvxcbkoioV76dg). Done in ui.cpp:
- New palette, JetBrains Mono fonts (`mkfonts.py inter`), flat modules, LED meters, a 44 px status line, a bottom dock with a Home button. The photo/sky backgrounds and frosted glass are gone (the card's `/backgrounds` and `/icons/logos` are no longer read). `tools/skies.py` (untracked) is unused now.
- The printer is its own app (`FN_PRINTER`, appended), with dock tabs Live / Temps / History / Timelapses. Server Stats has 4 tabs. A saved printer start page becomes the Printer Function (main.cpp).
- The launcher is "Home": a big clock, the weather, a systems list and 6 live app modules.
- Restyled: Desktop, NAS, Storage, Docker, the detail views, the full-screen camera, Settings (and the macro pad and Stream Deck, since replaced).
- Spotify (dock tabs Now playing / Library / Devices; the volume is now a meter row, no slider mode) and the radar (place tag, conditions module, zoom, frame strip, ZIP and alert sheets) are restyled too. The radar keeps its full-width map with a strip, no dock. Settings has no Apps section yet (the mockup's per-app options).
- To do: try it on B by touch (dock taps, Home modules, Spotify seek/volume drags, Timelapses with real recordings); then flash A and D.

## Done and tested
- Pages: Desktop, NAS, Storage, Docker, Printer (camera first, full-screen camera).
- Apps: Weather Radar (NOAA loop over Esri map, ZIP location sheet, NWS conditions/forecast/alerts with alert sheet), Launcher (2 wide tiles over 3).
- Performance: redraw only on change; keep-alive HTTP; filtered JSON; camera decode on core 0; Glances sensors/gpu every 6 s; touch I2C 400 kHz; idle-friendly task waits.
- Stability fixes: watchdog (radar label decode per frame; HTTPClient busy-wait -> radar task at idle priority, timeouts < 5 s, MQTT socket timeout 3 s); RAM (camera/radar take turns; radar frees TLS on stop; JSON in PSRAM; MQTT paused during radar).
- Network speed computed from Glances byte counters (panels now agree).

## New: Spotify app (2026-10-27; working on panel D, committed)
Launcher app and Function (`FN_SPOTIFY`): `src/spotify.cpp` + the screen in ui.cpp; setup in SETUP.md (the user's Spotify developer app, Premium, `tools/spotify_auth.py`; done, values in config.h). The launcher became two wide tiles over three. Tested on D: state, art, next/previous, volume and seek by tap or drag (a drag that starts on a slider sets it on release: `uiDrag`, `GEST_DRAG`). Fixed on the way:
- Opening it wedged the Wi-Fi link (internal RAM 35-39 KB): mbedTLS then allocated in PSRAM (a `tlsCalloc` swap in main.cpp, removed once the panels stopped using TLS). Printer MQTT dropped from ~35 KB to ~10 KB internal.
- Album art fetched whole dipped RAM to 40 KB (TCP window queued in internal RAM for an idle-priority reader): now 16 KB Range pieces. Lowest seen since: 105 KB.
- HTTP 204 replies (volume, seek) hung the task: HTTPClient read on with no Content-Length. Not read now.
The screen is now Car Thing style (art-tinted background, big title, button strip, volume slider in the strip), and every icon on the panel is a Material Symbol (`tools/mkfonts.py icons`).
Not yet tried: like (`/me/library` scopes), shuffle/repeat, a phone as the device. Panels A and B don't have this build.

## Open: camera watchdog crash (2026-10-26; fix on all panels 2026-10-27, not yet proven)
Panel D crashed the same way on 2026-10-27 (core dump: `camTask` -> `uiCamDecode`, IDLE0 starved). A, B and D all run the fix now (committed 2026-10-27); it still needs a long printer-page session to confirm.
Panel B rebooted on the task watchdog (IDLE0 starved 5 s) while the camera task (priority 1, core 0) decoded frames back to back: after a Wi-Fi hiccup, queued frames arrive in a burst and each 1280x720 decode is long CPU work. Fix in `printer.cpp`: camera task at `tskIDLE_PRIORITY`, skip a frame when another is already waiting, 10 ms pause after each decode. To do: confirm with long printer-page sessions (log running on B).

## Open: RAM low of 27 KB (likely explained 2026-10-27, re-test)
Likely cause: TLS buffers in internal RAM plus big downloads (radar PNGs, camera frames) queuing in the 64 KB TCP window while an idle-priority task reads; see the Spotify notes. With TLS now in PSRAM, re-run the test below on the new build; if the floor holds near 100 KB, close this and consider relaxing the MQTT pause and the camera/radar turn-taking.
Seen once on panel B after ~3 min on the printer page (camera) then ~80 s on the radar incl. a 5-min refresh; a later short run only reached 66 KB. Not yet reproduced with the low-water log.
- **Test:** start a capture first (background, ~30 min), e.g.
  `"$USERPROFILE/.platformio/penv/Scripts/python.exe" tools/serial_log.py --seconds 1800 --no-touch > <scratchpad>/log.txt`
  then on panel B: ~6 min on Weather Radar (spans a refresh), ~5 min on the printer page (camera running), then radar again.
- **Read:** each `RAM: new low` line sits next to what happened (`printer:`, `radar:`, camera lines). Lows ~66-75 KB are normal (handshake peaks).
- **Suspects:** camera drop + reconnect handshake while MQTT and fetches run; leaving the radar for a page other than the printer keeps its TLS for the 30 s linger while MQTT reconnects; radar 5-min refresh hopping hosts (Esri/NOAA/NWS handshakes).
- **Fix options, cheapest first:** stop the radar at once whenever its app closes (not only for the camera); a global "one TLS handshake at a time" semaphore across tasks; mbedTLS dynamic buffers / PSRAM allocation (custom sdkconfig, ~8 min rebuilds, affects all TLS).
- Afterwards: drop or keep the low-water log in `loop()` (cheap), and flash panel A.

## New: SD card features (2026-12-11, uncommitted, on all panels)
What each does and where its files live: [SDCARD.md](SDCARD.md). Tested on B: graph history saved (452 KB) and restored after an OTA reboot; the log reaches `/logs/` with time stamps; fonts load after the first frame (2.3 s, no longer before it); the `/sd` GET downloads files; the timelapse panel is recognised by its chip MAC (the Wi-Fi MAC is the C6's and differs). Seen in the preview only: the 6 h / 24 h / 7 d windows, Docker and macro icons, the print history view, the photo frame. **Not yet tested on a panel:** the radar map and loop cache, the album art cache (open the radar and Spotify on B, then check `/radar` and `/spotify` with `GET /sd?path=`), a print's history line and timelapse (needs a print), the photo frame (needs `/photos`), Docker icons (needs `/icons/docker`). The first boot of the log build copied an old core dump off B: a task watchdog on IDLE0 inside the JPEG decoder (date unknown, the ELF no longer matches; the known decode-watchdog pattern). Weather backgrounds: done as the launcher skies below.

## New: UI refresh from the card (2026-12-11, uncommitted, on all panels)
Card files and names: [SDCARD.md](SDCARD.md). `backgrounds/<screen>.jpg` puts a picture behind a screen (dimmed by its own brightness, cards turn to frosted glass: `wall`/`glass` sprites, `backdrop()` in ui.cpp, `card()`/`cornersOver()` draw over them; chart fills and card icons blend instead of assuming C_CARD). The launcher shows `sky-<kind>[-night].jpg` for the radar's last weather (`wxKind`); `tools/skies.py` draws the set. Spotify fills the screen with its album art blurred (no card needed). `icons/logos/<title>.png` replaces a status bar or launcher symbol. Card icons are now true alpha (drawn on black and white to recover it; LovyanGFX's pushAlphaImage misplaced them on a 16-bit sprite, so `drawIcon` blends by hand). Big numbers (clocks, hero values, detail readings) are Barlow (`numbers:` roles in mkfonts.py, new `F_NUM`). Checked in the preview (glass over a sky on every screen, logos, Spotify blur); on B: flashed 18:24 with the 14 skies on its card, not yet looked at.

**Open: B crashed twice on the previous build** (17:08 and 17:38, cores in B's `/logs/`, no panic reason saved), each ~30 min after a boot with no touches, so likely as the screen went to sleep (sleep -> the new photo-frame path; the "screen: sleeping" line never reached the card, as lines after the last minute's flush are lost in a crash). That build's ELF is gone; the 18:24 build's is saved in the session scratchpad. Everything but ui.cpp was unchanged between the two builds, so their addresses match. Watching for a repeat to decode. B slept at 18:55 on the 18:24 build without crashing, so the sleep theory is unproven. Its timelapse recorded a real print (18:25 on). D's first boot of the log build copied an old IDLE0 watchdog core (from b081789, date unknown) to its `/logs/`.

## Security review (2026-12-11, fixes in b081789, on all panels)
Fixed: Spotify verifies certificates (built-in CA bundle; confirmed working on a panel), the SD upload server hangs up on unauthenticated uploads (a stranger's body held loop() and froze the screen), one `..` path check for listing/upload/delete. Glances moved to API 5 in the same commit. Left as accepted risks, LAN only: a sniffed SD upload request can be replayed with another body until the panel next sends a 401 (digest covers the URL, not the body; fix would be uploads only while enabled on the panel); the Unraid API key goes over plain HTTP; the printer's MQTT/camera TLS skips verification (self-signed); secrets are readable from flash with USB access (no flash encryption).

## Desk enclosure (cad/)
A Fusion script builds a five-module arc (screen, screen, centre, screen, screen) for the four panels, with print-ready STLs; see [cad/README.md](../cad/README.md). It's verified in Fusion (no overlaps, fits probed) but not printed yet.
Alternative first pass, `cad/CaseStand/CaseStand.py`: imports `p4_case.stl` (a known-good back shell) unchanged, tilts it to 65 degrees and slides it into a stand: a frame (20 mm USB bays each side, top and bottom caps, flush with the case face, 0.6 mm clearance per side for printing) on a shelled wedge, cables leaving the right bay through the wedge; five modules on the 800R arc, the centre one holding a blank plate shelled open at the back. A separate 3 mm bezel over the face holds the case in: four bosses with M3 heat-set inserts drop through the frame's face into the bays and are screwed from behind through tabs (M3 x 8). A removable L cover closes the stand's bottom and back (cable slot at its foot, vent slots high up), held by four M3 x 8 countersunk screws into inserts in blocks on the stand's side walls. Insert holes are 1 mm deeper than the insert with a tapered mouth; holes across the print direction are teardrops (stand and cover assumed printed desk side down). The pocket floor has 3.4 mm holes in line with the case's four back plate holes (the board's 156 x 89 pattern) to screw case and stand together. Neighbours bolt together through their side walls (two M3 x 10 and nuts per joint; the end modules show two unused holes on their outer sides). The bezel's outer front edges and the frame's top side edges have a 1 mm chamfer so neighbours meet in a V groove, and the opening has a 1.5 mm bevel toward the glass. The bezel opening is 155 x 85 mm, centred on the case and then moved 1 mm right, for an even reveal round the screen. STLs (as modelled, not turned for printing) are in `cad/CaseStand/stl/`. Builds cleanly in Fusion (no overlaps); not printed.
- **Next:** print the `coupon_*` set, check the fits, then tune the constants. Unconfirmed so far: that the board is centred on the glass (hole positions), the post depth (15 mm), the USB-C cable's hole pitch, and edge swipes with the glass recessed 0.5 mm.
- Fusion has a built-in MCP server on `127.0.0.1:27182/mcp` (not registered with Claude Code; reachable over HTTP with JSON-RPC). `claude mcp add --transport http fusion http://127.0.0.1:27182/mcp` would register it.

## Next / backlog
- Delete the unused `PIHOLE_*` / `ROUTER_*` lines from config.h (all panels are on the hub now).
- Panel IPs move with DHCP (D and B both moved on 2026-12-12; current IPs in ota.ini). Each panel now advertises `serverpanel-<last 4 hex of its Wi-Fi MAC>` over mDNS and shows that name and its MAC on Settings > About; `python tools/panels.py [flash A D | all]` finds and flashes them (letters in `ota.ini [panels]`). Reserving IPs in the router is still worth doing.
- **Paused 2026-10-28: making the UI cohesive with the Spotify screen.** Mockups and where the user landed: end of [UI_REFRESH.md](UI_REFRESH.md) (likes the Cohesive Docker and Settings; the Blend page for the rest awaits review). Resume there.
- Spotify library and devices (2026-10-28, branch `ui-refresh`, working on panel D with the new token: library loads, playing a playlist from it works): library sheet ("Jump back in" from recently played, "Your playlists") with covers, tap to play (falls back to the first device, a computer first, when none is active); devices sheet, tap to move playback. Token re-made with the new scopes. Spotify's own playlists (ids `37i9dQZ...`) answer 404 to apps, so they never appear in "Jump back in". An empty row shows Spotify's error in amber. Spotify's recommendations, featured playlists and Made for You mixes are closed to new apps (Nov 2024). The sheets follow the Car Thing clone's browse screens (tabs across the top, green underline, the green note back to the player). Full-screen gradients are dithered and cached per colour (`gradient()`), which fixed the banding on the player.
- UI refresh: built on branch `ui-refresh` and flashed to panel D 2026-10-28 (plan and mockups: [UI_REFRESH.md](UI_REFRESH.md)). To do: user review on the panel, commit, merge, flash A and B. The day palette is now drawn as designed (THEME_DAY no longer dims it; night = THEME_NIGHT / THEME_DAY).
- microSD card: works on panel D (2026-10-28; mount, read, write tested; `sdProbe` logs it at boot). It runs at 40 MHz: at 20 MHz writes timed out under Wi-Fi traffic (the two SD slots share a clock divider). Japanese fonts are on panel D's card (7 of 7 load at boot); Japanese on the real screen is still to be seen (play a Japanese track). Files go onto a card over Wi-Fi with `python tools/sd_upload.py <ip> [folder]` (37 MB in 30 s). All three panels have cards with the fonts (7 of 7 load). Panel B's card is slower (fonts load in 3 s at boot vs 0.7 s on D): writing to it while Wi-Fi traffic streamed in wedged the C6 link, so uploads now go in 1 MB pieces written between transfers. Internal RAM still dips to ~46 KB while a piece comes in (the wedge was ~35 KB): watch it. Plan in [SDCARD.md](SDCARD.md) (logs, Japanese fonts, history, printer timelapse, caches, recovery). Waiting for cards; Japanese text for Spotify waits on it (decided 2026-10-27: fonts on the card, not in flash).
- Git: remote `github.com/Sectr99/ServerPanel` (public); `ui-refresh` is pushed (2026-12-12). Secrets are git-ignored (`src/config.h`, `ota.ini`, `hub/hub.toml`); generated previews too.
- Ideas mentioned, not started: none pending from the user. Launcher is full again (a sixth app needs a new layout).
- Alert test ZIPs change daily: find current ones via `api.weather.gov/alerts/active` (an Alaska ZIP like 99772 shows several alerts but no radar: CONUS only).

## User decisions (don't re-ask)
- The hub: a Docker container on Unraid, image built by GitHub Actions and published to GHCR on `hub-v*` tags; Unraid's uptime is good enough (no direct fallback in the panels); it can move host later. All eight security fixes wanted.
- Speed chart: smoothing and a flowing curve over exact accounting; smooth scrolling.
- Printer page stays a page (an app wouldn't perform better). Camera is the priority on that page.
- Radar extras: weather on the radar screen only (no background alert polling, no global alert badge).
- Pause only the printer MQTT during the radar (stats keep polling; printer graph gaps are fine).
- Radar touch targets are fine as they are. Panels poll in step (same values side by side).
- Visual: dark slate theme, Inter font, separate graph lanes (no overlays), offline states explicit.
- Enclosure: 800R arc, faces at 65 degrees from the desk, panels mounted 180 degrees from Waveshare's drawing (like `p4_case.stl`, USB on the right), active area centred.
- Enclosure: modules are glued together (no joining hardware); the back panel and floor stay one L part; the screen modules stay linked copies of one component; bezels are separate parts printed face-up for ironing.
