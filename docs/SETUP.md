# ServerPanel setup

Homelab dashboard for the Waveshare ESP32-P4-WIFI6-Touch-LCD-7B (7" 1024×600 touch). Five pages: desktop, NAS, storage, Docker containers and a Bambu Lab 3D printer, with 15/30/60-minute history graphs. Swipe left/right to change pages; tap a gauge, disk or container for a full-screen detail graph.

Besides the server stats, the panel can be a weather radar, a Spotify controller, a Jellyfin now-playing screen, a Pi-hole and router monitor, or a launcher that opens any of them. The **Function** setting picks what each panel shows at start-up and on waking.

## 1. Desktop (Windows): the PC agent
`tools/pc_agent.py` (standard library Python) sends the PC's CPU and GPU load and temperature and RAM use to the hub every 2 s. Nothing listens on the PC, and readings taken while the network is down are sent when it's back (up to an hour), so the graphs have no gap. When Windows sleeps or shuts down it tells the hub, and the panels show the PC as asleep or shut down instead of offline (a shutdown with Fast Startup shows as asleep). It logs to `tools/pc_agent.log`.
1. The CPU temperature needs the [PawnIO](https://pawnio.eu) driver (LibreHardwareMonitor installs it) and PawnIO's signed `IntelMSR.bin` module in `tools/` (git-ignored). Copy it out of LibreHardwareMonitor's library (PowerShell, adjust the path):
   ```powershell
   $a=[Reflection.Assembly]::Load([IO.File]::ReadAllBytes('C:\tools\LibreHardwareMonitor\LibreHardwareMonitorLib.dll')); $s=$a.GetManifestResourceStream('LibreHardwareMonitor.Resources.PawnIo.IntelMSR.bin'); $f=[IO.File]::Create('tools\IntelMSR.bin'); $s.CopyTo($f); $f.Close()
   ```
   or take it from a [PawnIO.Modules](https://github.com/namazso/PawnIO.Modules/releases) release (LGPL-2.1, Copyright (C) namazso; it's PawnIO's own signed build either way). Don't commit or redistribute it with this repo: get it from those sources. AMD CPUs aren't supported yet (`cpu_t` stays empty).
2. Copy `tools/pc_agent.example.toml` to `tools/pc_agent.toml` (git-ignored) and fill in the hub's address and a token. Give the agent its own: put a new one (`python -c "import secrets; print(secrets.token_urlsafe(24))"`) in both `pc_agent.toml` and `agent_token` in the hub's `hub.toml` (hub 0.10.0 or later). Then it can only post the PC's readings, and the panels' token isn't on the PC's agent. Without `agent_token`, use the `panel_token`.
3. Check it in an admin PowerShell: `python tools/pc_agent.py --once` prints the five readings.
4. Start it at boot as SYSTEM (admin PowerShell, from the repo folder):
   ```powershell
   $py = python -c "import sys; print(sys.executable)"   # the real python.exe: SYSTEM can't run the WindowsApps alias
   $a = New-ScheduledTaskAction -Execute $py -Argument "-I `"$PWD\tools\pc_agent.py`""
   $s = New-ScheduledTaskSettingsSet -ExecutionTimeLimit 0 -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1) -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries
   Register-ScheduledTask ServerPanelAgent -Action $a -Trigger (New-ScheduledTaskTrigger -AtStartup) -Settings $s -User SYSTEM -RunLevel Highest -Force
   Start-ScheduledTask ServerPanelAgent
   ```
5. Set `push = true` under `[pc]` in the hub's `hub.toml` (hub 0.9.0 or later) and restart the hub. The sensor IDs aren't used then.

### On Linux instead
`tools/pc_agent_linux.py` sends the same readings from an Ubuntu desktop (Intel CPU, NVIDIA GPU with its driver; standard library Python 3.11+, no root). It logs to the journal.
1. Check the readings: `python3 tools/pc_agent_linux.py --once`.
2. Copy `tools/pc_agent.example.toml` to `tools/pc_agent.toml`, `chmod 600` it, and fill in the hub's address and token (as in step 2 above; a PC that ran the Windows agent can keep using the same token). The hub needs `push = true` as in step 5. Run only one agent at a time: the hub has one PC.
3. From the repo folder, install it as a user service (change the path in the unit if the repo isn't in `~/Development/ServerPanel`):
   ```bash
   mkdir -p ~/.config/systemd/user && cp tools/serverpanel-agent.service ~/.config/systemd/user/
   systemctl --user daemon-reload && systemctl --user enable --now serverpanel-agent
   journalctl --user -u serverpanel-agent -f
   ```
   It starts when you log in. To start it at boot and keep it running after you log out: `loginctl enable-linger`.

### Or: LibreHardwareMonitor's web server (the hub polls the PC)
1. Install LibreHardwareMonitor and run it as admin.
2. Options → **Run on Windows startup**, **Start minimized**, **Minimize to tray**.
3. Options → **Remote Web Server** → **Run** (port 8085). Check it's still ticked after a reboot.
4. Allow the port through the firewall (admin PowerShell):
   ```powershell
   New-NetFirewallRule -DisplayName "LibreHardwareMonitor" -Direction Inbound -Protocol TCP -LocalPort 8085 -Profile Private -Action Allow
   ```
5. List your sensor IDs, then put the right ones under `[pc]` in the hub's `hub.toml` (the hub polls the PC for every panel; see the Network section below for installing it):
   ```powershell
   function walk($n){ if($n.SensorId){ "{0,-38} {1,-26} {2}" -f $n.SensorId,$n.Text,$n.Value }; $n.Children | % { walk $_ } }; walk (irm http://localhost:8085/data.json)
   ```

## 2. NAS (Unraid)
- **Glances**: Apps → search "Glances" → install with **Network Type: Host**. Check `http://NAS_IP:61208/api/5/quicklook` returns JSON.
  - Find your CPU temp label with `http://NAS_IP:61208/api/5/sensors` and set `cpu_temp_label` under `[nas]` in `hub.toml` to it, with the Glances address and `iface`.
  - The Docker page needs `/var/run/docker.sock` mounted in the Glances container (the Unraid template does this).
  - GPU stats (NVIDIA): run Glances from `nicolargo/glances:ubuntu-latest-full` (the Alpine image can't load NVIDIA's glibc libraries) with `--runtime=nvidia`, `NVIDIA_VISIBLE_DEVICES=all` and `NVIDIA_DRIVER_CAPABILITIES=all`, plus the Nvidia Driver plugin on Unraid. Check `http://NAS_IP:61208/api/5/gpu` isn't `[]`.
- **Storage page (Unraid API, built into 7.2+, otherwise install the Unraid Connect plugin)**: Settings → Management Access → API Keys → create a key with read access to the array, then put it in `unraid_key` under `[nas]` in `hub.toml`. Disk temps come from Unraid's cache, so spun-down disks stay asleep.

## 3D printer (optional): Bambu Lab P1 series
The printer page is built around the printer's camera (tap it for full screen), with progress, layers, time left and finish time underneath and nozzle/bed temperatures, fans, speed, filament and errors beside it. The hub reads the printer's local MQTT broker (TLS, port 8883; `[printer]` in `hub.toml`) and its camera stream (TLS, port 6000), and passes the frames on to every panel: the printer serves only two camera streams at once. No cloud account or extra software is needed. The camera only streams while the page is on screen.
1. On the printer: Settings → WLAN/Network shows its IP and **Access Code**; Settings → Device shows its serial number.
2. For the camera, turn on **LAN Only Liveview** in the printer's network settings.
3. Put them in `PRINTER_IP`, `PRINTER_CODE` and `PRINTER_SN` in `src/config.h`, and give the printer a DHCP reservation. Leave `PRINTER_IP` empty to turn the page's connection off.

The hub keeps one MQTT connection for every panel. If it keeps dropping, the printer may be limiting how many local MQTT clients it accepts at once; try closing other local connections (the Elecrow screen, a Home Assistant integration).

## Weather radar
A launcher app (also available as a panel Function) that loops the past hour of NOAA radar over a dark map, with Local / Regional / Wide zoom. It needs no accounts or keys:
- Radar: NOAA's MRMS base reflectivity mosaic ([NCEP OpenGeo](https://opengeo.ncep.noaa.gov/)), US only.
- Map: Esri's World Dark Gray canvas (Esri, HERE, Garmin, © OpenStreetMap contributors).
- Location: tap the place name on the map to type a US ZIP code; it's looked up at [Zippopotam.us](https://api.zippopotam.us) and saved on the panel. `RADAR_ZIP` and friends in `src/config.h` are the first-boot default.

It only downloads while it's on screen.

## Spotify (optional)
A launcher app (also available as a panel Function) that shows what's playing on your Spotify account, on any device, with album art. Its controls are play/pause, previous/next, shuffle, repeat, Liked Songs, tap-to-seek and volume. It uses the Spotify Web API, which needs your own (free) developer app, and that app's owner needs **Spotify Premium**.
1. At [developer.spotify.com/dashboard](https://developer.spotify.com/dashboard), create an app. Give it any name and description, set the Redirect URI to `http://127.0.0.1:8888/callback`, and tick **Web API**.
2. Run `python tools/spotify_auth.py` and paste the app's Client ID and Client secret when it asks. Log in in the browser tab it opens. The script prints a `[spotify]` block: put it in the hub's `hub.toml` and restart the hub, which makes the Spotify calls for every panel.
3. Nothing to set on the panels beyond `HUB_URL` and `HUB_TOKEN`.

It only polls Spotify while it's on screen. Some devices, most phones among them, don't let the Web API set their volume; the volume bar then shows "fixed". Track names use the panel's font, which only has plain ASCII characters, so accents and other scripts don't show.

## Claude usage (optional)
Home's Systems list has a Claude row: a light for status.claude.com (green, amber, red) and your plan's 5-hour and weekly usage. The status needs nothing. The usage comes from Claude Code (Pro or Max plan) on the PC, which hands it to its status line: add this to `~/.claude/settings.json` (your path to the repo; the script reads `HUB_URL` and `HUB_TOKEN` from `src/config.h`):
```json
"statusLine": {"type": "command", "command": "python D:/path/to/ServerPanel/tools/claude_statusline.py"}
```
Claude Code then shows the usage at the bottom and posts it to the hub as it changes. It only updates while Claude Code runs.

## Jellyfin (optional)
The Jellyfin app shows who's watching what (direct play or transcoding, with progress), the newest additions as posters, and the library's size.
1. In Jellyfin's **Dashboard > API Keys**, add a key named "ServerPanel".
2. Set `JELLYFIN_URL` (e.g. `http://<nas>:8096`) and `JELLYFIN_KEY` in `src/config.h`.

## Network (optional): the hub, for Pi-hole and a Netgear router
The Network app (Pi-hole on **Overview**, the router on **Devices** and **Speed**) reads the **hub**: a small Docker container that polls Pi-hole 6 and a Netgear router once for every panel, keeps their history, and holds their credentials, so the panels need only its address and one token. Details: [HUB.md](HUB.md).
1. Pi-hole: in **Settings > Web interface / API**, configure an app password. Router: the admin password; it uses the router's local SOAP interface over HTTPS (the one Home Assistant's Netgear integration uses; tested on an MR80), and the speed comes from its traffic meter, which must be on (**Advanced > Advanced Setup > Traffic Meter**). Per-device traffic would need Dynamic QoS, which slows many Netgear routers, so it isn't used.
2. On Unraid, **Docker > Add Container**, Advanced View: Name `serverpanel-hub`, Repository `ghcr.io/sectr99/serverpanel-hub:latest`, Network Type Bridge, Extra Parameters `--read-only --tmpfs /tmp:size=16m --cap-drop=ALL --security-opt=no-new-privileges`; add a Port (8787 to 8787, TCP) and a Path (`/config` to `/mnt/user/appdata/serverpanel-hub`, read/write). Before applying, create the folder for the container's user in the Unraid terminal: `mkdir -p /mnt/user/appdata/serverpanel-hub && chown 99:100 /mnt/user/appdata/serverpanel-hub`. (Or copy `hub/serverpanel-hub.xml` to `/boot/config/plugins/dockerMan/templates-user/` and pick it as the template.)
3. Apply. The first start writes `hub.toml` there and stops. Fill it in: `panel_token` (`openssl rand -base64 24`), the router's address and password, and one `[[pihole]]` block per Pi-hole (their numbers are added together and the pause button pauses all). Start the container again; `http://NAS_IP:8787/api/v1/health` lists each source as up.
4. In `config.h` set `HUB_URL` (`http://NAS_IP:8787`) and `HUB_TOKEN` (the `panel_token`).

## 3. Flash the panel
1. Copy `src/config.example.h` to `src/config.h` and fill it in: Wi-Fi (2.4 GHz), IPs, sensor IDs, API key, printer. Copy `ota.example.ini` to `ota.ini` and set an OTA password. Both copies are git-ignored, so your secrets stay out of the repository. Give the PC and NAS DHCP reservations.
2. Plug into the board's **UART** USB-C port (CH343 serial adapter; the log goes there), then build and flash:
   ```
   pio run -e p4 -t upload --upload-port COMx
   pio device monitor -p COMx
   ```
   The first build takes a few minutes; later ones about a minute. Keep the project in a path without spaces.
3. After that, flash over Wi-Fi. Each panel advertises itself over mDNS as `serverpanel-<last 4 hex digits of its Wi-Fi MAC>` (shown on Settings > About, with the MAC). `python tools/panels.py` lists the panels it finds, with their IPs and builds; `python tools/panels.py flash all` (or `flash A B`, with letters from `[panels]` in `ota.ini`) builds once and flashes each one. To flash one IP directly: `pio run -e p4-ota -t upload --upload-port <ip>` (the OTA password is in `ota.ini`). Changes to `partitions.csv` still need USB.

## Settings
Tap the gear in the header. The menu on the left has **Display** (what the panel opens to, brightness, screen sleep, photos while asleep, 12/24 h clock), **Night** (hours and brightness), a page for each app (the tab it opens on, plus the Server Stats graph window and tab rotation, waking when a print ends, the radar's location, zoom and loop speed, the Pi-hole pause length) and **About** (Wi-Fi, IP, network name, Wi-Fi MAC, uptime, memory, firmware build, restart). Changes are saved on the board. The matching values in `src/config.h` are only first-boot defaults.

Only in `src/config.h`:
- `TOUCH_FLIP_X` / `TOUCH_FLIP_Y`: this board's touch panel is mounted 180° from the display, so both are `1`.
- `THEME_DAY` / `THEME_NIGHT`: palette brightness for day and night mode.
- Wi-Fi, IP addresses, sensor IDs and the Unraid API key (deliberately not editable on the panel).
- Color thresholds: the `sev(value, warn, crit, color)` calls in `src/ui.cpp`.

## Preview on the PC
`tools/preview.cpp` renders every page, the detail views, settings, launcher and apps with sample data to `preview*.png`, using the same `src/ui.cpp` as the firmware. Build it with zig and the SDL2 MinGW dev zip (LovyanGFX's desktop backend needs the SDL headers); it uses the LovyanGFX copy from `.pio/libdeps/p4`, so build the firmware once first:
```
ZIG=path/to/zig.exe sh tools/build-preview.sh path/to/SDL2-2.32.10/x86_64-w64-mingw32
```
Add `samples` as a second argument to render every screen in five data scenarios (normal, hot, idle, offline, night) to `samples/<scenario>/`.
