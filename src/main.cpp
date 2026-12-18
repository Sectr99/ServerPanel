// Homelab status panel: Waveshare ESP32-P4-WIFI6-Touch-LCD-7B (ESP32-P4 + C6 for Wi-Fi, 1024x600 MIPI-DSI).
// Polls LibreHardwareMonitor (desktop), Glances + Unraid API (NAS) over Wi-Fi; ui.cpp draws the dashboard.
#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include "psram_json.h"
#include <Wire.h>
#include <Preferences.h>
#include <SD_MMC.h>
#include <WebServer.h>
#include <lwip/sockets.h>  // send(MSG_DONTWAIT) for the /sd download
#include <ping/ping_sock.h>  // linkCheck: is it this panel's link or the hub?
#include <algorithm>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_mipi_dsi.h>
#include <esp_ldo_regulator.h>
#include "config.h"
#include "ui.h"
#include "services.h"
#include "printer.h"
#include "radar.h"
#include "spotify.h"
#include "sdcard.h"

// The loop task draws the UI: LovyanGFX copies each VLW glyph to the stack (alloca), and one digit of the Home
// clock is ~7.4 KB, which overflowed the default 8 KB stack. Peak use measured ~9 KB.
SET_LOOP_TASK_STACK_SIZE(18 * 1024);

// ---------- shared data (fetch task writes, UI reads) ----------
Data& shared = psNew<Data>();  // PSRAM: ~10 KB
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t fetchGen = 0;  // bumped after each fetch round (even a failed one): loop() redraws on change

// ---------- fetching: the server stats and the printer come from the hub (hub/hub.py) ----------
static WiFiClient statsNet;  // kept alive: one request every 2 s
static HTTPClient statsHttp;

static float num(JsonVariantConst v) { return v.isNull() ? NAN : v.as<float>(); }  // null = unknown

// Container uptime like Glances 4 gave it: "45 mins", "a week".
static void upText(char* out, size_t n, long up) {
  const struct { long s; const char *one, *many; } units[] = {
      {604800, "a week", "weeks"}, {86400, "a day", "days"}, {3600, "an hour", "hours"}, {60, "a min", "mins"}};
  *out = 0;
  if (up < 0) return;
  if (up < 60) { strlcpy(out, "just now", n); return; }
  for (const auto& u : units)
    if (up >= u.s) {
      if (up < 2 * u.s) strlcpy(out, u.one, n);
      else snprintf(out, n, "%ld %s", up / u.s, u.many);
      return;
    }
}

// The graph history the screen needs comes with the stats: loop() says which group and window (statsGroup,
// statsWin), the fetch task asks for what's new since the last reply's end, and hands the points to loop() in histFeed
// (one at a time: no new history is asked for until loop() has taken the last).
static volatile int statsGroup = -1;
static const char* volatile statsWin = "15m";
static volatile bool statsFast = true;  // false while the screen sleeps: poll every 10 s instead of 2 s
static volatile bool statsPrints = false;  // the printer's History tab shows: ask for the print log too
constexpr int FEED_MAX = 2 * MAX_CTR;
struct HistFeed {
  int group, n, count; bool full; const char* win;
  char key[FEED_MAX][40]; float avg[FEED_MAX][HIST_N], peak[FEED_MAX][HIST_N];
};
static HistFeed* histFeed = nullptr;  // PSRAM
static volatile bool feedReady = false;

static void takeHistory(JsonObjectConst h, const char* win) {
  HistFeed& f = *histFeed;
  f.group = h["group"] == "pc" ? 0 : h["group"] == "nas" ? 1 : h["group"] == "disks" ? 2 : h["group"] == "docker" ? 3 : h["group"] == "printer" ? 4 : 5;
  f.n = std::min<int>(h["n"] | 0, HIST_N);
  f.full = h["full"] | true;
  f.win = win;
  f.count = 0;
  for (JsonPairConst kv : h["series"].as<JsonObjectConst>()) {
    if (f.count >= FEED_MAX) break;
    strlcpy(f.key[f.count], kv.key().c_str(), sizeof f.key[0]);
    JsonArrayConst a = kv.value()["avg"], m = kv.value()["max"];
    for (int i = 0; i < f.n; i++) {
      f.avg[f.count][i] = a[i].isNull() ? NAN : a[i].as<float>();
      f.peak[f.count][i] = m[i].isNull() ? NAN : m[i].as<float>();
    }
    f.count++;
  }
  feedReady = true;
}

static uint32_t hubOkAt = 0;  // millis() of the last good stats reply (linkCheck)

