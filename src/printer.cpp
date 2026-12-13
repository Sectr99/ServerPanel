// The Bambu printer's camera, restreamed by the hub (1280x720 JPEGs, about 1/s), and the timelapse. A task of its own
// fetches frames only while the camera is on screen (or a timelapse frame is due). The printer's status comes from
// the hub too (main.cpp).
#include "printer.h"
#include "config.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include "sdcard.h"
#include <esp_mac.h>

// ---------- timelapse ----------
// One panel (TIMELAPSE_MAC in config.h; several would fight over the printer's camera) saves a camera frame per layer
// to /sdcard/timelapse/<start> <name>/<layer>.jpg; docs/SDCARD.md has the ffmpeg line that makes the video.
// ponytail: a print already running at boot is dated from the boot.
static volatile bool lapse = false;                 // this panel records the timelapse
static volatile bool snapWant = false;       // the camera task should grab a frame for snapPath
static volatile bool snapAllowed = false;    // main.cpp: no radar or Spotify connection, no upload (printerSnapAllow)
static char snapPath[112];
static time_t jobStart = 0;
static int jobLayer = 0;
static char jobDir[96];

void printerState(const Printer& cur) {
  if (!lapse) return;
  const bool busy = !strcmp(cur.state, "RUNNING") || !strcmp(cur.state, "PAUSE") || !strcmp(cur.state, "PREPARE");
  const time_t now = time(nullptr);
  if (busy && !jobStart && now > 1700000000) {
    jobStart = now;
    logOut.println("printer: print started, recording a timelapse");
    jobLayer = 0;
    char name[48];
    snprintf(name, sizeof name, "%s", cur.name);
    for (char* c = name; *c; c++) if (strchr("/\\:*?\"<>|", *c)) *c = '_';
    tm lt;
    localtime_r(&now, &lt);
    char when[24];
    strftime(when, sizeof when, "%Y-%m-%d_%H%M", &lt);
    snprintf(jobDir, sizeof jobDir, "/sdcard/timelapse/%s %s", when, name);
  }
  if (jobStart && !strcmp(cur.state, "RUNNING") && cur.layer > jobLayer && !snapWant) {
    jobLayer = cur.layer;
    snprintf(snapPath, sizeof snapPath, "%s/%05d.jpg", jobDir, cur.layer);
    snapWant = true;
  }
  if (!busy && jobStart) {
    logOut.printf("printer: print %s, timelapse done\n", cur.state);
    jobStart = 0;
  }
}

// ---------- camera ----------
// Frames come from the hub (/api/v1/printer/camera), which keeps the printer's one stream for every panel (the printer
// serves only two at once). The task long-polls it for each newer frame over a kept plain-HTTP connection, and decodes
// it here, on core 0, so loop() only copies and scales the finished picture.
static constexpr size_t JPG_MAX = 256 * 1024;  // frames run 45-65 KB
static LGFX_Sprite camPic;                      // the latest frame, decoded at half size; guarded by camLock
static bool camFresh = false;
static SemaphoreHandle_t camLock;
static volatile uint32_t camWantMs = 0, camLastMs = 0;
static volatile bool camOpen = false;  // fetching frames (set by camTask only)
static WiFiClient camNet;
static HTTPClient camHttp;
static uint32_t camSeq = 0;  // the hub's number for the last frame we have

static void camClose() { camNet.stop(); camOpen = false; }

// A grabbed timelapse frame, written once the camera has closed (never while frames come in).
static uint8_t* snap = nullptr;
static size_t snapLen = 0;
static char snapSaving[112];
static void snapWrite() {
  if (!snapLen || camOpen || !snapAllowed) return;
  if (!sdSaveFile(snapSaving, snap, snapLen)) logOut.printf("printer: couldn't save %s\n", snapSaving + 7);
  snapLen = 0;
}

