// Renders the dashboard with sample data to preview.png, using the same ui.cpp as the firmware.
// Build: tools/build-preview.sh (needs zig + SDL2 headers; SDL is only LovyanGFX's desktop backend).
// Usage: preview [scenario [output prefix]]. Scenarios: normal (default), hot (amber/red alerts), idle (quiet night,
// 24 h clock), offline (PC + Docker down, clock not synced), night (night palette). One per run: ui.cpp keeps
// history in statics, so each scenario needs a fresh process.
#include "../src/ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LGFX_Sprite spr;

// Weather radar map tiles saved in .pio/preview/radar/ (not in the repo): z_x_y.jpg (base), z_x_y_l.png (labels).
static bool previewTile(const char* fmt, int z, int x, int y, const uint8_t*& img, size_t& len, uint8_t* buf, size_t cap) {
  char path[96];
  snprintf(path, sizeof path, fmt, z, x, y);
  FILE* f = fopen(path, "rb");
  if (!f) return false;
  len = fread(buf, 1, cap, f);
  fclose(f);
  img = buf;
  return true;
}
static bool baseTile(int z, int x, int y, const uint8_t*& img, size_t& len) {
  static uint8_t buf[128 * 1024];
  return previewTile(".pio/preview/radar/%d_%d_%d.jpg", z, x, y, img, len, buf, sizeof buf);
}
static bool labelTile(int z, int x, int y, const uint8_t*& img, size_t& len) {
  static uint8_t buf[128 * 1024];
  return previewTile(".pio/preview/radar/%d_%d_%d_l.png", z, x, y, img, len, buf, sizeof buf);
}

static float noise() {  // deterministic, so the preview is the same every run
  static uint32_t s = 12345;
  s = s * 1664525 + 1013904223;
  return (s >> 8) / float(1 << 24) - 0.5f;
}