static void fetchStats(Data& d) {
  if (!*HUB_URL) return;
  static int lastGroup = -1;
  static const char* lastWin = "";
  static double since = 0;  // the end of the history we have for (lastGroup, lastWin)
  if (!histFeed) histFeed = (HistFeed*)ps_malloc(sizeof(HistFeed));
  const int group = statsGroup;
  const char* win = statsWin;
  if (group != lastGroup || win != lastWin) since = 0;  // another graph: the whole window
  lastGroup = group; lastWin = win;
  String url = String(HUB_URL) + "/api/v1/stats";
  const bool hist = group >= 0 && histFeed && !feedReady;
  static const char* const GROUPS[] = {"pc", "nas", "disks", "docker", "printer", "claude"};
  if (hist) url += String("?hist=") + GROUPS[group] + "&window=" + win + "&since=" + String(since, 1);
  if (statsPrints) url += hist ? "&prints=1" : "?prints=1";
  int code = -1;
  for (int attempt = 0; attempt < 2; attempt++) {
    const bool reused = statsNet.connected();
    statsHttp.setConnectTimeout(800);
    statsHttp.setTimeout(2000);
    statsHttp.setReuse(true);
    if (!statsHttp.begin(statsNet, url)) return;
    statsHttp.addHeader("Authorization", "Bearer " HUB_TOKEN);
    code = statsHttp.GET();
    if (code > 0 || !reused) break;
    statsHttp.end();  // the hub closed the kept connection while idle: reconnect once
    statsNet.stop();
  }
  JsonDocument doc(&psram);
  const bool ok = code == 200 && !deserializeJson(doc, statsHttp.getString());
  statsHttp.end();
  static bool wasOk = true;  // log the changes, not every 2 s while the hub is away
  if (ok != wasOk)  // with the fetch task's least free stack so far (an error's log line once overflowed it)
    ok ? logOut.println("hub: stats back")
       : logOut.printf("hub: stats -> HTTP %d (stack free %u)\n", code, unsigned(uxTaskGetStackHighWaterMark(nullptr)));
  wasOk = ok;
  if (!ok) return;
  hubOkAt = millis();
  if (hist && doc["hist"]["end"].is<double>()) {
    takeHistory(doc["hist"], win);
    since = doc["hist"]["end"].as<double>();
  }
  const uint32_t now = millis();
  JsonObjectConst pc = doc["pc"], nas = doc["nas"], un = doc["unraid"], dk = doc["docker"], pr = doc["printer"];
  if (pr["up"]) {
    Printer& p = d.pr;
    p.noz = num(pr["noz"]); p.nozT = num(pr["noz_t"]); p.bed = num(pr["bed"]); p.bedT = num(pr["bed_t"]);
    p.pct = pr["pct"] | -1; p.mins = pr["mins"] | -1; p.layer = pr["layer"] | 0; p.layers = pr["layers"] | 0;
    p.stage = pr["stage"] | -1; p.speed = pr["speed"] | 0; p.err = pr["err"] | 0;
    for (int i = 0; i < 3; i++) p.fan[i] = pr["fan"][i] | -1;
    strlcpy(p.state, pr["state"] | "", sizeof p.state);
    strlcpy(p.name, pr["name"] | "", sizeof p.name);
    strlcpy(p.fil, pr["fil"] | "", sizeof p.fil);
    d.printerOk = now;
    printerState(p);  // the timelapse follows the layers
  }
  if (JsonObjectConst pl = doc["prints"]) {
    PrintLog& l = d.prints;
    l.total = pl["total"] | 0; l.failed = pl["failed"] | 0; l.secs = pl["secs"] | 0;
    for (int i = 0; i < PRINT_DAYS; i++) l.dayH[i] = pl["day_h"][i] | 0.0f;
    l.n = 0;
    for (JsonObjectConst r : pl["rows"].as<JsonArrayConst>()) {
      if (l.n >= PRINT_ROWS) break;
      PrintJob& j = l.rows[l.n++];
      j.end = r["end"] | 0; j.secs = r["secs"] | 0; j.ok = r["ok"] | false;
      strlcpy(j.name, r["name"] | "", sizeof j.name);
    }
  }
  JsonObjectConst cl = doc["claude"];
  d.claude.level = cl["up"] ? (cl["level"] | -1) : -1;
  d.claude.h5 = num(cl["five_hour"]); d.claude.wk = num(cl["seven_day"]);
  d.claude.h5In = cl["five_hour_reset_s"] | -1; d.claude.wkIn = cl["seven_day_reset_s"] | -1; d.claude.ageS = cl["age_s"] | -1;
  strlcpy(d.claude.desc, cl["desc"] | "", sizeof d.claude.desc);
  strlcpy(d.pcAway, pc["away"] | "", sizeof d.pcAway);
  if (pc["up"]) {
    d.pcCpu = num(pc["cpu"]); d.pcCpuT = num(pc["cpu_t"]); d.pcGpu = num(pc["gpu"]); d.pcGpuT = num(pc["gpu_t"]);
    d.pcRam = num(pc["ram"]); d.pcRx = num(pc["rx_bps"]); d.pcTx = num(pc["tx_bps"]);
    d.pcOk = now;
  }
  if (nas["up"]) {
    d.nasCpu = num(nas["cpu"]); d.nasCpuT = num(nas["cpu_t"]); d.nasGpu = num(nas["gpu"]); d.nasGpuT = num(nas["gpu_t"]);
    d.nasRam = num(nas["ram"]); d.nasRx = num(nas["rx_bps"]); d.nasTx = num(nas["tx_bps"]);
    d.nasOk = now;
  }
  if (un["up"]) {
    d.nDisks = 0;
    for (JsonObjectConst k : un["disks"].as<JsonArrayConst>()) {
      if (d.nDisks >= MAX_DISKS) break;
      Disk& x = d.disks[d.nDisks++];
      strlcpy(x.name, k["name"] | "?", sizeof x.name);
      x.pct = num(k["pct"]);
      x.sizeTB = num(k["size_tb"]);
      x.temp = num(k["temp"]);  // NaN while spun down
    }
    d.arraySizeKB = un["array_size_kb"] | 0.0;
    d.arrayFreeKB = un["array_free_kb"] | 0.0;
    d.unraidOk = now;
  }
  if (dk["up"]) {
    d.nCtr = 0;
    for (JsonObjectConst c : dk["containers"].as<JsonArrayConst>()) {  // sorted by name
      if (d.nCtr >= MAX_CTR) break;
      Container& x = d.ctr[d.nCtr++];
      strlcpy(x.name, c["name"] | "?", sizeof x.name);
      strlcpy(x.status, c["status"] | "?", sizeof x.status);
      upText(x.uptime, sizeof x.uptime, c["up_s"].isNull() ? -1 : c["up_s"].as<long>());
      x.cpu = c["cpu"] | 0.0f;
      x.memMB = c["mem_mb"] | 0.0f;
    }
    d.dockerOk = now;
  }
}

// Five pings to the router: false if the ping couldn't run (then nothing is known).
static bool pingRouter(int& got, uint32_t& worst) {
  struct R { int got = 0; uint32_t worst = 0; SemaphoreHandle_t done = xSemaphoreCreateBinary(); } r;
  if (!r.done) return false;
  esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
  cfg.target_addr.type = IPADDR_TYPE_V4;
  cfg.target_addr.u_addr.ip4.addr = uint32_t(WiFi.gatewayIP());
  cfg.count = 5;
  cfg.interval_ms = 200;
  cfg.timeout_ms = 1000;
  esp_ping_callbacks_t cbs = {};
  cbs.cb_args = &r;
  cbs.on_ping_success = [](esp_ping_handle_t h, void* a) {
    uint32_t ms = 0;
    esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &ms, sizeof ms);
    R& r = *(R*)a;
    r.got++;
    r.worst = std::max(r.worst, ms);
  };
  cbs.on_ping_end = [](esp_ping_handle_t, void* a) { xSemaphoreGive(((R*)a)->done); };
  esp_ping_handle_t h;
  const bool ran = esp_ping_new_session(&cfg, &cbs, &h) == ESP_OK;
  if (ran) {
    esp_ping_start(h);
    xSemaphoreTake(r.done, pdMS_TO_TICKS(10000));
    esp_ping_stop(h);
    esp_ping_delete_session(h);
  }
  vSemaphoreDelete(r.done);
  got = r.got;
  worst = r.worst;
  return ran;
}

