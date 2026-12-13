// Jellyfin and the hub, for the Jellyfin and Network apps: one task polls both, each on its own timer, faster while its
// app is on screen.
// - Jellyfin (plain HTTP, an API key): sessions every 3 s on screen (15 s off it, for Home's tile), the library's counts
//   and the newest items every 10 min, and the posters, one at a time.
// - The hub (plain HTTP, one token; docs/HUB.md): the router's and Pi-holes' numbers, history and devices, which it
//   polls once for every panel. The Pi-hole pause button goes through it too.
// Idle priority, like the radar and Spotify tasks: HTTPClient busy-waits for slow data and the 5 s task watchdog checks
// the idle task.
#include "services.h"
#include "config.h"
#include "sdcard.h"
#include <WiFi.h>
#include <sys/time.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <algorithm>
#include "psram_json.h"

static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static Jellyfin &jf = psNew<Jellyfin>(), &jfShared = psNew<Jellyfin>();   // the task's copy, and loop()'s (under mux)
static NetStats &net = psNew<NetStats>(), &netShared = psNew<NetStats>();  // PSRAM, like these
static volatile bool wantJf = false, wantNet = false, wantDevs = false;
static volatile int pauseReq = -1;

static SemaphoreHandle_t picLock;  // guards pic, picSlot and picId; loop() only tries it
static LGFX_Sprite pic;
static int picSlot = -1;           // pic holds this slot's poster until loop() takes it
static char picId[36];

static void publish() {
  portENTER_CRITICAL(&mux);
  jfShared = jf;
  netShared = net;
  portEXIT_CRITICAL(&mux);
}

// ---------- plain HTTP, one kept-alive connection per server ----------
struct Conn { WiFiClient net; HTTPClient http; };
static Conn jfConn;

static void jfHeaders(HTTPClient& h) { h.addHeader("Authorization", "MediaBrowser Token=\"" JELLYFIN_KEY "\""); }

static int request(Conn& c, const char* method, const String& url, const String& body, String& reply,
                   void (*headers)(HTTPClient&)) {
  for (int attempt = 0; attempt < 2; attempt++) {
    const bool reused = c.net.connected();
    c.http.setReuse(true);
    c.http.setConnectTimeout(2000);
    c.http.setTimeout(4000);
    if (!c.http.begin(c.net, url)) return -1;
    headers(c.http);
    if (!body.length() && strcmp(method, "GET")) c.http.addHeader("Content-Length", "0");
    const int code = c.http.sendRequest(method, body);
    if (code <= 0 && reused) { c.http.end(); c.net.stop(); continue; }  // the kept connection had gone stale
    reply = code > 0 && code != 204 ? c.http.getString() : String();
    c.http.end();
    return code;
  }
  return -1;
}

static bool parse(const String& r, JsonDocument& doc, const JsonDocument* filter) {
  return !(filter ? deserializeJson(doc, r, DeserializationOption::Filter(*filter)) : deserializeJson(doc, r));
}

// ---------- Jellyfin ----------
static String jfUser;  // a user id, for the newest items (the API key alone has no user)

static int jfGet(const String& path, JsonDocument& doc, const JsonDocument* filter) {
  String r;
  const int code = request(jfConn, "GET", String(JELLYFIN_URL) + path, "", r, jfHeaders);
  if (code == 200 && !parse(r, doc, filter)) return -2;
  if (code != 200) logOut.printf("jellyfin: %s -> HTTP %d\n", path.c_str(), code);
  return code;
}

static const char* res(int h) {  // a video's height as people say it
  static char buf[8];
  if (h >= 2000) return "4K";
  if (h >= 1400) return "1440p";
  if (h >= 1000) return "1080p";
  if (h >= 700) return "720p";
  if (h <= 0) return "";
  snprintf(buf, sizeof buf, "%dp", h);
  return buf;
}

// title + sub + poster id for an item: an episode shows its series.
static void describe(JsonObjectConst it, char* title, size_t tn, char* sub, size_t sn, char* poster, size_t pn) {
  const char* type = it["Type"] | "";
  const char* name = it["Name"] | "";
  if (!strcmp(type, "Episode")) {
    snprintf(title, tn, "%s", it["SeriesName"] | name);
    snprintf(sub, sn, "S%d / E%d / %s", it["ParentIndexNumber"] | 0, it["IndexNumber"] | 0, name);
    snprintf(poster, pn, "%s", it["SeriesId"] | (it["Id"] | ""));
  } else {
    snprintf(title, tn, "%s", name);
    const int year = it["ProductionYear"] | 0;
    if (!strcmp(type, "Series")) snprintf(sub, sn, (it["ChildCount"] | 0) > 1 ? "%d new" : "Series", it["ChildCount"] | 0);
    else if (year) snprintf(sub, sn, "%s / %d", !strcmp(type, "Movie") ? "Movie" : type, year);
    else snprintf(sub, sn, "%s", type);
    snprintf(poster, pn, "%s", it["Id"] | "");
  }
}