int main(int argc, char** argv) {
  enum { NORMAL, HOT, IDLE, OFFLINE, NIGHT } sc = NORMAL;
  const char* scName = argc > 1 ? argv[1] : "normal";
  const char* names[] = {"normal", "hot", "idle", "offline", "night"};
  int found = -1;
  for (int i = 0; i < 5; i++) if (!strcmp(scName, names[i])) found = i;
  if (found < 0) { fprintf(stderr, "unknown scenario %s\n", scName); return 1; }
  sc = decltype(sc)(found);
  const char* prefix = argc > 2 ? argv[2] : "";
  if (sc == IDLE) settings.clock24 = 1;

  spr.setColorDepth(lgfx::color_depth_t::rgb565_nonswapped);  // the panel's frame buffer format, so format bugs show here too
  spr.createSprite(W, H);
  printf("extra fonts: %d of 7 from sd/fonts\n", uiLoadExtraFonts("sd/fonts"));  // tools/mkfonts.py sd
  uiSetCardDir(".pio/preview");  // container icons, photos and timelapses (tools/preview_data.py), if any

  Data d;
  Status st{true, true, true, true, true, true, true, true, true, true, true, true};
  if (sc == OFFLINE) st.pc = st.docker = st.printer = false;  // their graphs end in a gap
  {  // the hub's graph history: one point per slot, idle then a gaming session
    static float v[14][HIST_N];  // pc 5, nas 7, printer 2
    for (int i = 0; i < HIST_N; i++) {
      float t = i / float(HIST_N), game = sc == IDLE ? 0 : sc == HOT ? 1.1f : t > 0.45f ? 1 : 0;
      const bool off = sc == OFFLINE && t >= 0.8f;  // went down near the end: the graphs show the gap
      // Printer: heats up halfway in, then prints (idle: finished, cooling down).
      float heat = sc == IDLE ? fmaxf(1.5f - t * 1.5f, 0) : fminf(fmaxf((t - 0.5f) * 8, 0), 1);
      float burst = sc == IDLE ? 0 : sc == HOT ? 1.6f : (i > 120 && i < 200) ? 1 : 0;  // a download
      const float x[] = {6 + game * 30 + 8 * sinf(i * 0.11f) * game + 4 * noise(), 38 + game * 22 * fminf((t - 0.45f) * 6, 1) + 2 * noise(),
                         3 + game * (88 + 6 * noise()) + 2 * noise(), 35 + game * 33 * fminf((t - 0.45f) * 4, 1) + noise(), 47 + noise(),
                         10 + 25 * burst + 4 * noise(), 62 + 12 * burst * fminf((i - 120) / 20.0f, 1) + 1.5f * noise(),
                         5 + 40 * burst + 3 * noise(),  // Jellyfin transcode during the download
                         38 + 14 * burst * fminf((i - 120) / 15.0f, 1) + noise(), 15 + 0.5f * noise(),
                         (25 + burst * 640 + 15 * sinf(i * 0.2f) + 10 * noise()) * 1e6f, (8 + 30 * fmaxf(sinf(i * 0.05f), 0) + 4 * noise()) * 1e6f,
                         26 + heat * 194 + (heat > 0.99f ? 1.5f * noise() : 0), 25 + heat * 40 + 0.3f * noise()};
      for (int k = 0; k < 14; k++) v[k][i] = off && (k < 5 || k >= 12) ? NAN : x[k];
    }
    const char* pcK[] = {"cpu", "cpu_t", "gpu", "gpu_t", "ram"};
    const char* nasK[] = {"cpu", "cpu_t", "gpu", "gpu_t", "ram", "rx_bps", "tx_bps"};
    for (int k = 0; k < 5; k++) uiHistFeed(0, pcK[k], v[k], v[k], HIST_N, true);
    for (int k = 0; k < 7; k++) uiHistFeed(1, nasK[k], v[5 + k], v[5 + k], HIST_N, true);
    uiHistFeed(4, "noz", v[12], v[12], HIST_N, true);
    uiHistFeed(4, "bed", v[13], v[13], HIST_N, true);
  }
  {  // the PC's CPU and the NAS's network again, as averages with brief spikes above them: the long windows show the
     // peaks as a band
    static float avg[HIST_N], peak[HIST_N];
    auto feed = [&](int group, const char* key, float base, float swing, float spike, int every) {
      for (int i = 0; i < HIST_N; i++) {
        avg[i] = base + swing * (0.5f + 0.5f * sinf(i * 0.045f)) + base * 0.05f * noise();
        peak[i] = avg[i] * 1.15f + (i % every == 7 ? spike * (0.6f + 0.4f * sinf(i * 1.7f)) : 0);
      }
      uiHistFeed(group, key, avg, peak, HIST_N, true);
    };
    feed(0, "cpu", 12, 18, 55, 23);
    feed(0, "rx_bps", 20e6f, 40e6f, 400e6f, 37);
    feed(0, "tx_bps", 3e6f, 5e6f, 40e6f, 43);
    feed(1, "rx_bps", 30e6f, 60e6f, 600e6f, 31);
    feed(1, "tx_bps", 8e6f, 12e6f, 90e6f, 41);
    feed(5, "five_hour", 10, 40, 20, 29);
    feed(5, "seven_day", 12, 8, 2, 53);
  }
  d.pcCpu = 31; d.pcCpuT = 61; d.pcGpu = 94; d.pcGpuT = 68; d.pcRam = 47; d.pcRx = 48e6f; d.pcTx = 6.2e6f;
  d.nasCpu = 12; d.nasCpuT = 54; d.nasGpu = 38; d.nasGpuT = 51; d.nasRam = 15;
  if (sc == HOT) {  // every gauge kind past warn (amber) or crit (red)
    d.pcCpu = 88; d.pcCpuT = 92; d.pcGpu = 99; d.pcGpuT = 81; d.pcRam = 96;
    d.nasCpu = 97; d.nasCpuT = 84; d.nasGpu = 92; d.nasGpuT = 88; d.nasRam = 90;
  } else if (sc == IDLE) {
    d.pcCpu = 3; d.pcCpuT = 36; d.pcGpu = 1; d.pcGpuT = 33; d.pcRam = 21; d.pcRx = 0.1e6f; d.pcTx = 0.05e6f;
    d.nasCpu = 2; d.nasCpuT = 41; d.nasGpu = 0; d.nasGpuT = 34; d.nasRam = 14; d.nasRx = 0.2e6f; d.nasTx = 0.1e6f;
  }
  // Claude on Home: operational (hot: a major outage, the weekly limit nearly used; offline: no hub reading)
  d.claude = {0, 42, 18, 2 * 3600 + 14 * 60, 3 * 86400 + 4 * 3600, 180, "All Systems Operational"};
  if (sc == HOT) d.claude = {2, 64, 93, 40 * 60, 9 * 3600, 30, "Partial System Outage"};
  else if (sc == OFFLINE) d.claude = {};

  // Printer: mid-print (hot: paused on a filament runout with an error and Ludicrous speed; idle: finished).
  Printer& p = d.pr;
  strcpy(p.name, "Benchy_PLA_0.2mm_plate_1");
  strcpy(p.fil, "PLA");
  strcpy(p.state, "RUNNING");
  p.stage = 0; p.pct = 42; p.mins = 83; p.layer = 118; p.layers = 284; p.speed = 2;
  p.noz = 219; p.nozT = 220; p.bed = 65; p.bedT = 65;
  p.fan[0] = 100; p.fan[1] = 40; p.fan[2] = 30;
  if (sc == HOT) { strcpy(p.state, "PAUSE"); p.stage = 6; p.err = 0x07008011; p.speed = 4; p.fan[0] = 0; }
  // Camera: a real frame if one was saved (.pio/preview/camera.jpg, not in the repo: it shows your printer).
  // Without it the page shows its "connecting" placeholder.
  if (FILE* f = fopen(".pio/preview/camera.jpg", "rb")) {
    static uint8_t jpg[256 * 1024];
    size_t n = fread(jpg, 1, sizeof jpg, f);
    fclose(f);
    LGFX_Sprite pic;  // the same path the firmware's camera task takes
    if (uiCamDecode(pic, jpg, n)) uiCamFrame(pic);
  }
  if (sc == IDLE) {
    strcpy(p.state, "FINISH");
    p.pct = 100; p.mins = 0; p.layer = p.layers; p.noz = 28; p.nozT = 0; p.bed = 27; p.bedT = 0;
    p.fan[0] = p.fan[1] = p.fan[2] = 0;
  }

  const struct { const char* name; float pct, temp, tb; } disks[] = {
      {"disk1", 91, 38, 12}, {"disk2", 84, 36, 12}, {"disk3", 77, NAN, 12}, {"disk4", 62, NAN, 12},
      {"disk5", 40, 35, 12}, {"disk6", 12, NAN, 12}, {"cache", 46, 47, 2}};
  for (auto& k : disks) {
    Disk& x = d.disks[d.nDisks++];
    strncpy(x.name, k.name, sizeof x.name);
    x.pct = k.pct; x.temp = k.temp; x.sizeTB = k.tb;
    if (sc == HOT) { x.pct = fminf(k.pct + 6, 99); if (k.temp > 0) x.temp = k.temp + 13; }  // 97% red, 53 C red
    if (sc == IDLE) x.temp = NAN;  // all spun down
  }
  d.arraySizeKB = 6 * 12e9;
  d.arrayFreeKB = d.arraySizeKB * 0.356;

  const struct { const char* name; const char* status; const char* up; float cpu, mb; } ctrs[] = {
      {"binhex-official-pihole", "healthy", "a week", 0.3f, 610}, {"binhex-radarr", "healthy", "a week", 0.1f, 577},
      {"binhex-sabnzbd", "healthy", "a week", 18.4f, 251}, {"binhex-sonarr", "healthy", "a week", 0.1f, 772},
      {"Glances", "running", "45 mins", 0.8f, 136}, {"Jellyfin", "healthy", "a week", 42.7f, 3480},
      {"overseerr", "running", "a week", 0.0f, 400}, {"scrypted", "exited", "", 0.0f, 0}};
  for (auto& c : ctrs) {
    Container& x = d.ctr[d.nCtr++];
    strncpy(x.name, c.name, sizeof x.name); strncpy(x.status, c.status, sizeof x.status);
    strncpy(x.uptime, c.up, sizeof x.uptime);
    x.cpu = sc == IDLE ? 0 : c.cpu; x.memMB = c.mb;
    if (sc == HOT && c.cpu > 10) x.cpu = 97;
  }

  {  // disk and container history from the hub, so their detail views have data
    static float a[HIST_N], b[HIST_N];
    char key[48];
    for (int k = 0; k < d.nDisks; k++) {
      for (int i = 0; i < HIST_N; i++) { a[i] = d.disks[k].temp + 0.6f * sinf(i * 0.05f + k) - 0.6f; b[i] = d.disks[k].pct; }
      snprintf(key, sizeof key, "%s/temp", d.disks[k].name); uiHistFeed(2, key, a, a, HIST_N, true);
      snprintf(key, sizeof key, "%s/pct", d.disks[k].name);  uiHistFeed(2, key, b, b, HIST_N, true);
    }
    for (int k = 0; k < d.nCtr; k++) {
      const bool jf = k == 5;  // Jellyfin
      for (int i = 0; i < HIST_N; i++) {
        a[i] = !jf ? d.ctr[k].cpu : sc == IDLE ? 0.1f : sc == HOT ? 90 + 6 * noise() : 30 + 15 * sinf(i * 0.04f) + 5 * noise();
        b[i] = d.ctr[k].memMB - (jf ? (HIST_N - i) * 0.8f : 0);
      }
      snprintf(key, sizeof key, "%s/cpu", d.ctr[k].name);    uiHistFeed(3, key, a, a, HIST_N, true);
      snprintf(key, sizeof key, "%s/mem_mb", d.ctr[k].name); uiHistFeed(3, key, b, b, HIST_N, true);
    }
  }

  {  // the hub's print log for the History tab (made up)
    const struct { const char* name; int mins; bool ok; } jobs[] = {
        {"Raspberry Pi case lid", 97, true}, {"Raspberry Pi case lid", 95, false}, {"Calibration cube", 18, true},
        {"Headphone stand", 322, true}, {"Spool holder arm", 136, true}, {"Enclosure bezel v4", 498, true},
        {"Enclosure bezel v3", 412, false}, {"Cable clips x12", 51, true}, {"Benchy_PLA_0.2mm_plate_1", 84, true}};
    PrintLog& l = d.prints;
    l.total = 0;
    const uint32_t now = uint32_t(time(nullptr));
    for (int k = 0; k < 9; k++) {  // newest first, one every 2 days 5 hours
      const uint32_t end = now - k * (86400 * 2 + 3600 * 5), secs = jobs[k].mins * 60;
      l.total++; l.failed += !jobs[k].ok; l.secs += secs;
      if (k < 7) l.dayH[PRINT_DAYS - 1 - (now - end) / 86400] += secs / 3600.0f;
      if (l.n < PRINT_ROWS) { PrintJob& j = l.rows[l.n++]; j.end = end; j.secs = secs; j.ok = jobs[k].ok; snprintf(j.name, sizeof j.name, "%s", jobs[k].name); }
    }
  }

  // Jellyfin: two streams (one transcoding), the newest items and the library's size. No posters: their titles show.
  {
    Jellyfin& j = d.jf;
    j.known = true;
    j.movies = 412; j.shows = 58; j.episodes = 2904;
    if (sc != IDLE) {
      j.s[0] = {"The Expanse", "S3 / E5 / Triple Point", "Thomas", "Living room TV", "Direct play", "1080p", false,
                17 * 60000 + 2000, 44 * 60000 + 51000, "a"};
      j.s[1] = {"Arrival", "Movie / 2016", "Sam", "Bedroom", "Transcode", "4K -> 1080p", false, 81 * 60000, 116 * 60000, "b"};
      j.nStreams = 2; j.nTranscode = 1;
    }
    const char* const latest[][2] = {{"Dune: Part Two", "Movie / 2024"}, {"Severance", "S2 / E8"}, {"The Bear", "S3 / E1"},
        {"Arrival", "Movie / 2016"}, {"Shogun", "S1 / E10"}, {"Blade Runner 2049", "Movie / 2017"}, {"Andor", "S2 / E3"},
        {"Fallout", "S1 / E8"}, {"Past Lives", "Movie / 2023"}, {"Slow Horses", "S4 / E6"}, {"Oppenheimer", "Movie / 2023"},
        {"Foundation", "S2 / E10"}, {"Interstellar", "Movie / 2014"}, {"The Expanse", "S3 / E6"}};
    for (auto& it : latest) {
      JfItem& o = j.latest[j.nLatest++];
      snprintf(o.title, sizeof o.title, "%s", it[0]);
      snprintf(o.sub, sizeof o.sub, "%s", it[1]);
      snprintf(o.poster, sizeof o.poster, "p%d", j.nLatest);
    }
  }
  // Network: Pi-hole's day (a sine of activity, a fifth blocked), its top lists, and the router's devices.
  {
    NetStats& n = d.net;
    n.piKnown = n.routerKnown = true;
    n.queries = 48213; n.blocked = 9871; n.pctBlocked = 20.5f; n.clients = 23;
    n.blocking = sc != HOT; n.pausedS = sc == HOT ? 252 : 0;
    n.nHist = 72; n.histSlotMin = 10; n.histWin = 1;  // the queries graph opens on 12 h (with a spike, as people look for)
    for (int i = 0; i < 72; i++) {
      float hr = 12 + i / 6.0f, act = 0.25f + 0.55f * fmaxf(0, sinf((hr - 6) / 24 * 2 * 3.14159f)) + 0.15f * (hr >= 18);
      n.histTotal[i] = uint16_t(400 * (act + 0.05f * noise()));
      n.histBlocked[i] = uint16_t(n.histTotal[i] * (0.2f + 0.04f * noise()));
      if (i == 50) { n.histTotal[i] *= 3; n.histBlocked[i] *= 5; }
    }
    const char* const blocked[] = {"doubleclick.net", "app-measurement.com", "ads.roku.com", "graph.facebook.com", "telemetry.microsoft.com"};
    const int bc[] = {1204, 988, 742, 611, 530};
    for (int i = 0; i < 5; i++) { snprintf(n.topBlocked[i].name, 40, "%s", blocked[i]); n.topBlocked[i].count = bc[i]; }
    n.nTopBlocked = 5;
    const struct { const char* name; const char* ip; const char* link; int sig, q; } dv[] = {
        {"LivingRmAppleTV", "192.168.1.6", "5GHz", 56, 8912}, {"Pixel-9", "192.168.1.52", "5GHz", 90, 6405},
        {"WINTERMUTE", "192.168.1.10", "wired", -1, 5877}, {"SAGA", "192.168.1.99", "wired", -1, 4120},
        {"Bambu-P1S", "192.168.1.19", "2.4GHz", 55, 1033}, {"serverpanel", "192.168.1.17", "5GHz", 70, 702},
        {"Tesla_Model_3", "192.168.1.8", "2.4GHz", 36, 655}, {"WLEDWALL", "192.168.1.4", "2.4GHz", 47, 212},
        {"wled-adfdb0", "192.168.1.2", "2.4GHz", 55, 180}, {"MacBookAir", "192.168.1.5", "wired", -1, 96}};
    for (auto& x : dv) {
      NetDev& e = n.dev[n.nDevs++];
      snprintf(e.name, sizeof e.name, "%s", x.name); snprintf(e.ip, sizeof e.ip, "%s", x.ip);
      snprintf(e.link, sizeof e.link, "%s", x.link); e.signal = x.sig; e.queries = x.q;
      (x.sig < 0 ? n.nWired : n.nWifi)++;
    }
    for (int i = 0; i < 4; i++) { snprintf(n.topClients[i].name, 40, "%s", dv[i].name); n.topClients[i].count = dv[i].q; }
    n.nTopClients = 4;
    n.todayDownMB = 2402; n.todayUpMB = 48.18f; n.downBps = 18.4e6f; n.upBps = 1.2e6f;
    n.nLive = 61;  // the Speed tab's 5-minute view: a download burst and a steady trickle up
    n.liveStep = 5; n.liveWin = 0; n.liveEnd = 1797100000; n.livePeak = 148e6f;
    for (int i = 0; i < 61; i++) {
      const float burst = i > 24 && i < 48 ? 140e6f * (0.8f + 0.2f * sinf(i * 1.0f)) : 0;
      n.liveDown[i] = uint16_t((4e6f + 3e6f * sinf(i * 0.42f) * sinf(i * 0.12f) + 3e6f + burst) / 1e5f);  // 100 kb/s
      n.liveUp[i] = uint16_t((1.2e6f + 0.6e6f * sinf(i * 0.57f) + (burst > 0 ? 3e6f : 0)) / 1e5f);
    }
    n.downBps = n.liveDown[60] * 1e5f; n.upBps = n.liveUp[60] * 1e5f;
    n.routerCpu = 7; n.routerMem = 53; n.livePhase = 0.5f;
  }

  tm clock = {};
  clock.tm_hour = 21; clock.tm_min = 47; clock.tm_mday = 10; clock.tm_mon = 9; clock.tm_year = 126; clock.tm_wday = 6;
  clock.tm_isdst = -1;
  mktime(&clock);  // fills in tm_yday (and tm_isdst), as the panel's clock has them
  // Weather radar at the regional zoom: base map and a NOAA frame from .pio/preview/radar/ (saved tiles and
  // radar_<zoom>.png, not in the repo), composed by the same ui.cpp code the firmware's radar task uses. Without
  // them the radar screen shows its "Loading" state.
  settings.radarZoom = 1;
  {
    static LGFX_Sprite base, labels, pic;
    const int z = RADAR_ZOOMS[settings.radarZoom];
    char path[64];
    snprintf(path, sizeof path, ".pio/preview/radar/radar_%d.png", z);
    static uint8_t png[512 * 1024];
    FILE* f = fopen(path, "rb");
    if (f && uiRadarLayer(base, settings.radarLat, settings.radarLon, z, baseTile, 0x242424u) &&
        uiRadarLayer(labels, settings.radarLat, settings.radarLon, z, labelTile, RADAR_CLEAR)) {
      size_t n = fread(png, 1, sizeof png, f);
      tm t = clock;
      t.tm_min -= 4;  // NOAA's latest frame is a few minutes old
      t.tm_isdst = -1;  // let mktime work out DST, or the time is an hour off half the year
      if (uiRadarCompose(pic, base, png, n, &labels))
        uiRadarFrame(pic, mktime(&t), 9, 10);
    }
    if (f) fclose(f);
  }
  {  // Local weather on the radar screen; the hot scenario adds a warning and a watch (the banner, the alert sheet).
    static Weather w;  // static: ~5 KB
    w.have = true;
    w.tempF = sc == HOT ? 97 : 82; w.windMph = 8; w.humidity = 51;
    strcpy(w.sky, "Mostly Cloudy"); strcpy(w.windDir, "SE");
    w.periods[0] = {"This Afternoon", 85, "Mostly Sunny", 7};
    w.periods[1] = {"Tonight", 63, "Chance Showers And Thunderstorms", 40};
    w.nPeriods = 2;
    w.alertsKnown = true;
    if (sc == HOT) {
      tm e = clock;
      e.tm_hour += 1; e.tm_min = 15; e.tm_isdst = -1;
      w.alerts[0] = {"Severe Thunderstorm Warning", "Severe", mktime(&e),
                     "Severe Thunderstorm Warning until 10:15 PM CDT for northern Bexar County\n"
                     "* WHAT...A severe thunderstorm capable of producing 60 mph wind gusts and quarter size hail.\n"
                     "* WHERE...Northern Bexar County, including Universal City and Live Oak.\n"
                     "* IMPACTS...Hail damage to vehicles is expected. Expect wind damage to roofs, siding and trees.\n"
                     "For your protection move to an interior room on the lowest floor of a building."};
      e = clock;
      e.tm_mday += 1; e.tm_hour = 7; e.tm_min = 0; e.tm_isdst = -1;
      w.alerts[1] = {"Flood Watch", "Moderate", mktime(&e),
                     "Flood Watch in effect through Sunday morning\n"
                     "* WHAT...Flash flooding caused by excessive rainfall is possible.\n"
                     "* WHERE...Portions of south central Texas."};
      w.nAlerts = 2;
    }
    uiRadarWeather(w);
  }
  // Spotify: a track mid-way (hot: paused, liked, shuffle and repeat-one on; offline: nothing playing). Album art
  // from .pio/preview/spotify.jpg if saved (not in the repo), through the same decode the firmware's task uses.
  if (sc != OFFLINE) {
    Spotify s;
    s.active = true;
    s.playing = sc != HOT;
    s.liked = s.shuffle = sc == HOT;
    s.repeat = sc == HOT ? 2 : 1;
    s.volume = 64;
    s.canVolume = sc != IDLE;
    s.progressMs = 83000;
    s.durationMs = 355000;
    strcpy(s.id, "4uLU6hMCjMI75M1A2tKUQC");
    // idle: Japanese, from the microSD card's fonts (and a title long enough to wrap between characters)
    strcpy(s.title, sc == HOT ? "A Rather Long Song Title That Needs Two Lines To Fit" : sc == IDLE ? "夜に駆ける、あの日の約束を忘れないように"
                                                                                        : "Bohemian Rhapsody");
    strcpy(s.artist, sc == IDLE ? "YOASOBI" : "Queen");
    strcpy(s.album, sc == IDLE ? "THE BOOK  /  Café Sessions" : "Bohemian Rhapsody (The Original Soundtrack)");
    strcpy(s.device, "WINTERMUTE");
    uiSpotify(s);
    if (FILE* f = fopen(".pio/preview/spotify.jpg", "rb")) {
      static uint8_t jpg[256 * 1024];
      size_t n = fread(jpg, 1, sizeof jpg, f);
      fclose(f);
      LGFX_Sprite art;
      uint32_t tint;
      if (uiSpotifyDecode(art, jpg, n, tint)) uiSpotifyArt(art, tint);
      LGFX_Sprite cover;  // every library item shares the sample cover, but Liked Songs (a placeholder)
      if (uiSpotifyCoverDecode(cover, jpg, n))
        for (int i = 0; i < SPOTIFY_ITEMS; i++) if (i != 1) uiSpotifyCover(i, cover);
    }
    SpotifyLibrary lib;
    const char* const items[][2] = {{"Bohemian Rhapsody (The Original Soundtrack)", "Queen"}, {"Liked Songs", "Playlist"},
        {"Late Night Coding", "You"}, {"Queen", "Artist"}, {"Random Access Memories", "Daft Punk"}, {"Synthwave Drive", "You"},
        {"Late Night Coding", "You"}, {"Synthwave Drive", "You"}, {"Workout", "You"}, {"Chill Sunday", "You"},
        {"Road Trip 2026", "You"}, {"Focus", "You"}};
    for (int i = 0; i < SPOTIFY_ITEMS; i++) { strcpy(lib.item[i].name, items[i][0]); strcpy(lib.item[i].sub, items[i][1]); }
    lib.known = true; lib.nRecent = SPOTIFY_RECENT; lib.nLists = SPOTIFY_LISTS;
    uiSpotifyLibrary(lib);
    for (int i = 0; i < SPOTIFY_ITEMS; i++) if (i != 1) {  // uiSpotifyLibrary clears the covers: hand them again
      if (FILE* f = fopen(".pio/preview/spotify.jpg", "rb")) {
        static uint8_t jpg[256 * 1024];
        size_t n = fread(jpg, 1, sizeof jpg, f);
        fclose(f);
        static LGFX_Sprite cover;
        if (i == 0 && !uiSpotifyCoverDecode(cover, jpg, n)) break;
        uiSpotifyCover(i, cover);
      }
    }
    SpotifyDevices devs;
    const struct { const char* name; const char* type; bool active; int vol; } dv[] = {
        {"WINTERMUTE", "Computer", true, 64}, {"Pixel 9", "Smartphone", false, -1}, {"Living Room", "Speaker", false, 35},
        {"Office TV", "TV", false, 20}};
    for (auto& x : dv) {
      SpotifyDevice& e = devs.d[devs.n++];
      strcpy(e.name, x.name); strcpy(e.type, x.type); e.active = x.active; e.volume = x.vol;
    }
    devs.known = true;
    uiSpotifyDevices(devs);
  }
  // Pages, plus detail views opened by simulated taps (tapX < 0 = no tap) on the page as drawn,
  // which also exercises the tap targets: first gauge, first disk row, first container row.
  // graph: a graph window to show (0 = the default).
  const struct { Page page; int tapX, tapY; const char* file; int tap2X = -1, tap2Y = 0; uint8_t graph = 0; } shots[] = {
      {PAGE_PC, -1, 0, "preview.png"}, {PAGE_NAS, -1, 0, "preview-nas.png"},
      {PAGE_STORAGE, -1, 0, "preview-storage.png"}, {PAGE_DOCKER, -1, 0, "preview-docker.png"},
      {PAGE_PRINTER, -1, 0, "preview-printer.png"}, {PAGE_CLAUDE, -1, 0, "preview-claude.png"},
      {PAGE_PC, 200, 260, "preview-detail-gauge.png"},       // the CPU load lane
      {PAGE_PRINTER, 830, 210, "preview-detail-printer.png"},  // the nozzle card
      {PAGE_PRINTER, 220, 568, "preview-printer-temps.png"},   // the dock's Temps tab
      {PAGE_PRINTER, 450, 568, "preview-printer-lapses.png"},  // the dock's Timelapses tab
      {PAGE_PRINTER, 300, 200, "preview-camera.png"},          // the camera image: full-screen view
      {PAGE_PRINTER, 830, 100, "preview-prints.png"},          // the job card: the History tab
      {PAGE_STORAGE, 130, 280, "preview-detail-disk.png"},
      {PAGE_DOCKER, 300, 130, "preview-detail-container.png"},
      {PAGE_NAS, -1, 0, "preview-nas-24h.png", -1, 0, GRAPH_24H},          // the long windows
      {PAGE_PC, 200, 260, "preview-detail-gauge-7d.png", -1, 0, GRAPH_7D},
      {PAGE_PC, 990, 28, "preview-settings.png", 100, 76},  // the gear, far right of the status bar; then Display
      {PAGE_PC, 990, 28, "preview-settings-function.png", 880, 87},  // then the Function dropdown
      // then each section of the menu on the left (rows 54 px apart)
      {PAGE_PC, 990, 28, "preview-settings-night.png", 100, 130},
      {PAGE_PC, 990, 28, "preview-settings-stats.png", 100, 184},
      {PAGE_PC, 990, 28, "preview-settings-printer.png", 100, 238},
      {PAGE_PC, 990, 28, "preview-settings-radar.png", 100, 292},
      {PAGE_PC, 990, 28, "preview-settings-spotify.png", 100, 346},
      {PAGE_PC, 990, 28, "preview-settings-jellyfin.png", 100, 400},
      {PAGE_PC, 990, 28, "preview-settings-network.png", 100, 454},
      {PAGE_PC, 990, 28, "preview-settings-about.png", 100, 508},
      {PAGE_COUNT, -1, 0, "preview-launcher.png"},     // PAGE_COUNT = home
      {PAGE_COUNT, 600, 480, "preview-jellyfin.png"},  // home, then the Jellyfin module
      {PAGE_COUNT, 600, 480, "preview-jellyfin-latest.png", 330, 568},  // then its Recently added tab
      {PAGE_COUNT, 880, 480, "preview-network.png"},   // home, then the Network module
      {PAGE_COUNT, 880, 480, "preview-network-devices.png", 262, 568},  // then its Devices tab
      {PAGE_COUNT, 880, 480, "preview-network-speed.png", 380, 568},    // then its Speed tab
      {PAGE_COUNT, 880, 300, "preview-spotify.png"},   // home, then the Spotify module
      {PAGE_COUNT, 880, 300, "preview-spotify-library.png", 300, 568},  // then the library button
      {PAGE_COUNT, 880, 300, "preview-spotify-devices.png", 415, 568}, // then the devices button
      {PAGE_COUNT, 600, 300, "preview-radar.png"},     // home, then the Weather Radar module
      {PAGE_COUNT, 600, 300, "preview-radar-location.png", 80, 88},  // then its place chip: the location sheet
      {PAGE_COUNT, 600, 300, "preview-radar-alert.png", 480, 88}};   // then the alert banner (hot): the alert sheet
  const uint8_t graphDefault = settings.graphMin;
  for (auto& shot : shots) {
    settings.graphMin = shot.graph ? shot.graph : graphDefault;
    uiShowPage(shot.page);
    SysInfo sys = {-58, "192.168.1.50", 3 * 86400 + 4 * 3600, 402, 31200, {2, 1, 14, 6, 1}, "serverpanel-a1b2", "10:BD:A3:00:A1:B2"};
    if (sc == OFFLINE) sys.ageS[0] = sys.ageS[3] = sys.ageS[4] = 372;
    if (sc == IDLE) { clock.tm_hour = 3; clock.tm_min = 12; }
    const tm* clk = sc == OFFLINE ? nullptr : &clock;
    bool night = sc == NIGHT;
    st.jellyfin = st.pihole = st.router = st.cam = sc != OFFLINE;
    uiDraw(d, st, clk, night, sys);
    if (shot.tapX >= 0) { uiTap(shot.tapX, shot.tapY); uiDraw(d, st, clk, night, sys); }
    if (shot.tap2X >= 0) { uiTap(shot.tap2X, shot.tap2Y); uiDraw(d, st, clk, night, sys); }
    char file[512];
    snprintf(file, sizeof file, "%s%s", prefix, shot.file);
    size_t len = 0;
    void* png = spr.createPng(&len, 0, 0, W, H);
    FILE* f = fopen(file, "wb");
    if (!png || !f) { fprintf(stderr, "PNG write failed\n"); return 1; }
    fwrite(png, 1, len, f);
    fclose(f);
    free(png);
    printf("wrote %s (%zu bytes)\n", file, len);
  }
  if (uiPhoto(sc == OFFLINE ? nullptr : &clock)) {  // the photo frame, from .pio/preview/photos (tools/photos.py)
    char file[512];
    snprintf(file, sizeof file, "%spreview-photo.png", prefix);
    size_t len = 0;
    void* png = spr.createPng(&len, 0, 0, W, H);
    if (FILE* f = png ? fopen(file, "wb") : nullptr) { fwrite(png, 1, len, f); fclose(f); printf("wrote %s\n", file); }
    free(png);
  }
  return 0;
}