// Wi-Fi reads connected, but the link has gone bad: serverpanel-da1c on 2026-12-17/18 had hours where every connection
// failed or crawled (pings 200-900 ms, ~1.5 KB/s) until a reboot, which also resets the ESP32-C6. After 2 min without
// a hub reply, ping the router once a minute: lost or slow replies mean this panel's link, so reboot; prompt replies
// mean the hub is away (a container update), so wait. No reboot in the first 30 min after boot, so a fault a reboot
// doesn't fix costs at most two an hour.
static void linkCheck() {
  static uint32_t checkedAt = 0;
  const uint32_t t = millis();
  if (!*HUB_URL || t - hubOkAt < 120000 || t - checkedAt < 60000) return;
  checkedAt = t;
  int got;
  uint32_t worst;
  if (!pingRouter(got, worst)) return;
  const bool bad = got < 4 || worst >= 300;
  logOut.printf("link: no hub reply for %lu s; router %d/5 pings, slowest %lu ms: %s\n", (t - hubOkAt) / 1000, got,
                (unsigned long)worst, !bad ? "the link is fine" : t < 1800000 ? "bad, but up under 30 min" : "bad, rebooting");
  if (bad && t >= 1800000) {
    sdLogFlush();  // the reason, on the card (the PSRAM log doesn't survive the reboot)
    ESP.restart();
  }
}

static void fetchTask(void*) {
  // Not on the stack: Data is ~10 KB, and on this 12 KB stack it left too little for an HTTP error's log line (all
  // three panels crashed when the hub restarted). PSRAM, since internal RAM is the scarce kind.
  Data& d = psNew<Data>();
  bool wasUp = false;
  for (;;) {
    uint32_t t0 = millis();
    bool up = WiFi.status() == WL_CONNECTED;
    if (up != wasUp) logOut.println(up ? "Wi-Fi up, IP " + WiFi.localIP().toString() + ", MAC " + WiFi.macAddress() : String("Wi-Fi down"));
    wasUp = up;
    if (up) {
      portENTER_CRITICAL(&mux); d = shared; portEXIT_CRITICAL(&mux);
      fetchStats(d);
      portENTER_CRITICAL(&mux); shared = d; portEXIT_CRITICAL(&mux);
      linkCheck();
    }
    fetchGen++;  // also without Wi-Fi, so the header's "Wi-Fi connecting..." shows promptly
    // Once NTP has synced, poll on even wall-clock seconds so side-by-side panels show the same sample.
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    // 10 s while nothing on screen shows the stats (the graphs' history is on the hub now).
    const int32_t period = statsFast ? 2000 : 10000;
    int32_t wait = tv.tv_sec > 1700000000 ? int32_t(period - (tv.tv_sec % (period / 1000)) * 1000 - tv.tv_usec / 1000)
                                          : period - int32_t(millis() - t0);
    vTaskDelay(pdMS_TO_TICKS(wait > 100 ? wait : 100));
  }
}

// ---------- display: double-buffered, LovyanGFX sprite draws straight into the back frame buffer ----------
esp_lcd_panel_handle_t panel;
void* fbs[2];
int back = 0;
LGFX_Sprite spr;

// EK79007 over 2 MIPI-DSI lanes. Settings from Waveshare's Arduino examples for this board
// (waveshareteam/ESP32-P4-WIFI6-Touch-LCD-7B, libraries/displays) and ESPHome's model entry.
constexpr int BL_PIN = 32;  // backlight PWM, inverted (low = bright)

static void initPanel() {
  esp_ldo_channel_handle_t ldo;  // LDO channel 3 powers the MIPI D-PHY at 2.5 V
  esp_ldo_channel_config_t ldoCfg = {};
  ldoCfg.chan_id = 3;
  ldoCfg.voltage_mv = 2500;
  logOut.printf("display: PSRAM %u KB free, heap %u KB free\n", ESP.getFreePsram() / 1024, ESP.getFreeHeap() / 1024);
  ESP_ERROR_CHECK(esp_ldo_acquire_channel(&ldoCfg, &ldo));
  logOut.println("display: LDO ok");

  pinMode(33, OUTPUT);  // panel reset: low 10 ms, then 20 ms before commands
  digitalWrite(33, LOW);
  delay(10);
  digitalWrite(33, HIGH);
  delay(20);

  esp_lcd_dsi_bus_config_t busCfg = {};
  busCfg.bus_id = 0;
  busCfg.num_data_lanes = 2;
  busCfg.phy_clk_src = (mipi_dsi_phy_pllref_clock_source_t)0;  // 0 = let IDF pick (differs on rev 3.x silicon)
  busCfg.lane_bit_rate_mbps = 1000;
  esp_lcd_dsi_bus_handle_t bus;
  ESP_ERROR_CHECK(esp_lcd_new_dsi_bus(&busCfg, &bus));
  logOut.println("display: DSI bus ok");

  esp_lcd_dbi_io_config_t dbiCfg = {};
  dbiCfg.virtual_channel = 0;
  dbiCfg.lcd_cmd_bits = 8;
  dbiCfg.lcd_param_bits = 8;
  esp_lcd_panel_io_handle_t io;
  ESP_ERROR_CHECK(esp_lcd_new_panel_io_dbi(bus, &dbiCfg, &io));

  esp_lcd_dpi_panel_config_t c = {};
  c.virtual_channel = 0;
  c.dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT;
  c.dpi_clock_freq_mhz = 52;
  c.pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565;
  c.num_fbs = 2;
  c.video_timing.h_size = W;
  c.video_timing.v_size = H;
  c.video_timing.hsync_pulse_width = 10; c.video_timing.hsync_back_porch = 160; c.video_timing.hsync_front_porch = 160;
  c.video_timing.vsync_pulse_width = 1;  c.video_timing.vsync_back_porch = 23;  c.video_timing.vsync_front_porch = 12;
  c.flags.use_dma2d = true;
  ESP_ERROR_CHECK(esp_lcd_new_panel_dpi(bus, &c, &panel));
  logOut.println("display: DPI panel ok");

  static const struct { uint8_t cmd, val; } vendor[] = {
      {0xB2, 0x10}, {0x80, 0x8B}, {0x81, 0x78}, {0x82, 0x84}, {0x83, 0x88}, {0x84, 0xA8}, {0x85, 0xE3}, {0x86, 0x88}};
  for (auto& v : vendor) ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, v.cmd, &v.val, 1));
  ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x11, nullptr, 0));  // sleep out
  delay(120);
  ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x29, nullptr, 0));  // display on
  ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
  ESP_ERROR_CHECK(esp_lcd_dpi_panel_get_frame_buffer(panel, 2, &fbs[0], &fbs[1]));
  logOut.println("display: panel on");

  spr.setColorDepth(lgfx::color_depth_t::rgb565_nonswapped);
  spr.setBuffer(fbs[back], W, H);
  ledcAttach(BL_PIN, 5000, 8);  // Waveshare's frequency for this backlight driver
  ledcOutputInvert(BL_PIN, true);
}

static bool isNight(const tm* t) {  // false until the clock syncs, or with night mode off
  if (!t || !settings.nightOn) return false;
  int h = t->tm_hour, from = settings.nightFrom, to = settings.nightTo;
  return from > to ? (h >= from || h < to) : (h >= from && h < to);
}