static void jfSessions() {
  JsonDocument filter, doc(&psram);
  JsonObject f = filter.add<JsonObject>();
  f["UserName"] = true;
  f["DeviceName"] = true;
  JsonObject n = f["NowPlayingItem"].to<JsonObject>();
  for (const char* k : {"Name", "SeriesName", "SeriesId", "Id", "Type", "ParentIndexNumber", "IndexNumber",
                        "ProductionYear", "RunTimeTicks", "Height"})
    n[k] = true;
  JsonObject ps = f["PlayState"].to<JsonObject>();
  ps["PositionTicks"] = true;
  ps["IsPaused"] = true;
  ps["PlayMethod"] = true;
  f["TranscodingInfo"]["Height"] = true;
  const int code = jfGet("/Sessions?activeWithinSeconds=960", doc, &filter);
  if (code != 200) {
    snprintf(jf.error, sizeof jf.error, code == 401 ? "Jellyfin refused the API key" : "No answer from Jellyfin (%d)", code);
    jf.known = false;
    return;
  }
  jf.error[0] = 0;
  jf.known = true;
  jf.nStreams = jf.nTranscode = 0;
  for (JsonObjectConst s : doc.as<JsonArrayConst>()) {
    JsonObjectConst it = s["NowPlayingItem"];
    if (it.isNull() || jf.nStreams == JF_STREAMS) continue;
    JfStream& o = jf.s[jf.nStreams++];
    describe(it, o.title, sizeof o.title, o.sub, sizeof o.sub, o.poster, sizeof o.poster);
    snprintf(o.user, sizeof o.user, "%s", s["UserName"] | "");
    snprintf(o.device, sizeof o.device, "%s", s["DeviceName"] | "");
    const char* m = s["PlayState"]["PlayMethod"] | "";
    const bool tc = !strcmp(m, "Transcode");
    jf.nTranscode += tc;
    snprintf(o.method, sizeof o.method, "%s", tc ? "Transcode" : !strcmp(m, "DirectStream") ? "Direct stream" : "Direct play");
    const int h = it["Height"] | 0, th = s["TranscodingInfo"]["Height"] | 0;
    if (tc && th && th != h) snprintf(o.video, sizeof o.video, "%s -> %s", res(h), res(th));
    else snprintf(o.video, sizeof o.video, "%s", res(h));
    o.paused = s["PlayState"]["IsPaused"] | false;
    o.posMs = uint32_t((s["PlayState"]["PositionTicks"] | 0.0) / 10000);
    o.durMs = uint32_t((it["RunTimeTicks"] | 0.0) / 10000);
  }
}

static void jfLibrary() {
  JsonDocument doc(&psram);
  if (jfGet("/Items/Counts", doc, nullptr) == 200) {
    jf.movies = doc["MovieCount"] | -1;
    jf.shows = doc["SeriesCount"] | -1;
    jf.episodes = doc["EpisodeCount"] | -1;
  }
  if (!jfUser.length()) {  // an administrator, else the first user
    JsonDocument filter, users(&psram);
    filter[0]["Id"] = true;
    filter[0]["Policy"]["IsAdministrator"] = true;
    if (jfGet("/Users", users, &filter) == 200)
      for (JsonObjectConst u : users.as<JsonArrayConst>())
        if (!jfUser.length() || (u["Policy"]["IsAdministrator"] | false)) {
          jfUser = u["Id"] | "";
          if (u["Policy"]["IsAdministrator"] | false) break;
        }
    if (!jfUser.length()) return;
  }
  JsonDocument filter, items(&psram);
  for (const char* k : {"Name", "SeriesName", "SeriesId", "Id", "Type", "ParentIndexNumber", "IndexNumber",
                        "ProductionYear", "ChildCount"})
    filter[0][k] = true;
  // Newer servers have /Items/Latest; older ones only the per-user route.
  int code = jfGet("/Items/Latest?userId=" + jfUser + "&limit=" + JF_LATEST + "&fields=ProductionYear", items, &filter);
  if (code == 404) code = jfGet("/Users/" + jfUser + "/Items/Latest?limit=" + JF_LATEST, items, &filter);
  if (code != 200) return;
  jf.nLatest = 0;
  for (JsonObjectConst it : items.as<JsonArrayConst>()) {
    if (jf.nLatest == JF_LATEST) break;
    JfItem& o = jf.latest[jf.nLatest++];
    describe(it, o.title, sizeof o.title, o.sub, sizeof o.sub, o.poster, sizeof o.poster);
  }
}

