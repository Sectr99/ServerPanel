// Dashboard drawing. No Arduino/ESP dependencies, so the preview tool can build it on a PC too.
#pragma once
#include <LovyanGFX.hpp>
#include <time.h>
#include <math.h>
#include <stdint.h>

constexpr int W = 1024, H = 600, HIST_N = 360, MAX_DISKS = 16, MAX_CTR = 16;
// Settings.graphMin: minutes for the short windows, these codes for the long ones (it's a byte).
constexpr uint8_t GRAPH_6H = 200, GRAPH_24H = 201, GRAPH_7D = 202;
inline int graphMinutes(uint8_t g) { return g == GRAPH_6H ? 360 : g == GRAPH_24H ? 1440 : g == GRAPH_7D ? 10080 : g; }

struct Disk { char name[10]; float pct; float temp; float sizeTB; };
struct Container { char name[28]; char status[12]; char uptime[14]; float cpu; float memMB; };
// Bambu printer over its LAN MQTT broker (printer.cpp). state is gcode_state: IDLE, PREPARE, RUNNING, PAUSE, FINISH,
// FAILED. stage is stg_cur (a sub-stage such as "Heating bed"); fan[] = part, aux, chamber in %; -1 = not reported yet.
struct Printer {
  float noz = NAN, nozT = NAN, bed = NAN, bedT = NAN;
  int pct = -1, mins = -1, layer = 0, layers = 0, stage = -1, speed = 0, fan[3] = {-1, -1, -1};
  uint32_t err = 0;
  char state[12] = "", name[48] = "", fil[12] = "";  // fil: external spool type, e.g. "PLA"
};
// The printer's History tab, from the hub's print log: totals, hours printed per day over two weeks ([13] = the last
// 24 h), and the latest prints, newest first. total < 0: not fetched yet.
constexpr int PRINT_ROWS = 8, PRINT_DAYS = 14;
struct PrintJob { uint32_t end, secs; bool ok; char name[48]; };
struct PrintLog { int total = -1, failed = 0; uint32_t secs = 0; float dayH[PRINT_DAYS] = {}; int n = 0; PrintJob rows[PRINT_ROWS]; };
// Jellyfin app: what's playing on the media server, what was added, the library's size (services.cpp polls the API).
// Posters: JF_STREAMS slots of JF_BIG_W x JF_BIG_H for the streams, then JF_LATEST of JF_POSTER_W x JF_POSTER_H for the
// newest items; the task decodes one at a time (uiPosterDecode) and hands it over with the item id it shows.
constexpr int JF_STREAMS = 4, JF_LATEST = 14, JF_BIG_W = 200, JF_BIG_H = 300, JF_POSTER_W = 128, JF_POSTER_H = 180;
struct JfStream {
  char title[64], sub[64];     // "The Expanse" + "S3 / E5 / Triple Point", or a movie and its year
  char user[24], device[40];
  char method[16];             // "Direct play", "Direct stream" or "Transcode"
  char video[24];              // "1080p HEVC", or what a transcode makes: "4K -> 1080p"
  bool paused;
  uint32_t posMs, durMs;
  char poster[36];             // the item whose poster shows (a series for an episode)
};
struct JfItem { char title[56], sub[32], poster[36]; };
struct Jellyfin {
  bool known = false;          // the sessions call has answered
  int nStreams = 0, nTranscode = 0;
  JfStream s[JF_STREAMS];
  int movies = -1, shows = -1, episodes = -1;
  int nLatest = 0;
  JfItem latest[JF_LATEST];
  char error[64] = "";
};
bool uiPosterDecode(LGFX_Sprite& dst, const uint8_t* jpg, size_t len, int w, int h);  // the services task's
void uiPoster(int slot, const char* id, const LGFX_Sprite& pic);  // from loop()
bool uiJellyfinWanted();       // the Jellyfin app is showing (the task fetches the newest items' posters then)