// ---------- settings persistence (NVS) ----------
Preferences prefs;

static void loadSettings() {
  prefs.begin("panel", false);
  // Load by length: a copy saved before newer fields were appended fills the start and the rest keep
  // their defaults.
  size_t n = prefs.isKey("settings") ? prefs.getBytesLength("settings") : 0;
  Settings saved = settings;
  if (n >= 1 && n <= sizeof saved && prefs.getBytes("settings", &saved, n) == n && saved.version == settings.version)
    settings = saved;
  // Saved before Function existed: "Launcher" used to be a start page (PAGE_COUNT). It's a Function now.
  if (n <= offsetof(Settings, function) && settings.startPage == 5) settings.function = FN_LAUNCHER;  // PAGE_COUNT then
  // Saved before the printer became its own app: a printer start page opens that app instead.
  if (settings.startPage == PAGE_PRINTER) { settings.startPage = PAGE_PC; if (settings.function == FN_STATS) settings.function = FN_PRINTER; }
  settings.startPage %= STATS_PAGES;
  settings.function %= FN_COUNT;
  settings.radarZoom %= N_RADAR_ZOOMS;
  settings.radarSpeed %= 3;
  for (uint8_t& t : settings.appTab) t %= 4;
  if (!settings.netPauseMin) settings.netPauseMin = 5;
  settings.radarZip[sizeof settings.radarZip - 1] = settings.radarPlace[sizeof settings.radarPlace - 1] = 0;
}

static void saveSettings() {
  prefs.putBytes("settings", &settings, sizeof settings);
  logOut.println("settings: saved");
}

static void present() {  // show the frame we just drew, draw the next one into the other buffer
  esp_lcd_panel_draw_bitmap(panel, 0, 0, W, H, fbs[back]);
  back ^= 1;
  spr.setBuffer(fbs[back], W, H);
}

// ---------- touch: GT911 over I2C, polled. Only taps matter, so no coordinates ----------
uint8_t gtAddr = 0;
bool touchOk = false;

static bool gtRead(uint16_t reg, uint8_t* buf, size_t n) {
  Wire.beginTransmission(gtAddr);
  Wire.write(reg >> 8);
  Wire.write(reg & 0xFF);
  if (Wire.endTransmission(false) != 0) return false;  // repeated start into the read
  if (Wire.requestFrom(gtAddr, n) != n) return false;
  for (size_t i = 0; i < n; i++) buf[i] = Wire.read();
  return true;
}
static bool gtWrite(uint16_t reg, uint8_t v) {
  Wire.beginTransmission(gtAddr);
  Wire.write(reg >> 8);
  Wire.write(reg & 0xFF);
  Wire.write(v);
  return Wire.endTransmission() == 0;
}

// SDA 7, SCL 8, 400 kHz (the GT911's fast mode: each 20 ms poll takes a quarter of the bus time it did at
// Waveshare's 100 kHz; go back to 100000 if touches start dropping). RST/INT aren't wired to the P4, so just give
// the GT911 time to boot (Waveshare's Arduino examples do the same) and probe both addresses.
static void resetTouch() {
  Wire.begin(7, 8, 400000);
  Wire.setTimeOut(20);
  delay(200);
}

static void logTouchInfo() {  // diagnostic: identity and config; a GT911 with an empty config never scans
  uint8_t id[11] = {}, cfg[7] = {};
  bool idOk = gtRead(0x8140, id, 10), cfgOk = gtRead(0x8047, cfg, 7);
  logOut.printf("touch: id %s \"%.4s\" fw 0x%02X%02X sensor %ux%u\n", idOk ? "ok" : "FAILED", id, id[5], id[4],
                id[6] | id[7] << 8, id[8] | id[9] << 8);
  logOut.printf("touch: config %s version 0x%02X output %ux%u max touches %u\n", cfgOk ? "ok" : "FAILED", cfg[0],
                cfg[1] | cfg[2] << 8, cfg[3] | cfg[4] << 8, cfg[5] & 0x0F);
}

// Found = its product ID register (0x8140) reads back "911". No more false positives from a bare ACK.
static bool startTouch() {
  touchOk = false;
  for (uint8_t a : {0x5D, 0x14}) {
    gtAddr = a;
    uint8_t id[5] = {};
    bool ok = gtRead(0x8140, id, 4);
    logOut.printf("touch: product ID at 0x%02X: %s \"%s\"\n", a, ok ? "read" : "failed", id);
    if (ok && !memcmp(id, "911", 3)) { touchOk = true; break; }
  }
  logOut.printf("touch: GT911 %s\n", touchOk ? (gtAddr == 0x5D ? "at 0x5D" : "at 0x14") : "not found, retrying every 30 s");
  if (touchOk) logTouchInfo();
  return touchOk;
}

// Gestures. The GT911 reports the finger's position every scan while it's down, but now and then reports
// "no touch" mid-press; treating those as lifts turned one tap into several. So a gesture only ends once
// no touch has been seen for 80 ms, and is then classed as a tap (barely moved) or a swipe (mostly sideways).
enum Gesture { GEST_NONE, GEST_TAP, GEST_SWIPE_LEFT, GEST_SWIPE_RIGHT, GEST_SWIPE_UP, GEST_DRAG };  // DRAG: neither

static bool down = false;  // a finger is on the panel (the Speed tab holds its scroll redraws meanwhile)
static Gesture readGesture(int& x, int& y, int& ex) {  // x, y: where it started; ex: where it ended
  static int sx, sy, lx, ly;
  static uint32_t t0, lastSeen, retryAt = 3000;
  if (!touchOk) {
    if (millis() < retryAt) return GEST_NONE;
    retryAt = millis() + 30000;  // slow: each failed attempt logs I2C errors
    if (!startTouch()) return GEST_NONE;
  }
  // Status register 0x814E: bit 7 = new report, low nibble = touch count; first point's x/y at 0x8150.
  uint8_t st, pt[4];
  bool touching = false;
  if (gtRead(0x814E, &st, 1) && (st & 0x80)) {
    touching = (st & 0x0F) > 0 && gtRead(0x8150, pt, 4);
    gtWrite(0x814E, 0);
  }
  uint32_t now = millis();
  if (touching) {
    int px = pt[0] | pt[1] << 8, py = pt[2] | pt[3] << 8;
    if (TOUCH_FLIP_X) px = W - 1 - px;
    if (TOUCH_FLIP_Y) py = H - 1 - py;
    if (!down) { down = true; sx = px; sy = py; t0 = now; }
    lx = px; ly = py; lastSeen = now;
    return GEST_NONE;
  }
  if (!down || now - lastSeen < 80) return GEST_NONE;  // still pressed, or never was
  down = false;
  int dx = lx - sx, dy = ly - sy;
  Gesture g = abs(dx) >= 80 && abs(dx) > 2 * abs(dy) ? (dx < 0 ? GEST_SWIPE_LEFT : GEST_SWIPE_RIGHT)
            : dy <= -80 && -dy > 2 * abs(dx)         ? GEST_SWIPE_UP
            : abs(dx) < 30 && abs(dy) < 30           ? GEST_TAP
                                                     : GEST_DRAG;  // only a slider takes these
  logOut.printf("touch: %d,%d -> %d,%d in %u ms: %s\n", sx, sy, lx, ly, unsigned(lastSeen - t0),
                g == GEST_TAP ? "tap" : g == GEST_SWIPE_LEFT ? "swipe left" : g == GEST_SWIPE_RIGHT ? "swipe right" : g == GEST_SWIPE_UP ? "swipe up" : "drag");
  x = sx; y = sy; ex = lx;
  return g;
}