// One poster per call: the first slot whose item changed, once loop() has taken the previous one. Stream posters
// always (Home's tile shows the first); the newest items' only while the app shows.
static char shown[JF_STREAMS + JF_LATEST][36];  // the id each slot was last given
static void jfPoster() {
  if (picSlot >= 0) return;
  for (int slot = 0; slot < JF_STREAMS + JF_LATEST; slot++) {
    const bool stream = slot < JF_STREAMS;
    if (!stream && !wantJf) break;
    const int i = stream ? slot : slot - JF_STREAMS;
    const char* id = stream ? (i < jf.nStreams ? jf.s[i].poster : "") : (i < jf.nLatest ? jf.latest[i].poster : "");
    if (!*id || !strcmp(shown[slot], id)) continue;
    snprintf(shown[slot], sizeof shown[slot], "%s", id);  // even if it fails: no retry loop on a missing image
    const int w = stream ? JF_BIG_W : JF_POSTER_W, h = stream ? JF_BIG_H : JF_POSTER_H;
    // decoded posters are cached on the card by size and item id, so a reboot doesn't fetch them all again.
    // ponytail: never pruned (~46 KB small, 120 KB big each); clear /jellyfin if the card ever fills.
    char file[96];
    snprintf(file, sizeof file, "/sdcard/jellyfin/%d/%s.raw", w, id);
    xSemaphoreTake(picLock, portMAX_DELAY);
    const bool cached = sdLoadSprite(file, pic, w, h, 30 * 86400);
    xSemaphoreGive(picLock);
    String jpg;
    if (!cached) {
      char path[128];
      snprintf(path, sizeof path, "/Items/%s/Images/Primary?fillWidth=%d&fillHeight=%d&quality=85&format=Jpg", id, w, h);
      if (request(jfConn, "GET", String(JELLYFIN_URL) + path, "", jpg, jfHeaders) != 200) return;
    }
    xSemaphoreTake(picLock, portMAX_DELAY);
    const bool ok = cached || uiPosterDecode(pic, (const uint8_t*)jpg.c_str(), jpg.length(), w, h);
    if (ok) {
      if (!cached) sdSaveSprite(file, pic);  // the download is complete: safe to write the card
      picSlot = slot;
      snprintf(picId, sizeof picId, "%s", id);
    }
    xSemaphoreGive(picLock);
    return;
  }
}

static void jellyfinStep(uint32_t now) {
  static uint32_t sessAt = 0, libAt = 0;
  static bool libShown = false;
  if (!sessAt || now - sessAt >= (wantJf ? 3000u : 15000u)) {
    sessAt = now;
    jfSessions();
    publish();
  }
  if (jf.known && (!libAt || now - libAt >= 600000 || (wantJf && !libShown))) {  // and each time the app opens
    libAt = now;
    jfLibrary();
    publish();
  }
  libShown = wantJf;
  jfPoster();
}

// ---------- the hub: the Network app's data (docs/HUB.md) ----------
// The hub polls the router and the Pi-holes once for every panel and keeps their history; this asks it over plain HTTP
// with one token. Network summary every 5 s while the app shows (30 s otherwise, for Home's tile), the Speed chart
// just after each 5 s reading while the 5-minute view shows (60 s for the longer windows), devices every 30 s on
// their tab.
static Conn hubConn;
static int speedWin = -1;  // the Speed tab's window (0 5 min, 1 1 h, 2 24 h, 3 7 d) while it shows, else -1
static int queryWin = -1;  // the Overview's queries graph window (0 1 h, 1 12 h, 2 24 h) while it shows, else -1
static const char* const WIN[] = {"5m", "1h", "24h", "7d"};

static void hubHeaders(HTTPClient& h) {
  h.addHeader("Authorization", "Bearer " HUB_TOKEN);
  h.addHeader("Content-Type", "application/json");
}

static int hubCall(const char* method, const char* path, const String& body, JsonDocument& doc) {
  String r;
  const int code = request(hubConn, method, String(HUB_URL) + path, body, r, hubHeaders);
  if (code == 200 && !parse(r, doc, nullptr)) return -2;
  if (code != 200) logOut.printf("hub: %s -> HTTP %d\n", path, code);
  return code;
}

