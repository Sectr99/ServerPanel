#include "sdcard.h"
#include <Arduino.h>
#include <SD_MMC.h>
#include <sys/stat.h>
#include <time.h>

bool sdReady() { return SD_MMC.cardType() != CARD_NONE; }

static void makeDirs(const char* path) {  // every folder above path
  char dir[128];
  snprintf(dir, sizeof dir, "%s", path);
  for (char* p = strchr(dir + 8, '/'); p; p = strchr(p + 1, '/')) {  // past "/sdcard/"
    *p = 0;
    mkdir(dir, 0777);
    *p = '/';
  }
}

// Writes the pieces to <path>.part, then renames it over path.
static bool save(const char* path, const void* a, size_t na, const void* b, size_t nb) {
  if (!sdReady()) return false;
  makeDirs(path);
  char part[136];
  snprintf(part, sizeof part, "%s.part", path);
  FILE* f = fopen(part, "wb");
  if (!f) return false;
  bool ok = fwrite(a, 1, na, f) == na && (!nb || fwrite(b, 1, nb, f) == nb);
  ok = !fclose(f) && ok;
  if (ok) {
    remove(path);
    ok = !rename(part, path);
  }
  if (!ok) remove(part);
  return ok;
}

bool sdSaveFile(const char* path, const void* data, size_t len) { return save(path, data, len, nullptr, 0); }

uint8_t* sdLoadFile(const char* path, size_t& len) {
  len = 0;
  if (!sdReady()) return nullptr;
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  uint8_t* buf = nullptr;
  if (!fseek(f, 0, SEEK_END)) {
    const long n = ftell(f);
    if (n > 0 && !fseek(f, 0, SEEK_SET) && (buf = (uint8_t*)ps_malloc(n)) && fread(buf, 1, n, f) == size_t(n)) len = n;
    else { free(buf); buf = nullptr; }
  }
  fclose(f);
  return buf;
}

struct SpriteHeader { uint32_t magic, w, h, saved, tag; };
static constexpr uint32_t SPRITE_MAGIC = 0x31525053;  // "SPR1"

bool sdSaveSprite(const char* path, LGFX_Sprite& s, uint32_t tag) {
  if (!s.getBuffer() || s.getColorDepth() != 16) return false;
  const SpriteHeader h = {SPRITE_MAGIC, uint32_t(s.width()), uint32_t(s.height()), uint32_t(time(nullptr)), tag};
  return save(path, &h, sizeof h, s.getBuffer(), size_t(s.width()) * s.height() * 2);
}

bool sdLoadSprite(const char* path, LGFX_Sprite& s, int w, int h, uint32_t maxAgeS, uint32_t* tag) {
  if (!sdReady()) return false;
  FILE* f = fopen(path, "rb");
  if (!f) return false;
  SpriteHeader hd;
  const time_t now = time(nullptr);
  bool ok = fread(&hd, sizeof hd, 1, f) == 1 && hd.magic == SPRITE_MAGIC && hd.w == uint32_t(w) && hd.h == uint32_t(h) &&
            (now < 1700000000 || hd.saved > now || now - hd.saved < maxAgeS);
  if (ok && (s.width() != w || s.height() != h || s.getColorDepth() != 16)) {
    s.deleteSprite();
    s.setPsram(true);
    s.setColorDepth(16);
    ok = s.createSprite(w, h);
  }
  ok = ok && fread(s.getBuffer(), 2, size_t(w) * h, f) == size_t(w) * h;
  fclose(f);
  if (ok && tag) *tag = hd.tag;
  return ok;
}

// ---------- the log ----------
#include <esp_core_dump.h>
#include <esp_flash.h>

class LogTee : public Print {
 public:
  static constexpr size_t N = 64 * 1024;
  char* ring = nullptr;
  size_t head = 0, len = 0;  // unflushed bytes end at head
  bool lineStart = true;
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* p, size_t n) override {
    Serial.write(p, n);
    // Here, not in a constructor: Arduino starts PSRAM after those run. The first line is printed in setup() before
    // any other task exists, so nothing races this.
    if (!ring) ring = (char*)heap_caps_malloc(N, MALLOC_CAP_SPIRAM);
    if (!ring) return n;
    char stamp[24];
    size_t sn = 0;
    if (lineStart) {  // the clock time once set, else the time since boot
      time_t t = time(nullptr);
      tm lt;
      if (t > 1700000000 && getenv("TZ") && localtime_r(&t, &lt)) sn = strftime(stamp, sizeof stamp, "%H:%M:%S ", &lt);
      else sn = snprintf(stamp, sizeof stamp, "+%lu.%03lu ", millis() / 1000, millis() % 1000);
    }
    portENTER_CRITICAL(&mux);
    put(stamp, sn);
    put((const char*)p, n);
    lineStart = n && p[n - 1] == '\n';
    portEXIT_CRITICAL(&mux);
    return n;
  }
  void put(const char* p, size_t n) {  // a full ring drops the oldest unflushed bytes
    for (size_t i = 0; i < n; i++) { ring[head] = p[i]; head = (head + 1) % N; }
    len = std::min(len + n, N);
  }
};
static LogTee tee;
Print& logOut = tee;

void sdLogFlush() {
  if (!tee.ring || !sdReady()) return;
  static char* out = (char*)heap_caps_malloc(LogTee::N, MALLOC_CAP_SPIRAM);
  if (!out) return;
  portENTER_CRITICAL(&tee.mux);
  const size_t n = tee.len, start = (tee.head + LogTee::N - n) % LogTee::N;
  const size_t first = std::min(n, LogTee::N - start);
  memcpy(out, tee.ring + start, first);
  memcpy(out + first, tee.ring, n - first);
  tee.len = 0;
  portEXIT_CRITICAL(&tee.mux);
  if (!n) return;
  time_t t = time(nullptr);
  tm lt;
  localtime_r(&t, &lt);
  char path[48];
  strftime(path, sizeof path, "/sdcard/logs/%Y-%m-%d.log", &lt);
  makeDirs(path);
  // ponytail: old logs are never pruned (a few KB a day); delete past 90 days if the folder ever matters.
  if (FILE* f = fopen(path, "ab")) { fwrite(out, 1, n, f); fclose(f); }
}

// A crash's core dump (in the coredump partition) to /sdcard/logs/<date time>-crash.core, with its panic reason in the
// log, then erased so it's copied once. Decode it as in CLAUDE.md (Hardware quirks).
void sdCrashSave() {
  static bool done = false;
  size_t addr, size;
  if (done || !sdReady()) return;
  done = true;
  if (esp_core_dump_image_check() != ESP_OK || esp_core_dump_image_get(&addr, &size) != ESP_OK) return;
  char reason[160] = "";
  esp_core_dump_get_panic_reason(reason, sizeof reason);
  uint8_t* buf = (uint8_t*)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
  if (!buf) return;
  bool ok = esp_flash_read(nullptr, buf, addr, size) == ESP_OK;
  time_t t = time(nullptr);
  tm lt;
  localtime_r(&t, &lt);
  char path[64];
  strftime(path, sizeof path, "/sdcard/logs/%Y-%m-%d_%H%M%S-crash.core", &lt);
  ok = ok && sdSaveFile(path, buf, size);
  free(buf);
  logOut.printf("crash: the last reboot was a crash (%s); core dump %s %s\n", reason[0] ? reason : "no reason saved",
                ok ? "saved to" : "couldn't be saved to", path + 7);
  if (ok) esp_core_dump_image_erase();
}