// ---------- microSD card (docs/SDCARD.md) ----------
// A first probe: mount the card and log what's there. The P4 variant's defaults: slot 0 on its IO_MUX pins, powered
// by on-chip LDO 4. The Wi-Fi co-processor uses the same SD host on slot 1, so this runs after Wi-Fi has started.
// 40 MHz like the Wi-Fi slot: the two slots share the host's clock divider, which the driver switches on every change of
// slot, and at 20 MHz the card timed out under Wi-Fi traffic (sdmmc "handle_idle_state_events unhandled: 00000100",
// then every write failing until a reboot). At 40 MHz nothing switches; writes run at ~6 MB/s.
static void sdProbe() {
  uint32_t t0 = millis();
  // Up to 12 files open: the 7 extra fonts stay open, and the rest of the plan (logs, caches) will want a few.
  if (!SD_MMC.begin("/sdcard", false, false, SDMMC_FREQ_HIGHSPEED, 12)) { logOut.printf("sd: no card, or it didn't mount (%u ms)\n", unsigned(millis() - t0)); return; }
  const uint8_t type = SD_MMC.cardType();
  struct Peek : fs::SDMMCFS {  // the card's real clock: SD_MMC keeps the card handle to itself
    static int khz() { return static_cast<Peek&>(SD_MMC)._card->real_freq_khz; }
  };
  logOut.printf("sd: %s card, %llu MB, %llu MB used, %d kHz, mounted in %u ms\n",
                type == CARD_MMC ? "MMC" : type == CARD_SD ? "SD" : type == CARD_SDHC ? "SDHC/SDXC" : "unknown",
                SD_MMC.cardSize() >> 20, SD_MMC.usedBytes() >> 20, Peek::khz(), unsigned(millis() - t0));
  File root = SD_MMC.open("/");
  int n = 0;
  for (File f = root.openNextFile(); f && n < 12; f = root.openNextFile(), n++)
    logOut.printf("sd:   %s%s  %u bytes\n", f.name(), f.isDirectory() ? "/" : "", unsigned(f.size()));
  if (!n) logOut.println("sd:   (empty)");
  uiSetCardDir("/sdcard");
}

// The extra fonts (Japanese and accents, tools/mkfonts.py sd) load after the first frame is on screen: reading their
// glyph tables takes up to 3 s on a slow card. Until then those characters draw as boxes. In loop(), not a task,
// since they swap the fonts the drawing uses.
static void sdFonts() {
  static bool done = false;
  if (done || !sdReady()) return;
  done = true;
  const uint32_t t0 = millis();
  const int fonts = uiLoadExtraFonts("/sdcard/fonts");
  logOut.printf("sd: %d of 7 extra fonts loaded in %u ms\n", fonts, unsigned(millis() - t0));
  logOut.printf("sd: RAM free %u KB, lowest %u KB\n", ESP.getFreeHeap() / 1024, ESP.getMinFreeHeap() / 1024);
}

