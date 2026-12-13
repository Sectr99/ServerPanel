// Template for src/config.h (git-ignored): copy it to config.h and fill in the blank values.
#pragma once

// --- Wi-Fi (2.4 GHz only) ---
#define WIFI_SSID ""
#define WIFI_PASS ""
#define TZ_INFO   "CST6CDT,M3.2.0,M11.1.0"  // US Central, POSIX TZ string

// --- Server Stats: the hub (HUB_URL below) polls the PC (LibreHardwareMonitor) and the NAS (Glances, the Unraid
// API); their addresses, sensor IDs and the Unraid API key go in its hub.toml (docs/HUB.md). Names shown on the pages:
#define PC_NAME "WINTERMUTE"
#define PC_SUB  "i7-9700K / RTX 3090"
#define NAS_NAME "SAGA"
#define NAS_SUB  "Ryzen 5 5600X / RTX 3080"

// --- Display tuning ---
#define GRAPH_MINUTES 15  // default graph window: 15 / 30 / 60. Changeable in settings
#define START_PAGE 0      // default server stats page: 0 desktop, 1 NAS, 2 storage, 3 docker
#define PANEL_FUNCTION 0  // default Function (what the panel shows at start-up): 0 server stats, 1 Jellyfin, 2 Home, 3 network, 4 weather radar, 5 Spotify, 6 printer
#define PAGE_SECONDS 0     // default auto-rotate (s); 0 = off. Changeable in settings
#define TOUCH_FLIP_X 1     // this board's touch panel is mounted 180 degrees from the display
#define TOUCH_FLIP_Y 1
#define SLEEP_MINUTES 10   // default screen sleep (min); 0 = never. Changeable in settings

// --- Font: anti-aliased VLW family from tools/mkfonts.py (comment out for the built-in bitmap fonts) ---
#define FONT_HEADER "fonts/inter.h"

// --- Display defaults (first boot only; after that the panel's settings page and its saved values win) ---
#define CLOCK_24H   0
#define NIGHT_ON    0      // night mode: dimmer palette + backlight between NIGHT_FROM and NIGHT_TO
#define NIGHT_FROM  22
#define NIGHT_TO    7
#define THEME_DAY   0.75f  // day palette brightness: 0.75 = the palette as designed
#define THEME_NIGHT 0.5f   // night: the palette dimmed by THEME_NIGHT / THEME_DAY
#define BL_DAY      160    // backlight PWM, 0-255
#define BL_NIGHT    40     // backlight in night mode

// --- 3D printer: Bambu Lab P1S. Its status comes from the hub ([printer] in hub.toml); the panels connect to its
// camera themselves (printer.cpp). Leave PRINTER_IP empty to turn the printer off ---
// IP and LAN access code: the printer's Settings > WLAN/Network.
#define PRINTER_IP   "192.168.1.19"
#define PRINTER_CODE ""  // LAN access code
// The one panel that saves a timelapse frame per layer to its microSD card (its chip MAC, as in ota.ini and the boot
// log's "printer: panel" line); "" = none.
// One only: the printer's camera takes few connections.
#define TIMELAPSE_MAC ""
#define PRINTER_NAME "P1S"
#define PRINTER_SUB  "Bambu Lab 3D printer"

// --- Weather radar app: NOAA MRMS radar (US only) over an Esri dark gray map. These are first-boot defaults: the
// location can be changed on the panel (radar app > gear), which looks the ZIP up at api.zippopotam.us ---
#define RADAR_ZIP   "64105"
#define RADAR_PLACE "Kansas City, MO"
#define RADAR_LAT   39.0997f
#define RADAR_LON   -94.5786f

// --- Jellyfin app: the media server's API. Empty JELLYFIN_KEY = off ---
// An API key from Jellyfin's Dashboard > API Keys.
#define JELLYFIN_URL "http://192.168.1.99:8096"
#define JELLYFIN_KEY ""

// --- The hub (docs/HUB.md): a container that polls the PC, the NAS, the router and the Pi-holes for every panel ---
// Its address and the panel_token from its hub.toml (the sources' addresses and credentials live there, not here).
// Empty HUB_URL = Server Stats and the Network app off.
#define HUB_URL   "http://192.168.1.99:8787"
#define HUB_TOKEN ""

// --- Spotify app: now playing and controls over the Spotify Web API. Empty SPOTIFY_REFRESH = off ---
// Your own Spotify developer app (its owner needs Premium) and a refresh token from tools/spotify_auth.py: see the
// README's Spotify section.
#define SPOTIFY_CLIENT_ID     ""
#define SPOTIFY_CLIENT_SECRET ""
#define SPOTIFY_REFRESH       ""