// Network app: Pi-hole 6 (queries, blocking, its 24 h history, top lists) and the router's SOAP interface (devices,
// the traffic meter), both polled by services.cpp.
constexpr int NET_LIVE = 168;  // the Speed chart's points, the longest window: 7 d of 1 h (5 min: 61 x 5 s)
constexpr uint16_t NET_NONE = 0xFFFF;  // a chart slot with no reading (the hub wasn't running)
constexpr int NET_HIST = 144, NET_TOP = 5, NET_DEVS = 40;  // 144 x 10 min = 24 h
struct NetDev { char name[32], ip[16], link[8]; int8_t signal; int queries; };  // link: "5GHz", "2.4GHz", "wired"
struct NetTop { char name[40]; int count; };
struct NetStats {
  bool piKnown = false;        // at least one Pi-hole answers
  uint8_t piN = 0, piUp = 0;   // Pi-holes set up, and answering (their numbers are added together)
  int queries = -1, blocked = -1, clients = -1;
  float pctBlocked = NAN;
  bool blocking = true;
  int pausedS = 0;             // seconds left of a pause; 0 = blocking or off without a timer
  int nHist = 0, histSlotMin = 10, histWin = -1;  // the queries graph: slots, their length, its window (0 1 h, 1 12 h, 2 24 h)
  uint16_t histTotal[NET_HIST], histBlocked[NET_HIST];  // oldest first
  int nTopBlocked = 0, nTopClients = 0;
  NetTop topBlocked[NET_TOP], topClients[NET_TOP];
  bool routerKnown = false;
  float todayDownMB = NAN, todayUpMB = NAN, downBps = NAN, upBps = NAN;  // rates: from the traffic meter's change
  int nLive = 0;               // the Speed tab's chart from the hub, oldest first, in 100 kb/s
  uint16_t liveDown[NET_LIVE], liveUp[NET_LIVE];  // (0.1 Mb/s: the readings move in 0.8 Mb/s steps anyway)
  int routerCpu = -1, routerMem = -1;  // %, from GetSystemInfo while the Speed tab shows
  int liveStep = 5, liveWin = 0;  // seconds between its points; the window it is (0 5 min, 1 1 h, 2 24 h, 3 7 d)
  uint32_t liveEnd = 0;  // unix time of its newest point, by the hub's clock
  float liveSkew = 0;    // the hub's clock minus the panel's, seconds (measured at each chart fetch)
  float livePeak = NAN;  // the window's peak download, bit/s
  float livePhase = 0;   // set by loop() before drawing: how far (0..1) the chart has slid toward the next reading
  int nDevs = 0, nWifi = 0, nWired = 0;
  NetDev dev[NET_DEVS];        // most DNS queries first
  char piError[48] = "", routerError[48] = "";
};
bool uiNetworkWanted();        // the Network app is showing (Pi-hole is polled faster then)
bool uiNetSpeedWanted();       // the Network app's Speed tab is showing
int uiNetSpeedWin();          // its chart window (0 5 min, 1 1 h, 2 24 h, 3 7 d) while it shows, else -1
int uiNetQueryWin();          // the Overview's queries graph window (0 1 h, 1 12 h, 2 24 h) while it shows, else -1
bool uiNetDevicesWanted();     // the Network app's Devices tab is showing (the task polls the device list then)
int uiTakeNetPause();          // once after the pause button: seconds to pause blocking for, 0 = resume; else -1

// The Claude row on Home, from the hub: status.claude.com's indicator and the plan's usage that Claude Code's status line
// posts (tools/claude_statusline.py). level: 0 operational, 1 minor/maintenance, 2 major, 3 critical, -1 unknown.
// h5In/wkIn: seconds until that window resets; ageS: how old the usage is (-1 = unknown, for all three).
struct ClaudeUse { int8_t level = -1; float h5 = NAN, wk = NAN; int32_t h5In = -1, wkIn = -1, ageS = -1; char desc[48] = ""; };

struct Data {
  float pcCpu = NAN, pcCpuT = NAN, pcGpu = NAN, pcGpuT = NAN, pcRam = NAN, pcRx = NAN, pcTx = NAN;  // rx/tx in bit/s
  char pcAway[8] = "";  // the hub's pc.away: "asleep" / "off" when the PC's agent said so on its way out, else ""
  float nasCpu = NAN, nasCpuT = NAN, nasGpu = NAN, nasGpuT = NAN, nasRam = NAN, nasRx = NAN, nasTx = NAN;  // rx/tx in bit/s
  Disk disks[MAX_DISKS]; int nDisks = 0;
  double arraySizeKB = 0, arrayFreeKB = 0;
  Container ctr[MAX_CTR]; int nCtr = 0;  // sorted by name
  uint32_t pcOk = 0, nasOk = 0, unraidOk = 0, dockerOk = 0, printerOk = 0;  // millis() of last success
  Printer pr;
  PrintLog prints;
  Jellyfin jf;  // these two come from their own tasks: loop() copies them in after taking shared
  NetStats net;
  ClaudeUse claude;
};