// Files onto the card over Wi-Fi (tools/sd_upload.py), for panels without a card reader nearby. Digest auth as user
// "panel" with the OTA password. A file comes in pieces of up to 1 MB: POST /sd?offset=N&total=T, a multipart upload
// whose file name is the path on the card. Each piece lands in PSRAM and goes onto the card once it's all here, while
// the sender waits for the reply: writing to panel B's (slower) card while Wi-Fi traffic streamed in wedged the link
// to the Wi-Fi chip, which shares the card's SD host, until a reboot. Pieces append to <path>.part, renamed after the
// last, so a broken upload never leaves half a file. DELETE /sd?path= removes a file. Runs in loop(): the screen holds
// still meanwhile. A file that's open (a loaded font) can't be replaced: POST /reboot afterwards.
static const size_t SD_PIECE = 1 << 20;
static uint32_t sdUploadMs = 0;  // last piece: the camera, radar and Spotify stay off for a while after
static WebServer sdWeb(80);
static bool sdWebAuth() {
  if (sdWeb.authenticate("panel", OTA_PASSWORD)) return true;
  sdWeb.requestAuthentication(DIGEST_AUTH, "ServerPanel");
  return false;
}
static bool sdPathOk(const String& p) { return p.startsWith("/") && p.indexOf("..") < 0; }  // stays on the card
static bool sdWebCard() {  // answers 503 when no card mounted at boot
  if (SD_MMC.cardType() != CARD_NONE) return true;
  sdWeb.send(503, "text/plain", "no SD card (insert one and reboot)\n");
  return false;
}
static void sdWebBegin() {
  static uint8_t* buf = (uint8_t*)heap_caps_malloc(SD_PIECE, MALLOC_CAP_SPIRAM);
  static size_t len = 0;
  static String target, error;
  sdWeb.on("/sd", HTTP_GET, [] {  // list a folder (name<TAB>size per line), or download a file (logs, core dumps)
    if (!sdWebAuth() || !sdWebCard()) return;
    const String path = sdWeb.hasArg("path") ? sdWeb.arg("path") : "/";
    File dir;
    if (!sdPathOk(path) || !(dir = SD_MMC.open(path))) { sdWeb.send(404, "text/plain", "no such file or folder\n"); return; }
    if (!dir.isDirectory()) {
      // Non-blocking sends, feeding loop()'s watchdog while the socket is full: streamFile (and NetworkClient::write,
      // up to 10 s per call on a stalled link) blocked loop(), and over a slow link (2026-12-18: 1.5 KB/s) a 63 KB log
      // held it past the 5 s watchdog and rebooted the panel. The screen still waits for the download; 15 s without
      // progress ends it.
      sdWeb.setContentLength(dir.size());
      sdWeb.send(200, "application/octet-stream", "");
      const int fd = sdWeb.client().fd();
      uint32_t moved = millis();
      for (size_t n; fd >= 0 && (n = dir.read(buf, 2048)) > 0;) {
        for (size_t sent = 0; sent < n;) {
          feedLoopWDT();
          const int r = send(fd, buf + sent, n - sent, MSG_DONTWAIT);
          if (r > 0) { sent += r; moved = millis(); continue; }
          if ((r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) || millis() - moved > 15000) return;
          delay(5);  // the socket is full: let the link drain (and the idle task run)
        }
      }
      return;
    }
    String out;
    for (File f = dir.openNextFile(); f; f = dir.openNextFile())
      out += String(f.name()) + (f.isDirectory() ? "/" : "") + "\t" + f.size() + "\n";
    sdWeb.send(200, "text/plain", out);
  });
  sdWeb.on("/sd", HTTP_POST, [] {
    if (!sdWebAuth() || !sdWebCard()) return;
    if (error.length()) sdWeb.send(400, "text/plain", error + "\n");
    else sdWeb.send(200, "text/plain", "ok " + target + "\n");
  }, [] {
    HTTPUpload& u = sdWeb.upload();
    if (u.status == UPLOAD_FILE_START) {
      error = "";
      len = 0;
      target = u.filename;
      if (!sdWeb.authenticate("panel", OTA_PASSWORD)) {  // the body arrives before the handler checks
        // Hang up rather than read the rest: the server runs in loop(), so a stranger streaming a body would hold the
        // screen and touch for as long as they kept sending.
        error = "unauthorized";
        sdWeb.client().stop();
        return;
      }
      if (SD_MMC.cardType() == CARD_NONE) error = "no SD card";  // nothing is buffered; sdWebCard answers
      else if (!sdPathOk(target)) error = "bad path " + target;
      else if (!buf) error = "no PSRAM for the buffer";
      else {
        // Other streams off for the upload: their traffic queues in internal RAM too (loop() keeps them off for a
        // while after each piece, see sdUploadMs).
        printerCamStop();
        radarStop();
        spotifyStop();
      }
    } else if (u.status == UPLOAD_FILE_WRITE && !error.length()) {
      if (len + u.currentSize > SD_PIECE) { error = "piece over 1 MB"; return; }
      memcpy(buf + len, u.buf, u.currentSize);
      len += u.currentSize;
    } else if (u.status == UPLOAD_FILE_ABORTED) {
      error = "aborted";
    } else if (u.status == UPLOAD_FILE_END && !error.length()) {
      sdUploadMs = millis();
      const size_t offset = sdWeb.arg("offset").toInt(), total = sdWeb.arg("total").toInt();
      const String partName = target + ".part";
      if (!offset)
        for (int i = target.indexOf('/', 1); i > 0; i = target.indexOf('/', i + 1)) SD_MMC.mkdir(target.substring(0, i));
      File part = SD_MMC.open(partName, offset ? FILE_APPEND : FILE_WRITE);
      if (!part) { error = "can't write " + target; return; }
      if (part.size() != offset) error = "out of order: have " + String(unsigned(part.size())) + " bytes";
      else if (part.write(buf, len) != len) error = "card full or failed";
      part.close();
      if (error.length()) { SD_MMC.remove(partName); return; }
      if (offset + len < total) return;  // more pieces to come
      if (SD_MMC.exists(target) && !SD_MMC.remove(target)) error = "in use, reboot first: " + target;
      else if (!SD_MMC.rename(partName, target)) error = "rename failed";
      logOut.printf("sd: %s %s, %u bytes\n", error.length() ? error.c_str() : "got", target.c_str(), unsigned(total));
    }
  });
  sdWeb.on("/sd", HTTP_DELETE, [] {
    if (!sdWebAuth() || !sdWebCard()) return;
    const String path = sdWeb.arg("path");
    const bool ok = sdPathOk(path) && SD_MMC.remove(path);
    sdWeb.send(ok ? 200 : 404, "text/plain", ok ? "removed\n" : "can't remove\n");
  });
  sdWeb.on("/reboot", HTTP_POST, [] {
    if (!sdWebAuth()) return;
    sdWeb.send(200, "text/plain", "rebooting\n");
    delay(200);
    ESP.restart();
  });
  sdWeb.begin();
}

// The log (sdcard.h), flushed to the card once a minute, and a crash's core dump: not while a camera, radar or Spotify
// stream is open, since writing during a big download wedged panel B's Wi-Fi link.
static void cardChores(long minute) {
  if (minute < 0 || !sdReady()) return;
  if (printerCamOpen() || radarOpen() || spotifyOpen() || (sdUploadMs && millis() - sdUploadMs < 10000)) return;
  sdCrashSave();  // once, now the clock can date it
  static long loggedAt = 0;
  if (minute != loggedAt) { loggedAt = minute; sdLogFlush(); }
}

// ---------- main ----------
void setup() {
  Serial.begin(115200);
  delay(300);
  logOut.printf("boot: reset reason %d (1 power-on, 3 software, 4 crash, 6/7 watchdog, 9 brownout)\n", esp_reset_reason());
  loadSettings();
  uiHome();
  resetTouch();  // before the display starts
  initPanel();
  delay(300);
  startTouch();
  WiFi.persistent(false);  // no flash writes: flash ops stall PSRAM cache and glitch the panel
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  sdProbe();
  // OTA updates over Wi-Fi (platformio.ini [ota]); loop() starts them on the first connection, advertised over mDNS as
  // serverpanel-<last 4 hex of the Wi-Fi MAC> (tools/panels.py finds and flashes panels by it). The transfer runs inside
  // loop(), so the screen stays dark (backlight off, see onStart) until the board reboots into the new firmware.
  ArduinoOTA.setPassword(OTA_PASSWORD);
  // Flash writes stall the PSRAM the panel scans out of, so the screen flickers (teal) during an update: go dark
  // instead. loop() sets the backlight again on its next frame if the update fails; on success the board reboots.
  ArduinoOTA.onStart([] { ledcWrite(BL_PIN, 0); logOut.println("OTA: update starting"); });
  ArduinoOTA.onProgress([](unsigned, unsigned) { feedLoopWDT(); });  // an update runs inside loop() for ~1 min
  ArduinoOTA.onEnd([] { logOut.println("OTA: done, rebooting"); });
  ArduinoOTA.onError([](ota_error_t e) { logOut.printf("OTA: error %d\n", e); });
  configTzTime(TZ_INFO, "pool.ntp.org", "time.nist.gov");
  servicesBegin();
  printerBegin();
  radarBegin();
  spotifyBegin();
  xTaskCreatePinnedToCore(fetchTask, "fetch", 8192,  // peak ~2.6 KB
                           nullptr, 1, nullptr, 0);
  // loop() under the 5 s task watchdog: a hang (panel B froze once, 2026-12-12, and its log was lost) becomes a crash
  // with a core dump of where it was stuck, and a reboot, instead of a frozen screen.
  enableLoopWDT();
}