static void hubDown(int code) {  // the hub itself didn't answer: both halves of the app say so
  const char* msg = code == 401 ? "Hub refused the token" : "Hub offline";
  net.piKnown = net.routerKnown = false;
  snprintf(net.piError, sizeof net.piError, "%s", msg);
  snprintf(net.routerError, sizeof net.routerError, "%s", msg);
}

static void hubNetwork() {
  JsonDocument doc(&psram);
  const int code = hubCall("GET", "/api/v1/network", "", doc);
  if (code != 200) return hubDown(code);
  JsonObjectConst pi = doc["pihole"], ro = doc["router"];
  net.piN = pi["n"] | 0;
  net.piUp = pi["up"] | 0;
  net.piKnown = net.piUp > 0;
  snprintf(net.piError, sizeof net.piError, "%s", pi["error"] | "");
  if (net.piKnown) {
    net.queries = pi["queries"] | 0;
    net.blocked = pi["blocked"] | 0;
    net.clients = pi["clients"] | 0;
    net.pctBlocked = pi["pct"] | 0.0f;
    net.blocking = pi["blocking"] | true;
    net.pausedS = pi["paused_s"] | 0;
    auto tops = [](JsonArrayConst a, NetTop* out, int& n) {
      n = 0;
      for (JsonObjectConst x : a) {
        if (n == NET_TOP) break;
        snprintf(out[n].name, sizeof out[n].name, "%s", x["name"] | "");
        out[n++].count = x["count"] | 0;
      }
    };
    tops(pi["top_blocked"], net.topBlocked, net.nTopBlocked);
    tops(pi["top_clients"], net.topClients, net.nTopClients);
  }
  net.routerKnown = ro["up"] | false;
  snprintf(net.routerError, sizeof net.routerError, "%s", ro["error"] | "");
  net.todayDownMB = ro["today_down_mb"] | NAN;
  net.todayUpMB = ro["today_up_mb"] | NAN;
  net.downBps = ro["down_bps"] | NAN;
  net.upBps = ro["up_bps"] | NAN;
  net.routerCpu = ro["cpu"] | -1;
  net.routerMem = ro["mem"] | -1;
}

static double unixNow() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return tv.tv_sec + tv.tv_usec / 1e6;
}

static bool hubSpeed(int w) {
  JsonDocument doc(&psram);
  char path[48];
  snprintf(path, sizeof path, "/api/v1/network/speed?window=%s", WIN[w]);
  if (hubCall("GET", path, "", doc) != 200) return false;
  JsonArrayConst d = doc["down"], u = doc["up"];
  const int n = std::min<int>({int(d.size()), int(u.size()), NET_LIVE});
  auto unit = [](int v) { return v < 0 ? NET_NONE : uint16_t(std::min(v, 65534)); };
  for (int i = 0; i < n; i++) { net.liveDown[i] = unit(d[i] | -1); net.liveUp[i] = unit(u[i] | -1); }
  net.nLive = n;
  net.liveStep = doc["step_s"] | 5;
  net.liveEnd = doc["end"] | 0;
  net.livePeak = (doc["peak_down"] | 0) * 1e5f;
  net.liveWin = w;
  const double hubNow = doc["now"] | 0.0;  // hub 0.1.1 on; older hubs: assume the clocks agree
  net.liveSkew = hubNow > 0 ? float(hubNow - unixNow()) : 0;
  return true;
}

static bool hubQueries(int w) {
  static const char* const QW[] = {"1h", "12h", "24h"};
  JsonDocument doc(&psram);
  char path[48];
  snprintf(path, sizeof path, "/api/v1/network/queries?window=%s", QW[w]);
  if (hubCall("GET", path, "", doc) != 200) return false;
  JsonArrayConst t = doc["total"], b = doc["blocked"];
  net.nHist = std::min<int>({int(t.size()), int(b.size()), NET_HIST});
  const int skip = t.size() - net.nHist;
  for (int i = 0; i < net.nHist; i++) {  // -1 (no count) draws as an empty slot
    net.histTotal[i] = std::min(65535, std::max(0, t[skip + i].as<int>()));
    net.histBlocked[i] = std::min(65535, std::max(0, b[skip + i].as<int>()));
  }
  net.histSlotMin = doc["slot_min"] | 10;
  net.histWin = w;
  return true;
}

