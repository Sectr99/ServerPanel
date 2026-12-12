// Jellyfin, Pi-hole and the router, for the Jellyfin and Network apps: one task polls all three, each on its own
// timer, faster while its app is on screen.
// - Jellyfin (plain HTTP, an API key): sessions every 3 s on screen (15 s off it, for Home's tile), the library's counts
//   and the newest items every 10 min, and the posters, one at a time.
// - Pi-hole 6, one or two instances merged (plain HTTP, an app password for a session id): the summary and blocking state, the 24 h history, top
//   blocked domains and top clients (whose counts also go into the device list).
// - The router: Netgear's SOAP interface (HTTPS on 443, the admin password, the one Home Assistant's integration uses):
//   the traffic meter every 30 s, whose change gives the current speed, and the attached devices while that tab shows.
//   Its TLS connection closes after each round.
// Idle priority, like the radar and Spotify tasks: HTTPClient busy-waits for slow data and the 5 s task watchdog checks
// the idle task.
#include "services.h"
#include "config.h"
#include "sdcard.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <algorithm>
#include "psram_json.h"

static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static Jellyfin jf, jfShared;   // the task's copy, and loop()'s (under mux)
static NetStats net, netShared;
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
static const String* curSid;  // the Pi-hole session piHeaders sends: set by piCall