// The local time, or nullptr until NTP has set the clock. Not getLocalTime(&t, 0): with no wait it gives up without
// reading the clock whenever millis() ticks inside it, which blanked the clock for a frame now and then.
static const tm* localNow(tm& t) {
  const time_t now = time(nullptr);
  localtime_r(&now, &t);
  return t.tm_year > 2016 - 1900 ? &t : nullptr;
}

static char otaHost[24] = "";  // serverpanel-xxxx: set when OTA starts (mDNS), shown on About

void loop() {
  static uint32_t lastTick = 0, lastFlip = 0, lastTouch = 0, saveAt = 0;
  static bool asleep = false;
  static Data& d = psNew<Data>();  // ~10 KB: not on the loop task's stack, and PSRAM

  static bool otaUp = false;
  if (WiFi.status() == WL_CONNECTED) {  // OTA needs the network: start it on the first connection
    if (!otaUp) {
      // a name of its own: with one shared name the panels' mDNS answers collided
      uint8_t mac[6];
      WiFi.macAddress(mac);
      snprintf(otaHost, sizeof otaHost, "%s-%02x%02x", OTA_HOST, mac[4], mac[5]);
      ArduinoOTA.setHostname(otaHost);
      ArduinoOTA.begin();
      MDNS.addServiceTxt("arduino", "tcp", "build", __DATE__ " " __TIME__);  // which firmware it runs, for tools/panels.py
      sdWebBegin();
      otaUp = true;
      logOut.printf("OTA: ready at %s.local (%s)\n", otaHost, WiFi.localIP().toString().c_str());
    }
    ArduinoOTA.handle();
    sdWeb.handleClient();
  }
  // The library's own reconnect gave up when the Wi-Fi dropped twice in 4 minutes (2026-12-13, 21:46 and 21:50: all
  // three panels stayed offline all night). After 30 s down, start over every 30 s; after 10 min, reboot, which also
  // resets the link to the ESP32-C6.
  static uint32_t downSince = 0, retryAt = 0;
  if (WiFi.status() == WL_CONNECTED) downSince = 0;
  else {
    const uint32_t t = millis();
    if (!downSince) downSince = retryAt = t;
    if (t - downSince > 600000) { logOut.println("Wi-Fi: down 10 min, rebooting"); sdLogFlush(); ESP.restart(); }
    if (t - retryAt > 30000) {
      retryAt = t;
      logOut.println("Wi-Fi: reconnecting");
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
  }

  int tx, ty, ex;
  Gesture g = readGesture(tx, ty, ex);  // polled every 20 ms so touch feels instant; the screen redraws once a second
  bool tap = g != GEST_NONE;
  uint32_t now = millis();
  if (tap) {
    lastTouch = lastFlip = now;
    if (asleep) { asleep = false; uiHome(); }  // waking only wakes, onto the panel's Function
    else if (g == GEST_TAP) {
      uiTap(tx, ty);
      if (int p = uiTakeNetPause(); p >= 0) servicesPause(p);
    }
    else if (g == GEST_SWIPE_UP) uiShowLauncher();
    else if (uiDrag(tx, ty, ex)) {}  // a sideways drag from a slider sets it, rather than changing page
    else if (g != GEST_DRAG) uiSwipe(g == GEST_SWIPE_LEFT ? 1 : -1);  // swipe left = next page, like a phone
    uint8_t cmd;
    int arg;
    if (uiTakeSpotify(cmd, arg)) spotifyCommand(cmd, arg);
  }
  // Save settings 3 s after the last change, so tapping + a few times is one flash write, not several.
  if (uiTakeSettingsChanged()) saveAt = now + 3000;
  if (saveAt && int32_t(now - saveAt) >= 0) { saveAt = 0; saveSettings(); }
  if (uiTakeRestart()) { saveSettings(); logOut.println("restarting (requested from settings)"); delay(100); ESP.restart(); }

  // tick: once per wall-clock second (once NTP has synced, so panels change together) for history and page rotation.
  static time_t lastSec = 0;
  time_t sec = time(nullptr);
  bool tick = sec > 1700000000 ? sec != lastSec : now - lastTick >= 1000;
  servicesWant(uiJellyfinWanted(), uiNetworkWanted(), uiNetDevicesWanted(), asleep ? -1 : uiNetSpeedWin(),
               asleep ? -1 : uiNetQueryWin());
  static bool histNew = false;  // new graph history: redraw
  statsGroup = asleep ? -1 : uiStatsGroup();
  statsWin = uiStatsWindow();
  statsFast = !asleep;
  statsPrints = !asleep && uiPrintsWanted();
  if (feedReady) {  // graph history from the hub (fetch task): only if it's still the window on screen
    const HistFeed& f = *histFeed;
    if (!strcmp(f.win, uiStatsWindow()))
      for (int i = 0; i < f.count; i++) uiHistFeed(f.group, f.key[i], f.avg[i], f.peak[i], f.n, f.full);
    feedReady = false;
    histNew = true;
  }
  bool posterNew = servicesPump();  // a Jellyfin poster arrived (Home shows the first stream's too)
  // The radar and Spotify each need a TLS connection (~35 KB of internal RAM), and the camera's frames (from the hub
  // now, plain HTTP) stream ~60 KB/s into the same internal-RAM receive buffers; three at once ran the RAM out and wedged the link to the Wi-Fi co-processor until a reboot. So they take
  // turns: opening one stops the others at once (no 30 s linger), and it only connects once they have closed.
  const bool idle = !asleep && !(sdUploadMs && now - sdUploadMs < 10000);  // and none mid-upload to the card
  const bool camOn = uiCamWanted() && idle, radarOn = uiRadarWanted() && idle, spotOn = uiSpotifyWanted() && idle;
  if (radarOn || spotOn) printerCamStop();
  if (camOn || spotOn) radarStop();
  if (camOn || radarOn) spotifyStop();
  printerCamWant(camOn && !radarOpen() && !spotifyOpen());
  printerSnapAllow(!radarOn && !spotOn && !radarOpen() && !spotifyOpen() && !(sdUploadMs && now - sdUploadMs < 10000));
  bool camNew = printerCamPump();  // printer camera: a new frame while it's on screen
  spotifyWant(spotOn && !printerCamOpen() && !radarOpen());
  spotifyBrowse(uiSpotifyLibraryOpen(), uiSpotifyDevicesOpen());
  bool spotNew = spotifyPump();  // Spotify: new state or album art, and the progress bar once a second
  radarWant(radarOn && !printerCamOpen() && !spotifyOpen(), settings.radarLat, settings.radarLon,
            RADAR_ZOOMS[settings.radarZoom]);
  if (const char* zip = uiTakeRadarZip()) radarLookup(zip);
  bool radarNew = radarPump();  // weather radar: the loop's next frame, or a ZIP lookup's answer

  // Redraw only when something on screen may have changed: new data, a camera frame, the minute, a touch. Those
  // that aren't a touch share a ~1/s budget, so a camera frame and a data round in the same second are one frame.
  // Each redraw writes ~1.2 MB into the PSRAM the display scans out of, so skipped ones matter.
  static uint32_t seenFetch = 0, lastDraw = 0, followAt = 0;
  static time_t seenMin = 0;
  static bool pending = true;
  uint32_t fetched = fetchGen;
  time_t minute = sec / 60;
  pending |= histNew || camNew || radarNew || spotNew || fetched != seenFetch || minute != seenMin;
  seenFetch = fetched; seenMin = minute; histNew = false;
  if (tap) followAt = now + 200;  // a tapped key is highlighted until the next frame: draw again to clear it
  bool follow = followAt && int32_t(now - followAt) >= 0;
  // The Speed tab's chart scrolls smoothly: 5 frames a second while it shows (it moves ~3 px a second). A frame takes
  // ~70 ms, longer than the 80 ms gap that ends a gesture, so none while a finger is down.
  const bool scroll = uiNetSpeedWin() == 0 && !asleep && !down && now - lastDraw >= 200;
  bool draw = tap || posterNew || follow || scroll || (pending && now - lastDraw >= 900);
  if (!draw && !tick) { delay(20); return; }

  portENTER_CRITICAL(&mux); d = shared; portEXIT_CRITICAL(&mux);
  servicesRead(d.jf, d.net);
  {  // the 5-minute chart slides toward its next point: the hub reads every 5 s and the panel fetches 1.5 s after,
     // both timed by the hub's clock
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    const double t = tv.tv_sec + tv.tv_usec / 1e6 + d.net.liveSkew - d.net.liveEnd - 1.5;  // by the hub's clock
    d.net.livePhase = d.net.liveEnd && d.net.liveStep == 5 ? std::min(1.0, std::max(0.0, t / 5)) : 0;
  }
  {  // a print finishing or failing wakes the screen onto the printer (setting), but not at night
    static char prev[sizeof d.pr.state] = "";
    const bool ended = *prev && strcmp(prev, d.pr.state) && (!strcmp(d.pr.state, "FINISH") || !strcmp(d.pr.state, "FAILED"));
    snprintf(prev, sizeof prev, "%s", d.pr.state);
    struct tm t;
    if (ended && settings.printWake && !isNight(localNow(t))) {
      logOut.printf("printer: print %s, waking the screen\n", d.pr.state);
      lastTouch = lastFlip = now;
      asleep = false;
      uiShowApp(FN_PRINTER);
      draw = true;
    }
  }
  auto fresh = [&](uint32_t t, uint32_t maxAge) { return t && now - t < maxAge; };
  Status s{fresh(d.pcOk, 15000), fresh(d.nasOk, 15000), fresh(d.unraidOk, 90000), fresh(d.dockerOk, 45000),
           WiFi.status() == WL_CONNECTED, d.jf.known, d.net.piKnown, d.net.routerKnown, fresh(d.printerOk, 25000), printerCamUp(), radarUp(),
           spotifyUp()};

  if (tick) {
    // Internal RAM is the scarce kind (TLS, the Wi-Fi co-processor link): log each new low, to see what caused it.
    static uint32_t lowLogged = UINT32_MAX;
    uint32_t low = ESP.getMinFreeHeap();
    if (low + 2048 < lowLogged) {
      lowLogged = low;
      logOut.printf("RAM: new low %u KB (free now %u KB)\n", unsigned(low / 1024), unsigned(ESP.getFreeHeap() / 1024));
    }
    static uint32_t stacksAt = 0;  // every 10 min: each task's least free stack, to size them
    if (now - stacksAt >= 600000) {
      stacksAt = now;
      char line[160];
      int n = snprintf(line, sizeof line, "stacks free:");
      for (const char* name : {"loopTask", "fetch", "printer-cam", "radar", "services", "spotify"})
        if (TaskHandle_t h = xTaskGetHandle(name))
          n += snprintf(line + n, sizeof line - n, " %s %u", name, unsigned(uxTaskGetStackHighWaterMark(h)));
      logOut.println(line);
    }
    lastTick = now;
    lastSec = sec;
    cardChores(sec > 1700000000 ? long(sec / 60) : -1);
    if (settings.rotateSec && now - lastFlip >= settings.rotateSec * 1000UL) { uiNextPage(); lastFlip = now; draw = true; }
  }

  if (settings.sleepMin && now - lastTouch >= settings.sleepMin * 60000UL) {
    static int photoMin = -1;  // the minute the photo on screen went up
    if (!asleep) { asleep = true; photoMin = -1; ledcWrite(BL_PIN, 0); logOut.println("screen: sleeping"); }
    // The photo frame: with photos on the card, a new one each minute (with the time) instead of a dark screen.
    // Night hours stay dark.
    struct tm t;
    const tm* clock = localNow(t);
    if (isNight(clock)) {
      if (photoMin != -2) { photoMin = -2; ledcWrite(BL_PIN, 0); }
    } else if (const int m = clock ? clock->tm_min : int(now / 60000); m != photoMin) {
      photoMin = m;
      if (settings.photoFrame && uiPhoto(clock)) { present(); ledcWrite(BL_PIN, settings.brightness); }
      else ledcWrite(BL_PIN, 0);
    }
    return;
  }
  if (!draw) return;
  lastDraw = now;
  pending = false;
  if (follow) followAt = 0;

  struct tm t;
  const tm* clock = localNow(t);
  bool night = isNight(clock);
  ledcWrite(BL_PIN, night ? settings.nightBright : settings.brightness);

  SysInfo sys{};
  sys.rssi = s.wifi ? WiFi.RSSI() : 0;
  snprintf(sys.ip, sizeof sys.ip, "%s", WiFi.localIP().toString().c_str());
  snprintf(sys.host, sizeof sys.host, "%s", otaHost);
  snprintf(sys.mac, sizeof sys.mac, "%s", WiFi.macAddress().c_str());
  sys.uptimeS = now / 1000;
  sys.heapKB = ESP.getFreeHeap() / 1024;
  sys.psramKB = ESP.getFreePsram() / 1024;
  const uint32_t oks[5] = {d.pcOk, d.nasOk, d.unraidOk, d.dockerOk, d.printerOk};
  for (int i = 0; i < 5; i++)  // the fetch task can stamp a reply just after `now` was read: count that as 0 s
    sys.ageS[i] = !oks[i] ? UINT32_MAX : int32_t(now - oks[i]) > 0 ? (now - oks[i]) / 1000 : 0;
  uiDraw(d, s, clock, night, sys);
  present();
  sdFonts();
}
