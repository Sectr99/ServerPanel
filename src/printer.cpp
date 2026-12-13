// The Bambu printer's camera (P1 "LAN liveview"): TLS on port 6000, an 80-byte login (user "bblp", the LAN access
// code), then a stream of 16-byte headers (JPEG length in the first 3 bytes, little-endian) each followed by a
// 1280x720 JPEG, about 1/s. It has a task of its own and only streams while the camera is on screen (or a timelapse
// frame is due), so idle panels don't load the printer. The printer's status comes from the hub (main.cpp).
#include "printer.h"
#include "config.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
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
// Frames are decoded here, on core 0, so loop() only copies and scales the finished picture.
static constexpr size_t JPG_MAX = 256 * 1024;  // frames run 45-65 KB
static LGFX_Sprite camPic;                      // the latest frame, decoded at half size; guarded by camLock
static bool camFresh = false;
static SemaphoreHandle_t camLock;
static volatile uint32_t camWantMs = 0, camLastMs = 0;
static volatile bool camOpen = false;  // the TLS connection is open (set by camTask only)
static WiFiClientSecure cam;

static void camClose() { cam.stop(); camOpen = false; }

// A grabbed timelapse frame, written once the camera has closed (never while a stream comes in).
static uint8_t* snap = nullptr;
static size_t snapLen = 0;
static char snapSaving[112];
static void snapWrite() {
  if (!snapLen || camOpen || !snapAllowed) return;
  if (!sdSaveFile(snapSaving, snap, snapLen)) logOut.printf("printer: couldn't save %s\n", snapSaving + 7);
  snapLen = 0;
}

static bool readN(uint8_t* p, size_t n) {
  uint32_t t = millis();
  while (n) {
    int r = cam.read(p, n);
    if (r > 0) { p += r; n -= r; t = millis(); }
    else if (!cam.connected() || millis() - t > 5000) return false;
    else vTaskDelay(pdMS_TO_TICKS(5));
  }
  return true;
}

static void camTask(void*) {
  uint8_t* jpg = (uint8_t*)ps_malloc(JPG_MAX);
  cam.setInsecure();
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
    if (!cam.connected()) {
      if (!cam.connect(PRINTER_IP, 6000)) {
        logOut.println("printer: camera connect failed (is LAN Only Liveview on?)");
        vTaskDelay(pdMS_TO_TICKS(10000));
        continue;
      }
      uint8_t login[80] = {0};
      login[0] = 0x40; login[5] = 0x30;  // payload size 0x40, type 0x3000 (little-endian)
      memcpy(login + 16, "bblp", 4);
      memcpy(login + 48, PRINTER_CODE, std::min(strlen(PRINTER_CODE), size_t(32)));
      cam.write(login, sizeof login);
      camOpen = true;
      logOut.printf("printer: camera streaming (RAM free %u KB, lowest %u KB)\n", ESP.getFreeHeap() / 1024,
                    ESP.getMinFreeHeap() / 1024);
    }
    uint8_t hdr[16];
    if (!readN(hdr, 16)) { camClose(); continue; }
    size_t len = hdr[0] | hdr[1] << 8 | hdr[2] << 16;
    if (len < 4 || len > JPG_MAX || !readN(jpg, len)) { camClose(); continue; }
    if (jpg[0] != 0xFF || jpg[1] != 0xD8) continue;  // not a JPEG
    camLastMs = millis();
    if (grab) {  // a timelapse frame: kept as it came, written once the camera closes
      memcpy(snap, jpg, len);
      snapLen = len;
      memcpy(snapSaving, snapPath, sizeof snapSaving);
      snapWant = false;
      if (!live) { camClose(); snapWrite(); continue; }
    }
    // Another frame already waiting means we're behind (frames queue up during a Wi-Fi hiccup, then arrive in a
    // burst): skip this one and decode only the newest. Decoding a burst back to back starved the idle task on core
    // 0 for 5 s and tripped the task watchdog.
    if (cam.available() >= 16) continue;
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
  if (!*PRINTER_IP) return;
  camLock = xSemaphoreCreateMutex();
  uint8_t m[6];  // the P4's own MAC (as esptool and ota.ini show it), not the Wi-Fi co-processor's
  esp_efuse_mac_get_default(m);
  char mac[18];
  snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
  lapse = *TIMELAPSE_MAC && !strcasecmp(mac, TIMELAPSE_MAC);
  logOut.printf("printer: panel %s%s\n", mac, lapse ? " records the timelapse" : "");
  // Idle priority, like the radar task: JPEG decoding is long CPU work, and this way the idle task (which the 5 s task
  // watchdog checks) always gets its turn, while the data and network tasks come first.
  xTaskCreatePinnedToCore(camTask, "printer-cam", 16384, nullptr, tskIDLE_PRIORITY, nullptr, 0);
}

