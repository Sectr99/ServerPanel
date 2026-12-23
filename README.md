# ServerPanel

A 7" touchscreen for my desk that shows what my homelab is doing: my PC, my Unraid NAS, its Docker containers, and my Bambu 3D printer with its live camera. It also works as a weather radar, a Spotify remote, a Jellyfin now-playing screen and a network monitor for Pi-hole and the router, fed by a small companion server (the hub) that runs in Docker. The firmware is C++ and runs on a Waveshare ESP32-P4 board. The case is designed in Fusion and 3D printed.

![The panel on its stand](docs/images/hero.jpg)

## What it does

![Every screen](docs/images/screens.jpg)

*Some of the screens, rendered on a PC from the same UI code the panel runs (sample data).*

- **Server stats:** CPU and GPU load and temperatures for the PC, plus the NAS's CPU, GPU, network, array, each disk (spun-down disks stay asleep) and every Docker container. The graphs cover 15, 30 or 60 minutes, or 6 hours, 24 hours or 7 days (the long history is kept on the microSD card). Tap any gauge, disk or container for a full-screen graph.
- **3D printer:** a Bambu P1S's progress, temperatures and fans over its local MQTT, with the chamber camera streaming (both through the hub) at about 1 frame a second, temperature graphs, a print history and timelapses. It needs no cloud account, and can wake the panel when a print finishes.
- **Weather radar:** the past hour of NOAA radar looped over a dark map, with current conditions, the forecast and NWS alerts. Pick the place by typing a US ZIP code on the panel.
- **Spotify:** what's playing on any of your devices, with album art, playback controls, seeking, volume, your library, and switching between devices.
- **Jellyfin:** who's watching what, on which device, direct play or transcoding, with progress; the newest additions as posters; the library's size.
- **Network:** Pi-hole's queries and block rate (one or more Pi-holes, summed), a queries graph over 1, 12 or 24 hours, top blocked domains and clients, and a pause button; plus a Netgear router's connected devices, today's traffic and a speed chart that slides along live (5 minutes, 1 hour, 24 hours or 7 days). All of it comes through the hub.
- **Home:** a big clock, the weather, a list of systems and a live module for each app. Swipe up from any screen to get back to it.
- **Photo frame:** while the screen sleeps it can show photos from the microSD card with the time.
- **Settings on the panel:** a page for the display, night mode on a schedule and each app (what it opens on, the radar's speed and zoom, the Pi-hole pause length...), plus the status of every data source. About shows the panel's network name and Wi-Fi MAC, to tell several panels apart.
- **Updates over Wi-Fi:** each panel advertises itself over mDNS, and `tools/panels.py` finds them all and flashes them by name.

![On the desk](docs/images/desk.jpg)

## Hardware

- Waveshare ESP32-P4-WIFI6-Touch-LCD-7B: ESP32-P4 (dual-core RISC-V, 400 MHz), 32 MB PSRAM, 32 MB flash, 7" 1024x600 MIPI-DSI display, GT911 capacitive touch, and an ESP32-C6 for Wi-Fi 6.
- A 3D printed case and stand (PLA), M3 heat-set inserts and screws.
- A USB-C cable for power.

## The hub

The router and the Pi-holes are polled by the hub ([docs/HUB.md](docs/HUB.md)), a small Python server (standard library only) in a Docker container, here on the Unraid NAS. It asks each source once for every panel, keeps the speed and query history in SQLite, and serves the panels JSON with a single token, so the router and Pi-hole passwords live on the server instead of in each panel. It runs as an unprivileged user on a read-only filesystem, pins the router's certificate on first use, and is published to the GitHub Container Registry by a GitHub Actions workflow when a `hub-v*` tag is pushed. More sources (PC and NAS stats, radar, Spotify, Jellyfin, the printer) may move there later.

## The build

![Build](docs/images/build.jpg)

The board sits in a printed case with vent grids: [Waveshare ESP32-P4-WIFI6-Touch-LCD-7B case](https://www.printables.com/model/1796723-waveshare-esp32-p4-wifi6-touch-lcd-7b) from Printables (CC BY-NC-ND 4.0, so it isn't included here). The case slides into a wedge stand from the front, a bezel screws on over it, and an L-shaped cover closes the bottom and back. The stand leans the screen back to 65 degrees and covers the USB plugs and cables, which leave through a slot at the back.

Each enclosure is made by a Fusion Python script that builds the model from constants at the top of the file and writes the STLs, so changing a size means editing a number and running it again. Its asserts catch fits that break, such as blocked USB ports or vents hitting bosses.

- [cad/CaseStand](cad/CaseStand): the stand, bezel and cover in the photos. The script needs the case model above: download its STL into that folder as `p4_case.stl`.
- [cad/PanelEnclosure](cad/PanelEnclosure): a larger design for four panels on a curved arc under an 800R ultrawide monitor. See [cad/README.md](cad/README.md).

## The software

C++ on the Arduino framework (on ESP-IDF), built with PlatformIO. Drawing uses [LovyanGFX](https://github.com/lovyan03/LovyanGFX), with JetBrains Mono, Inter and Barlow fonts and Material Symbols icons turned into anti-aliased bitmap fonts by a Python script.

| File | Job |
|---|---|
| `src/main.cpp` | Hardware and network: display and touch drivers, a background task that polls the PC and NAS, settings saved in flash, night mode, Wi-Fi updates |
| `src/ui.cpp` | Every screen and all navigation. It has no hardware code, so it also builds on a PC |
| `src/printer.cpp` | The printer's camera (from the hub) and timelapse |
| `src/radar.cpp` | Map tiles, radar frames and weather downloads |
| `src/spotify.cpp` | The Spotify Web API client |
| `src/services.cpp` | Jellyfin and hub clients for the Jellyfin and Network apps |
| `src/sdcard.cpp` | The microSD card: caches (map, album art, posters, graph history), the log and crash dumps |
| `hub/` | The hub: a Docker container (Python, standard library) for the router and Pi-holes; see `docs/HUB.md` |
| `tools/preview.cpp` | Renders every screen to PNG on a PC with SDL2, the quick way to check a UI change without flashing |
| `tools/panels.py` | Finds the panels over mDNS and flashes them over Wi-Fi |
| `tools/pc_agent.py` | Pushes the PC's CPU/GPU load and temperatures and RAM use to the hub (Windows, standard library) |
| `tools/pc_agent_linux.py` | The same for a Linux PC, run by `tools/serverpanel-agent.service` |

Each network client runs in its own FreeRTOS task, and the display redraws once a second from a copy of the shared data. The screen is double-buffered, so frames swap without tearing.

Data sources:
- PC: `tools/pc_agent.py` (Windows) or `tools/pc_agent_linux.py`, which pushes to the hub (or [LibreHardwareMonitor](https://github.com/LibreHardwareMonitor/LibreHardwareMonitor)'s web server)
- NAS: [Glances](https://github.com/nicolargo/glances) for CPU, GPU, network and containers; the Unraid API for the array and disks
- Printer: Bambu's LAN MQTT (TLS) and camera stream, through the hub
- Weather: NOAA MRMS radar, api.weather.gov, Esri map tiles
- Spotify Web API
- Jellyfin's API
- Through the hub: Pi-hole 6's API and a Netgear router's SOAP interface (HTTPS)

Third-party software: the PC agent reads the CPU temperature through [PawnIO](https://github.com/namazso/PawnIO) (Copyright (C) namazso; driver GPL-2.0 with a special exception, user-mode library PawnIOLib LGPL-2.1) and its IntelMSR module from [PawnIO.Modules](https://github.com/namazso/PawnIO.Modules) (LGPL-2.1). Neither is included in this repository: install PawnIO from [pawnio.eu](https://pawnio.eu), and get the module as described in [docs/SETUP.md](docs/SETUP.md).

## Problems solved along the way

- **Internal RAM.** The chip has 32 MB of PSRAM but only about 768 KB of fast internal RAM. Each TLS connection (printer, camera, radar, Spotify) used about 35 KB of it, and with three open at once the link to the Wi-Fi chip locked up until a reboot. TLS memory now lives in PSRAM, so do the JSON parsers, and the camera, radar and Spotify take turns connecting.
- **The watchdog.** The chip reboots if a task blocks the processor for 5 seconds. Slow network reads and image decoding tripped it, the radar's map labels worst of all. The fixes were short timeouts, idle priority for the image tasks, building the map layers once instead of every frame, and a camera that only ever gets the newest frame. Crashes save a core dump to flash, so they can be traced afterward.
- **Flash writes glitch the display.** Writing flash stalls the PSRAM the screen draws from, so Wi-Fi doesn't save to flash and settings save 3 seconds after the last change.
- **Touch.** The touch panel is mounted upside down relative to the display, and the touch chip drops out mid-press, so a gesture only ends after 80 ms without touch.
- **The SD card shares a bus with Wi-Fi.** Writing to the card during big downloads locked up the Wi-Fi link, so uploads arrive in 1 MB pieces that get written between transfers.
- **Spotify's 2026 API changes**: Liked Songs moved to new endpoints, and a developer app now needs Premium.
- **Clocks that disagree.** The NAS's clock ran almost 5 minutes slow, which made the live speed chart jump and undercounted one Pi-hole's per-minute queries. The panels now time the chart by the hub's clock, and the hub reads each Pi-hole's clock from its HTTP `Date` header.

## Set it up yourself

[docs/SETUP.md](docs/SETUP.md) covers the PC and NAS software, each optional app, and flashing; [docs/HUB.md](docs/HUB.md) covers the hub. Copy `src/config.example.h` to `src/config.h` and `ota.example.ini` to `ota.ini` and fill them in. Both copies are git-ignored, so your passwords and keys stay out of the repository.

More detail: [docs/DESIGN.md](docs/DESIGN.md) (screens, look, data sources, architecture) and [docs/STATUS.md](docs/STATUS.md) (current state).