static void hubDevices() {
  JsonDocument doc(&psram);
  if (hubCall("GET", "/api/v1/network/devices", "", doc) != 200) return;
  net.nWifi = doc["wifi"] | 0;
  net.nWired = doc["wired"] | 0;
  net.nDevs = 0;
  for (JsonObjectConst x : doc["devices"].as<JsonArrayConst>()) {
    if (net.nDevs == NET_DEVS) break;
    NetDev& o = net.dev[net.nDevs++];
    snprintf(o.name, sizeof o.name, "%s", x["name"] | "");
    snprintf(o.ip, sizeof o.ip, "%s", x["ip"] | "");
    snprintf(o.link, sizeof o.link, "%s", x["link"] | "");
    o.signal = x["signal"] | -1;
    o.queries = x["queries"] | 0;
  }
}

static void hubStep(uint32_t now) {
  static uint32_t netAt = 0, devAt = 0, speedAt = 0, speedFail = 0;
  static time_t speedSlot = 0;
  static int shownWin = -1;
  static bool devShown = false;
  bool changed = false;
  if (pauseReq >= 0) {  // pause or resume every Pi-hole: the hub does it
    JsonDocument body, doc(&psram);
    body["seconds"] = int(pauseReq);
    pauseReq = -1;
    String b;
    serializeJson(body, b);
    logOut.printf("hub: pause %s -> %d\n", b.c_str(), hubCall("POST", "/api/v1/network/pihole/blocking", b, doc));
    netAt = 0;  // read the new state now
  }
  if (!netAt || now - netAt >= (wantNet ? 5000u : 30000u)) {
    netAt = now;
    hubNetwork();
    changed = true;
  }
  const int w = speedWin;
  if (w >= 0) {
    // the 5-minute view: just after the hub's next 5 s reading (1.5 s in), so the chart's slide meets the new point
    // by the hub's clock: the panel's can be minutes away from it
    const time_t slot = time_t((unixNow() + net.liveSkew - 1.5) / 5);
    const bool due = (w != shownWin || (w == 0 ? slot != speedSlot : now - speedAt >= 60000)) &&
                     (!speedFail || now - speedFail >= 3000);  // the hub not answering: every 3 s, not every pass
    if (due) {
      if (hubSpeed(w)) { speedSlot = slot; speedAt = now; shownWin = w; speedFail = 0; changed = true; }
      else speedFail = now;
    }
  } else shownWin = -1;
  static uint32_t queryAt = 0, queryFail = 0;
  static int shownQuery = -1;
  const int q = queryWin;
  if (q >= 0) {  // 1 h: per-minute counts, so every 20 s; the 10-minute graphs every minute
    const bool due = (q != shownQuery || now - queryAt >= (q == 0 ? 20000u : 60000u)) && (!queryFail || now - queryFail >= 3000);
    if (due) {
      if (hubQueries(q)) { queryAt = now; shownQuery = q; queryFail = 0; changed = true; }
      else queryFail = now;
    }
  } else shownQuery = -1;
  if (wantDevs && (!devShown || now - devAt >= 30000)) {
    devAt = now;
    hubDevices();
    changed = true;
  }
  devShown = wantDevs;
  if (changed) publish();
}

// ---------- the task ----------
static void task(void*) {
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
    const uint32_t now = millis();
    if (*JELLYFIN_URL && *JELLYFIN_KEY) jellyfinStep(now);
    if (*HUB_URL) hubStep(now);
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

void servicesBegin() {
  if (!*HUB_URL) snprintf(net.piError, sizeof net.piError, "Set HUB_URL in config.h");
  if (!(*JELLYFIN_URL && *JELLYFIN_KEY) && !*HUB_URL) return;
  picLock = xSemaphoreCreateMutex();
  // ponytail: 16 KB as when the router's TLS ran here; poster decoding needs some of it. Measure the high-water mark to trim.
  xTaskCreatePinnedToCore(task, "services", 10240,  // peak ~2.3 KB
                           nullptr, tskIDLE_PRIORITY, nullptr, 0);
}

void servicesRead(Jellyfin& j, NetStats& n) {
  portENTER_CRITICAL(&mux);
  j = jfShared;
  n = netShared;
  portEXIT_CRITICAL(&mux);
}

bool servicesPump() {
  if (!picLock || xSemaphoreTake(picLock, 0) != pdTRUE) return false;
  const bool got = picSlot >= 0;
  if (got) { uiPoster(picSlot, picId, pic); picSlot = -1; }
  xSemaphoreGive(picLock);
  return got;
}

void servicesWant(bool jellyfin, bool network, bool devices, int speed, int queries) {
  queryWin = queries;
  wantJf = jellyfin;
  wantNet = network;
  wantDevs = devices;
  speedWin = speed;
}

void servicesPause(int seconds) { pauseReq = seconds; }