static void jfHeaders(HTTPClient& h) { h.addHeader("Authorization", "MediaBrowser Token=\"" JELLYFIN_KEY "\""); }
static void piHeaders(HTTPClient& h) {
  if (curSid && curSid->length()) h.addHeader("X-FTL-SID", *curSid);
  h.addHeader("Content-Type", "application/json");
}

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
    char path[128];
    snprintf(path, sizeof path, "/Items/%s/Images/Primary?fillWidth=%d&fillHeight=%d&quality=85&format=Jpg", id, w, h);
    String jpg;
    if (request(jfConn, "GET", String(JELLYFIN_URL) + path, "", jpg, jfHeaders) != 200) return;
    xSemaphoreTake(picLock, portMAX_DELAY);
    if (uiPosterDecode(pic, (const uint8_t*)jpg.c_str(), jpg.length(), w, h)) {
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

// ---------- Pi-hole 6: one or two instances, merged ----------
// Each instance is polled on its own; the screen gets their sum: queries and blocked added (the percent from the
// totals), histories added slot by slot (matched by timestamp), top domains and clients merged by name and IP.
// Clients: the union of the instances' client lists, at least the larger active count (most devices ask both).
struct PiClient { char ip[16], name[32]; int count; };
struct PiTop { char name[40]; int count; };
struct PiHole {
  const char* url;
  const char* password;
  Conn conn;
  String sid;
  bool ok = false;
  int queries = 0, blocked = 0, clients = 0;
  bool blocking = true;
  int pausedS = 0;
  int nHist = 0;
  uint32_t histAt[NET_HIST + 1];  // slot timestamps
  uint16_t histTotal[NET_HIST + 1], histBlocked[NET_HIST + 1];
  int nTop = 0, nClients = 0;
  PiTop top[10];
  PiClient client[NET_DEVS];
};
static PiHole* pis;  // in PSRAM (about 4 KB each): servicesBegin
static int nPis = 0;
static PiClient clients[NET_DEVS];  // merged, most queries first: also the device list's DNS column
static int nClients = 0;

static int piCall(PiHole& p, const char* method, const char* path, const String& body, JsonDocument& doc,
                  const JsonDocument* filter) {
  String r;
  curSid = &p.sid;
  int code = request(p.conn, method, String(p.url) + path, body, r, piHeaders);
  if (code == 401 && *p.password) {  // no session yet, or it expired: log in and ask again
    JsonDocument login, reply(&psram);
    login["password"] = p.password;
    String lb, lr;
    serializeJson(login, lb);
    p.sid = "";
    const int lc = request(p.conn, "POST", String(p.url) + "/api/auth", lb, lr, piHeaders);
    if (lc == 200 && parse(lr, reply, nullptr)) p.sid = reply["session"]["sid"] | "";
    if (!p.sid.length()) {
      logOut.printf("pihole %s: login -> HTTP %d\n", p.url, lc);
      return 401;
    }
    code = request(p.conn, method, String(p.url) + path, body, r, piHeaders);
  }
  if (code == 200 && !parse(r, doc, filter)) return -2;
  if (code != 200) logOut.printf("pihole %s: %s -> HTTP %d\n", p.url, path, code);
  return code;
}

static void piSummary(PiHole& p) {
  JsonDocument doc(&psram);
  const int code = piCall(p, "GET", "/api/stats/summary", "", doc, nullptr);
  p.ok = code == 200;
  if (!p.ok) return;
  p.queries = doc["queries"]["total"] | 0;
  p.blocked = doc["queries"]["blocked"] | 0;
  p.clients = doc["clients"]["active"] | 0;
  JsonDocument b(&psram);
  if (piCall(p, "GET", "/api/dns/blocking", "", b, nullptr) == 200) {
    p.blocking = strcmp(b["blocking"] | "enabled", "disabled");
    p.pausedS = p.blocking ? 0 : int(b["timer"] | 0.0f);
  }
}

static void piHistory(PiHole& p) {
  JsonDocument filter, doc(&psram);
  filter["history"][0]["timestamp"] = true;
  filter["history"][0]["total"] = true;
  filter["history"][0]["blocked"] = true;
  if (piCall(p, "GET", "/api/history", "", doc, &filter) != 200) return;
  JsonArrayConst h = doc["history"];
  const int n = std::min<int>(h.size(), NET_HIST + 1), skip = h.size() - n;
  for (int i = 0; i < n; i++) {
    p.histAt[i] = uint32_t(h[skip + i]["timestamp"] | 0.0) / 600;  // 10 minute slots
    p.histTotal[i] = std::min(65535, h[skip + i]["total"] | 0);
    p.histBlocked[i] = std::min(65535, h[skip + i]["blocked"] | 0);
  }
  p.nHist = n;
}

static void piTops(PiHole& p) {
  JsonDocument doc(&psram);
  if (piCall(p, "GET", "/api/stats/top_domains?blocked=true&count=10", "", doc, nullptr) == 200) {
    p.nTop = 0;
    for (JsonObjectConst d : doc["domains"].as<JsonArrayConst>()) {
      if (p.nTop == 10) break;
      snprintf(p.top[p.nTop].name, sizeof p.top[0].name, "%s", d["domain"] | "");
      p.top[p.nTop++].count = d["count"] | 0;
    }
  }
  JsonDocument c(&psram);
  char path[48];
  snprintf(path, sizeof path, "/api/stats/top_clients?count=%d", NET_DEVS);
  if (piCall(p, "GET", path, "", c, nullptr) != 200) return;
  p.nClients = 0;
  for (JsonObjectConst d : c["clients"].as<JsonArrayConst>()) {
    if (p.nClients == NET_DEVS) break;
    PiClient& o = p.client[p.nClients++];
    snprintf(o.ip, sizeof o.ip, "%s", d["ip"] | "");
    snprintf(o.name, sizeof o.name, "%s", *(d["name"] | "") ? d["name"] | "" : d["ip"] | "");
    o.count = d["count"] | 0;
  }
}

// The instances' sum into net.
static void piMerge() {
  int up = 0, q = 0, b = 0, active = 0, paused = 0;
  bool blocking = true;
  for (int i = 0; i < nPis; i++) {
    const PiHole& p = pis[i];
    if (!p.ok) continue;
    up++;
    q += p.queries;
    b += p.blocked;
    active = std::max(active, p.clients);
    blocking &= p.blocking;
    paused = std::max(paused, p.pausedS);
  }
  net.piN = nPis;
  net.piUp = up;
  net.piKnown = up > 0;
  if (!up) {
    snprintf(net.piError, sizeof net.piError, nPis > 1 ? "No answer from either Pi-hole" : "No answer from Pi-hole");
    return;
  }
  net.piError[0] = 0;
  net.queries = q;
  net.blocked = b;
  net.pctBlocked = q ? 100.0f * b / q : 0;
  net.blocking = blocking;
  net.pausedS = blocking ? 0 : paused;

  // history: the first answering instance's slots, plus the others' at the same timestamps
  const PiHole* base = nullptr;
  for (int i = 0; i < nPis && !base; i++) if (pis[i].ok && pis[i].nHist) base = &pis[i];
  if (base) {
    const int n = std::min(base->nHist, NET_HIST), skip = base->nHist - n;  // the newest NET_HIST slots
    for (int k = 0; k < n; k++) {
      uint32_t t = base->histTotal[skip + k], bl = base->histBlocked[skip + k];
      for (int i = 0; i < nPis; i++) {
        const PiHole& p = pis[i];
        if (&p == base || !p.ok) continue;
        for (int j = 0; j < p.nHist; j++)
          if (p.histAt[j] == base->histAt[skip + k]) { t += p.histTotal[j]; bl += p.histBlocked[j]; break; }
      }
      net.histTotal[k] = std::min<uint32_t>(t, 65535);
      net.histBlocked[k] = std::min<uint32_t>(bl, 65535);
    }
    net.nHist = n;
  }

  // top blocked domains, merged by name
  PiTop all[20];
  int na = 0;
  for (int i = 0; i < nPis; i++) {
    if (!pis[i].ok) continue;
    for (int j = 0; j < pis[i].nTop; j++) {
      int k = 0;
      while (k < na && strcmp(all[k].name, pis[i].top[j].name)) k++;
      if (k == na) { if (na == 20) continue; all[na++] = pis[i].top[j]; }
      else all[k].count += pis[i].top[j].count;
    }
  }
  std::sort(all, all + na, [](const PiTop& x, const PiTop& y) { return x.count > y.count; });
  net.nTopBlocked = std::min(na, NET_TOP);
  for (int k = 0; k < net.nTopBlocked; k++) {
    snprintf(net.topBlocked[k].name, sizeof net.topBlocked[k].name, "%s", all[k].name);
    net.topBlocked[k].count = all[k].count;
  }

  // clients, merged by IP
  nClients = 0;
  for (int i = 0; i < nPis; i++) {
    if (!pis[i].ok) continue;
    for (int j = 0; j < pis[i].nClients; j++) {
      const PiClient& c = pis[i].client[j];
      int k = 0;
      while (k < nClients && strcmp(clients[k].ip, c.ip)) k++;
      if (k == nClients) { if (nClients == NET_DEVS) continue; clients[nClients++] = c; }
      else {
        clients[k].count += c.count;
        if (!strcmp(clients[k].name, clients[k].ip)) snprintf(clients[k].name, sizeof clients[k].name, "%s", c.name);
      }
    }
  }
  std::sort(clients, clients + nClients, [](const PiClient& x, const PiClient& y) { return x.count > y.count; });
  net.clients = std::max(active, nClients);
  net.nTopClients = std::min(nClients, NET_TOP);
  for (int k = 0; k < net.nTopClients; k++) {
    snprintf(net.topClients[k].name, sizeof net.topClients[k].name, "%s", clients[k].name);
    net.topClients[k].count = clients[k].count;
  }
}

static void piholeStep(uint32_t now) {
  static uint32_t sumAt = 0, histAt = 0, topAt = 0;
  if (pauseReq >= 0) {  // pause or resume every instance
    const int s = pauseReq;
    pauseReq = -1;
    JsonDocument body;
    body["blocking"] = s == 0;
    if (s) body["timer"] = s;
    String b;
    serializeJson(body, b);
    for (int i = 0; i < nPis; i++) {
      JsonDocument doc(&psram);
      logOut.printf("pihole %s: %s -> %d\n", pis[i].url, s ? "pause" : "resume", piCall(pis[i], "POST", "/api/dns/blocking", b, doc, nullptr));
    }
    sumAt = 0;  // read the new state now
  }
  const bool sum = !sumAt || now - sumAt >= (wantNet ? 5000u : 30000u);
  const bool hist = !histAt || now - histAt >= (wantNet ? 60000u : 600000u);
  const bool tops = (wantNet || wantDevs) && (!topAt || now - topAt >= 30000);
  if (!sum && !hist && !tops) return;
  if (sum) sumAt = now;
  if (hist) histAt = now;
  if (tops) topAt = now;
  for (int i = 0; i < nPis; i++) {
    if (sum) piSummary(pis[i]);
    if (!pis[i].ok) continue;
    if (hist) piHistory(pis[i]);
    if (tops) piTops(pis[i]);
  }
  piMerge();
  publish();
}

// ---------- the router: Netgear SOAP over HTTPS ----------
// ponytail: no certificate check; the router's is self-signed. Pin it if that matters.
static WiFiClientSecure rNet;
static HTTPClient rHttp;
static String cookie;
static bool loggedIn = false;

// The SOAP ResponseCode (0 = fine, 401 = not logged in); -1 = no answer.
static int soap(const char* service, const char* method, const String& params, String& reply) {
  String body = "<?xml version=\"1.0\" encoding=\"utf-8\" ?><SOAP-ENV:Envelope "
                "xmlns:SOAP-ENV=\"http://schemas.xmlsoap.org/soap/envelope/\"><SOAP-ENV:Header>"
                "<SessionID>A7D88AE69687E58D9A00</SessionID></SOAP-ENV:Header><SOAP-ENV:Body><M1:";
  body += String(method) + " xmlns:M1=\"urn:NETGEAR-ROUTER:service:" + service + ":1\">" + params + "</M1:" + method +
          "></SOAP-ENV:Body></SOAP-ENV:Envelope>";
  rHttp.setReuse(true);
  rHttp.setConnectTimeout(3000);
  rHttp.setTimeout(4000);
  if (!rHttp.begin(rNet, "https://" ROUTER_HOST ":443/soap/server_sa/")) return -1;
  rHttp.addHeader("SOAPAction", String("urn:NETGEAR-ROUTER:service:") + service + ":1#" + method);
  rHttp.addHeader("Content-Type", "text/xml;charset=utf-8");
  if (cookie.length()) rHttp.addHeader("Cookie", cookie);
  const int code = rHttp.POST(body);
  if (code > 0) {
    const String c = rHttp.header("Set-Cookie");
    if (c.length()) cookie = c.substring(0, c.indexOf(';'));
    reply = rHttp.getString();
  }
  rHttp.end();
  if (code <= 0) return -1;
  const int a = reply.indexOf("<ResponseCode>");
  return a < 0 ? -1 : reply.substring(a + 14, reply.indexOf('<', a + 14)).toInt();
}

static String tag(const String& x, const char* name, int from = 0, int to = -1) {
  const String open = String('<') + name + '>';
  const int a = x.indexOf(open, from);
  if (a < 0 || (to >= 0 && a > to)) return String();
  const int b = x.indexOf("</", a);
  return x.substring(a + open.length(), b);
}

static bool routerLogin() {
  String r;
  String pw = ROUTER_PASSWORD;  // XML-escaped
  pw.replace("&", "&amp;");
  pw.replace("<", "&lt;");
  pw.replace(">", "&gt;");
  const int code = soap("DeviceConfig", "SOAPLogin", "<Username>admin</Username><Password>" + pw + "</Password>", r);
  loggedIn = code == 0;
  if (!loggedIn) snprintf(net.routerError, sizeof net.routerError, code == -1 ? "No answer from the router" : "Router login refused (%d)", code);
  return loggedIn;
}

static void routerTraffic() {
  static float lastDown = NAN, lastUp = NAN;
  static uint32_t lastMs = 0;
  String r;
  int code = soap("DeviceConfig", "GetTrafficMeterStatistics", "", r);
  if (code == 401 && routerLogin()) code = soap("DeviceConfig", "GetTrafficMeterStatistics", "", r);
  if (code != 0) {
    if (code != 401) snprintf(net.routerError, sizeof net.routerError, "Router traffic meter: %d", code);
    net.routerKnown = false;
    return;
  }
  net.routerError[0] = 0;
  net.routerKnown = true;
  const float down = tag(r, "NewTodayDownload").toFloat(), up = tag(r, "NewTodayUpload").toFloat();  // MB
  const uint32_t now = millis();
  // The meter counts whole days: the speed is its change over the last poll (none across midnight).
  if (!isnan(lastDown) && down >= lastDown && up >= lastUp && now > lastMs) {
    const float s = (now - lastMs) / 1000.0f;
    net.downBps = (down - lastDown) * 8388608.0f / s;  // MB here is 2^20 bytes
    net.upBps = (up - lastUp) * 8388608.0f / s;
  }
  lastDown = down;
  lastUp = up;
  lastMs = now;
  net.todayDownMB = down;
  net.todayUpMB = up;
}

static void routerDevices() {
  String r;
  int code = soap("DeviceInfo", "GetAttachDevice2", "", r);
  if (code == 401 && routerLogin()) code = soap("DeviceInfo", "GetAttachDevice2", "", r);
  if (code != 0) return;
  net.nDevs = net.nWifi = net.nWired = 0;
  for (int at = r.indexOf("<Device>"); at >= 0 && net.nDevs < NET_DEVS; at = r.indexOf("<Device>", at + 8)) {
    const int end = r.indexOf("</Device>", at);
    NetDev& d = net.dev[net.nDevs++];
    snprintf(d.ip, sizeof d.ip, "%s", tag(r, "IP", at, end).c_str());
    String name = tag(r, "Name", at, end);
    const String link = tag(r, "ConnectionType", at, end);
    snprintf(d.link, sizeof d.link, "%s", link.c_str());
    const bool wired = link.equalsIgnoreCase("wired");
    (wired ? net.nWired : net.nWifi)++;
    d.signal = wired ? -1 : int8_t(tag(r, "SignalStrength", at, end).toInt());
    d.queries = 0;
    for (int i = 0; i < nClients; i++)
      if (!strcmp(clients[i].ip, d.ip)) {
        d.queries = clients[i].count;
        if (!name.length() || name == "--") name = clients[i].name;  // the router didn't learn a name; Pi-hole may have
      }
    snprintf(d.name, sizeof d.name, "%s", name.length() ? name.c_str() : d.ip);
  }
  std::sort(net.dev, net.dev + net.nDevs, [](const NetDev& a, const NetDev& b) {
    return a.queries != b.queries ? a.queries > b.queries : strcasecmp(a.name, b.name) < 0;
  });
}

static void routerStep(uint32_t now) {
  static uint32_t trafficAt = 0, devAt = 0;
  static bool devShown = false;
  const bool traffic = !trafficAt || now - trafficAt >= 30000;
  const bool devs = wantDevs && (!devShown || now - devAt >= 30000);
  devShown = wantDevs;
  if (!traffic && !devs) return;
  if (loggedIn || routerLogin()) {
    if (traffic) { trafficAt = now; routerTraffic(); }
    if (devs) { devAt = now; routerDevices(); }
  } else {
    trafficAt = now;  // try again in 30 s
  }
  rHttp.end();
  rNet.stop();  // free the TLS buffers between rounds
  publish();
}

// ---------- the task ----------
static void task(void*) {
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
    const uint32_t now = millis();
    if (*JELLYFIN_URL && *JELLYFIN_KEY) jellyfinStep(now);
    if (nPis) piholeStep(now);
    if (*ROUTER_HOST && *ROUTER_PASSWORD) routerStep(now);
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

void servicesBegin() {
  pis = (PiHole*)ps_malloc(2 * sizeof(PiHole));
  if (*PIHOLE_URL) new (&pis[nPis++]) PiHole{PIHOLE_URL, PIHOLE_PASSWORD};
  if (*PIHOLE2_URL) new (&pis[nPis++]) PiHole{PIHOLE2_URL, PIHOLE2_PASSWORD};
  if (!(*JELLYFIN_URL && *JELLYFIN_KEY) && !nPis && !(*ROUTER_HOST && *ROUTER_PASSWORD)) return;
  picLock = xSemaphoreCreateMutex();
  rNet.setInsecure();
  static const char* keep[] = {"Set-Cookie"};
  rHttp.collectHeaders(keep, 1);
  xTaskCreatePinnedToCore(task, "services", 16384, nullptr, tskIDLE_PRIORITY, nullptr, 0);  // deep stack: TLS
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

void servicesWant(bool jellyfin, bool network, bool devices) {
  wantJf = jellyfin;
  wantNet = network;
  wantDevs = devices;
}

void servicesPause(int seconds) { pauseReq = seconds; }