// The next frame from the hub into jpg: its length, 0 if none came within the hub's 2 s wait, -1 on an error (the
// HTTP code, negative for no connection, goes in code).
static int fetchFrame(uint8_t* jpg, int& code) {
  camHttp.setReuse(true);
  camHttp.setConnectTimeout(800);
  camHttp.setTimeout(4000);  // the hub holds the request up to 2 s for a new frame
  if (!camHttp.begin(camNet, String(HUB_URL) + "/api/v1/printer/camera?after=" + camSeq)) return code = -1, -1;
  camHttp.addHeader("Authorization", "Bearer " HUB_TOKEN);
  static const char* hdrs[] = {"X-Frame"};
  camHttp.collectHeaders(hdrs, 1);
  code = camHttp.GET();
  int n = code == 204 ? 0 : -1;
  if (code == 200) {
    const int len = camHttp.getSize();
    WiFiClient* st = camHttp.getStreamPtr();
    int got = 0;
    for (uint32_t t = millis(); len > 4 && len <= int(JPG_MAX) && got < len && millis() - t < 4000;) {
      const int r = st->read(jpg + got, len - got);
      if (r > 0) { got += r; t = millis(); }
      else if (!st->connected()) break;
      else vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (len > 4 && got == len) n = len;
  }
  if (code == 200 || code == 204) camSeq = camHttp.header("X-Frame").toInt();
  if (n < 0) camNet.stop();  // a part-read body: don't reuse the connection
  camHttp.end();
  return n;
}

static void camTask(void*) {
  uint8_t* jpg = (uint8_t*)ps_malloc(JPG_MAX);
  int lastCode = 200;
  for (;;) {
    if (lapse && !snap) snap = (uint8_t*)ps_malloc(JPG_MAX);
    const bool live = camWantMs && millis() - camWantMs < 30000;  // on screen
    const bool grab = snap && snapWant && !snapLen && (live || snapAllowed);
    bool want = (live || grab) && WiFi.status() == WL_CONNECTED;
    if (!want) {
      if (camOpen) { camClose(); logOut.println("printer: camera stopped"); }
      snapWrite();
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    if (!camOpen) { camOpen = true; logOut.println("printer: camera on (from the hub)"); }
    int code;
    const int len = fetchFrame(jpg, code);
    if (len < 0) {
      if (code != lastCode) logOut.printf("printer: camera -> HTTP %d\n", code);
      lastCode = code;
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (lastCode != 200) logOut.println("printer: camera back");
    lastCode = 200;
    if (!len || jpg[0] != 0xFF || jpg[1] != 0xD8) continue;  // no new frame yet, or not a JPEG
    camLastMs = millis();
    if (grab) {  // a timelapse frame: kept as it came, written once the camera closes
      memcpy(snap, jpg, len);
      snapLen = len;
      memcpy(snapSaving, snapPath, sizeof snapSaving);
      snapWant = false;
      if (!live) { camClose(); snapWrite(); continue; }
    }
    xSemaphoreTake(camLock, portMAX_DELAY);  // held while decoding; loop()'s pump only tries it, so it never waits
    if (uiCamDecode(camPic, jpg, len)) camFresh = true;
    xSemaphoreGive(camLock);
    vTaskDelay(pdMS_TO_TICKS(10));  // a breather for the rest of core 0 after each decode
  }
}

void printerCamWant(bool on) { if (on) camWantMs = millis(); }
void printerSnapAllow(bool on) { snapAllowed = on; }
void printerCamStop() { camWantMs = 0; }
bool printerCamOpen() { return camOpen; }
bool printerCamUp() { return camLastMs && int32_t(millis() - camLastMs) < 5000; }  // signed: a frame may land mid-call

bool printerCamPump() {
  if (!camLock || xSemaphoreTake(camLock, 0) != pdTRUE) return false;
  bool redraw = camFresh && uiCamFrame(camPic);
  camFresh = false;
  xSemaphoreGive(camLock);
  return redraw;
}

void printerBegin() {
  if (!*PRINTER_IP || !*HUB_URL) return;
  camLock = xSemaphoreCreateMutex();
  uint8_t m[6];  // the P4's own MAC (as esptool and ota.ini show it), not the Wi-Fi co-processor's
  esp_efuse_mac_get_default(m);
  char mac[18];
  snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
  lapse = *TIMELAPSE_MAC && !strcasecmp(mac, TIMELAPSE_MAC);
  logOut.printf("printer: panel %s%s\n", mac, lapse ? " records the timelapse" : "");
  // Idle priority, like the radar task: JPEG decoding is long CPU work, and this way the idle task (which the 5 s task
  // watchdog checks) always gets its turn, while the data and network tasks come first.
  xTaskCreatePinnedToCore(camTask, "printer-cam", 8192,  // peak ~1.8 KB, decoding
                           nullptr, tskIDLE_PRIORITY, nullptr, 0);
}