// Saved in settings by number (startPage): only append.
enum Page { PAGE_PC, PAGE_NAS, PAGE_STORAGE, PAGE_DOCKER, PAGE_PRINTER, PAGE_CLAUDE, PAGE_COUNT };
// Server Stats' tabs. PAGE_PRINTER stays only so saved numbers keep their meaning: the printer is its own app now.
// STATS_PAGES: the tabs a panel can start on; the Claude tab comes after them (it isn't a start page).
constexpr int STATS_PAGES = PAGE_PRINTER;

// jellyfin, pihole, router: that source's last answer (services.cpp) was a good one.
// printer: the hub has the printer's MQTT connection up. cam: a camera frame arrived in the last 5 s.
// radar: the radar loop was fetched from NOAA in the last 15 min. spotify: Spotify's last answer was a good one.
struct Status { bool pc, nas, unraid, docker, wifi, jellyfin, pihole, router, printer, cam, radar, spotify; };

extern LGFX_Sprite spr;  // the frame being drawn

// Graph history from the hub (main.cpp fetches it with the stats): the group the screen draws (0 PC, 1 NAS,
// 2 disks, 3 Docker, 4 printer; -1 none) and the graph window as the hub names it ("15m" ... "7d").
int uiStatsGroup();
const char* uiStatsWindow();
// One series' new points, oldest first, each with its slot's peak (NaN = none); full = the whole window (replaces what
// the series had). key: "cpu", "rx_bps", "disk1/temp", "jellyfin/mem_mb", "noz"...
void uiHistFeed(int group, const char* key, const float* avg, const float* peak, int n, bool full);
bool uiPrintsWanted();  // the printer's History tab shows: main.cpp asks the hub for the print log with the stats
// Settings adjustable on the panel (gear icon), saved to flash by main.cpp. First-boot defaults: config.h.
struct Settings {
  uint8_t version;                // bump if this layout changes, so an old saved copy is ignored
  uint8_t brightness;             // backlight 0-255
  uint8_t sleepMin;               // screen sleep after this many idle minutes; 0 = never
  uint8_t nightOn;                // night mode: dimmer palette + backlight between the hours below
  uint8_t nightFrom, nightTo;     // local hours
  uint8_t nightBright;            // backlight at night
  uint8_t rotateSec;              // auto-rotate pages; 0 = off
  uint8_t clock24;
  // Appended later. Only ever add fields at the end: an older saved copy loads its prefix and keeps
  // these at their defaults.
  uint8_t graphMin;               // graph window: 15 / 30 / 60 minutes, or GRAPH_6H/24H/7D (360 points either way)
  uint8_t startPage;              // server stats page shown when that app opens at start-up or on waking
  uint8_t function;               // Function: what this panel shows at start-up and on waking (see below)
  char radarZip[6];               // weather radar location: the ZIP the user entered, and what it looked up to
  char radarPlace[28];
  float radarLat, radarLon;
  uint8_t radarZoom;              // index into RADAR_ZOOMS
  uint8_t appTab[8];              // the dock tab each app opens on, by Function (Jellyfin: 2 = Auto, see JF_TAB_AUTO)
  uint8_t netPauseMin;            // the Network app's pause button, minutes
  uint8_t radarSpeed;             // radar loop: 0 slow, 1 normal, 2 fast
  uint8_t photoFrame;             // asleep: show the card's photos (1) or go dark (0)
  uint8_t printWake;              // wake onto the Printer app when a print finishes or fails (not at night)
};
constexpr uint8_t JF_TAB_AUTO = 2;  // Jellyfin opens on Now playing while something plays, else Recently added
// Saved in settings by number: only append. All but FN_LAUNCHER double as app ids. Jellyfin and Network took over the
// numbers of the macro pad (1) and the Stream Deck (3), so a panel that opened to one of those opens to its successor.
enum Function : uint8_t { FN_STATS, FN_JELLYFIN, FN_LAUNCHER, FN_NETWORK, FN_RADAR, FN_SPOTIFY, FN_PRINTER, FN_COUNT };

extern Settings settings;

// Shown on the settings page. Ages in seconds since a source last answered; UINT32_MAX = never.
struct SysInfo {
  int rssi; char ip[16]; uint32_t uptimeS, heapKB, psramKB; uint32_t ageS[5];  // ageS: pc, nas, unraid, docker, printer
  char host[24], mac[18];  // its mDNS name (serverpanel-xxxx) and Wi-Fi MAC: About, to tell the panels apart
};

// Fonts for what Inter lacks (Japanese, accented Latin) from dir: <role>.vlw files from tools/mkfonts.py sd, e.g. on
// the microSD card. Returns how many roles got one; text falls back to them from then on.
int uiLoadExtraFonts(const char* dir);
bool uiPhoto(const tm* clock);  // draws the next <card>/photos/*.jpg with the time; false = no photos
void uiSetCardDir(const char* dir);  // the microSD card (main.cpp: /sdcard): Docker icons, print history
void uiDraw(const Data& d, const Status& s, const tm* clock, bool night, const SysInfo& sys);  // clock = nullptr until NTP syncs
bool uiTakeSettingsChanged();  // true once after the user changes a setting (main.cpp saves it)
bool uiTakeRestart();          // true once after "Restart panel" is confirmed
void uiTap(int x, int y);    // page dots jump; gauges/disks/containers open detail views; any tap closes a detail view
void uiSwipe(int dir);       // +1 next page, -1 previous (closes a detail view instead, if one is open)
bool uiDrag(int x0, int y0, int x1);  // a drag that started on a slider sets it where it ended; false: not on one
void uiNextPage();           // for timed rotation (PAGE_SECONDS)
void uiShowPage(Page p);     // jump straight to a page, closing any detail view; PAGE_COUNT = the launcher
void uiShowLauncher();       // home screen (swipe up): a tile per app
void uiHome();               // the panel's Function (settings): at start-up and on waking
void uiShowApp(uint8_t fn);  // open an app on its usual tab (main.cpp: the printer when a print ends)

// Printer camera. uiCamDecode decodes a JPEG at exactly half size into dst; it touches nothing else, so the camera
// task calls it, keeping the decode off loop()'s task. uiCamFrame then copies that picture in (call it from the
// drawing task); it returns uiCamWanted(), i.e. whether the frame is worth a redraw.
bool uiCamDecode(LGFX_Sprite& dst, const uint8_t* jpg, size_t len);
bool uiCamFrame(const LGFX_Sprite& half);
bool uiCamWanted();          // the printer page or the full-screen camera is showing

// Weather radar app. radar.cpp downloads and times the loop; the image work is here so the preview runs it too.
// The map is RADAR_W x RADAR_H in Web Mercator (256 px tiles), centred on settings.radarLat/Lon.
constexpr int RADAR_W = 1024, RADAR_H = 536;  // full width, above the strip
constexpr int RADAR_ZOOMS[] = {10, 8, 6}, N_RADAR_ZOOMS = 3;  // local (~130 km across), regional, wide
// World pixel of the map's top-left corner at zoom z, and the map's extent in EPSG:3857 metres (for the radar WMS).
void uiRadarOrigin(float lat, float lon, int z, double& left, double& top);
void uiRadarBBox(float lat, float lon, int z, double& minX, double& minY, double& maxX, double& maxY);
// A map tile source: tile (x, y) at zoom z as a JPEG or PNG, or false if it's missing.
typedef bool (*RadarTileFn)(int z, int x, int y, const uint8_t*& img, size_t& len);
// Builds a map layer into dst from tiles, over `fill`: the base map, or the place names on black (RADAR_CLEAR).
constexpr uint32_t RADAR_CLEAR = 0x000000;  // the label layer's transparent colour
bool uiRadarLayer(LGFX_Sprite& dst, float lat, float lon, int z, RadarTileFn tile, uint32_t fill);
// dst = base, then a radar frame (a PNG, transparent where there's no echo), then the label layer, so place names
// stay readable over heavy echoes (nullptr = none). Built once per view, the layers make a frame mostly copying.
bool uiRadarCompose(LGFX_Sprite& dst, const LGFX_Sprite& base, const uint8_t* png, size_t len, const LGFX_Sprite* labels);
// Local weather for the radar screen, from api.weather.gov (radar.cpp fetches it while the radar is open).
// ~5 KB with the alert texts: keep instances on the heap (PSRAM), not in internal RAM.
struct WxAlert {
  char event[48];      // e.g. "Severe Thunderstorm Warning"
  char severity[12];   // Extreme, Severe, Moderate, Minor or Unknown
  time_t ends;         // UTC; 0 = until further notice
  char text[1536];     // headline, description and instructions; paragraphs separated by '\n'
};
struct Weather {
  bool have = false;                          // conditions and forecast fetched for the current place
  float tempF = NAN, windMph = NAN, humidity = NAN;
  char sky[40] = "", windDir[4] = "";         // "Mostly Cloudy", "SE"
  struct Period { char name[24]; int temp; char brief[48]; int pop; } periods[2];  // pop: rain chance %, -1 = none
  int nPeriods = 0;
  bool alertsKnown = false;                   // the alert check has answered (with none, or some)
  int nAlerts = 0;
  WxAlert alerts[3];                          // most severe first
};
void uiRadarWeather(const Weather& w);  // from the drawing task: the latest weather for the radar screen
// From the drawing task: the next frame of the loop (t = its time; frame of frames). Returns uiRadarWanted().
bool uiRadarFrame(const LGFX_Sprite& pic, time_t t, int frame, int frames);
bool uiRadarWanted();        // the radar map is showing (not one of its sheets)
const char* uiTakeRadarZip();  // a ZIP the user entered, once, for radar.cpp to look up; else nullptr
// radar.cpp's answer to that lookup: ok = found (place e.g. "Kansas City, MO"), else not found or no network.
void uiRadarPlace(bool ok, const char* zip, float lat, float lon, const char* place);

// Spotify app: what's playing on the user's account, from the Web API (spotify.cpp polls it while the app is on
// screen), and its controls. Album art goes through uiSpotifyDecode (the Spotify task) and uiSpotifyArt (loop()).
constexpr int SPOTIFY_ART = 420;  // album art drawn SPOTIFY_ART px square
struct Spotify {
  bool active = false;            // a device is playing or paused
  bool playing = false, shuffle = false, liked = false, canVolume = false;
  uint8_t repeat = 0;             // 0 off, 1 context (the playlist or album), 2 this track
  int volume = -1;                // the device's volume in %, -1 = unknown
  uint32_t progressMs = 0, durationMs = 0;
  char id[24] = "", title[96] = "", artist[96] = "", album[96] = "", device[40] = "";
  char error[72] = "";            // why the last request failed, for the header; "" = it didn't
};
// SP_CONTEXT: play library item arg; SP_DEVICE: move playback to device arg (indexes into the lists below).
enum SpotifyCmd : uint8_t { SP_PLAY, SP_PAUSE, SP_NEXT, SP_PREV, SP_SEEK, SP_VOLUME, SP_SHUFFLE, SP_REPEAT, SP_LIKE,
                            SP_CONTEXT, SP_DEVICE };
// The library sheet: recently played albums, playlists and artists, then the user's playlists. Covers come one at a
// time through uiSpotifyCover (index into item[]), decoded by uiSpotifyCoverDecode in the Spotify task.
constexpr int SPOTIFY_RECENT = 6, SPOTIFY_LISTS = 6, SPOTIFY_ITEMS = SPOTIFY_RECENT + SPOTIFY_LISTS, SPOTIFY_COVER = 148;
struct SpotifyItem { char name[56]; char sub[40]; };  // sub: "Album", "Playlist", "Artist", or the owner
struct SpotifyLibrary {  // recent first; error: why a row is empty when Spotify refused it
  bool known = false; int nRecent = 0, nLists = 0; SpotifyItem item[SPOTIFY_ITEMS]; char error[2][72] = {};
};
struct SpotifyDevice { char name[40]; char type[16]; bool active; int volume; };  // type: Computer, Smartphone, Speaker...
struct SpotifyDevices { bool known = false; int n = 0; SpotifyDevice d[8]; };
void uiSpotifyLibrary(const SpotifyLibrary& lib);
void uiSpotifyDevices(const SpotifyDevices& devs);
bool uiSpotifyCoverDecode(LGFX_Sprite& dst, const uint8_t* jpg, size_t len);  // SPOTIFY_COVER px square
void uiSpotifyCover(int i, const LGFX_Sprite& cover);
bool uiSpotifyLibraryOpen();                // the library sheet is showing (spotify.cpp fetches it then)
bool uiSpotifyDevicesOpen();                // the devices sheet is showing (spotify.cpp polls the devices then)
void uiSpotify(const Spotify& s);           // from the drawing task: the latest state
// Album art JPEG to SPOTIFY_ART px square, and its colour for the background (RGB888).
bool uiSpotifyDecode(LGFX_Sprite& dst, const uint8_t* jpg, size_t len, uint32_t& tint);
void uiSpotifyArt(const LGFX_Sprite& art, uint32_t tint);  // from the drawing task: new art (empty sprite = none)
bool uiSpotifyWanted();                     // the Spotify app is showing
// A control tapped, once: cmd + arg (seek: ms; volume: %; shuffle, like: 0/1; repeat: 0-2). False if none.
bool uiTakeSpotify(uint8_t& cmd, int& arg);
