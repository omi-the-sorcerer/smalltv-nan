// SmallTV (normal, ESP8266): panel de consumos de NaN.
//
// Hermano de ../smalltv-pro (ESP32): mismo panel, misma web de ajustes y misma API local
// (/api/status, /api/settings, /api/action), así que comparten web/ y common/.
// Diferencias con la PRO:
//   - sin táctil: las páginas pasan solas (ajuste «rotate_s») o desde la web
//   - sin ranuras A/B: la actualización es la del ESP8266 (/update); si algo va mal, se
//     reflashea por el cable USB-C (lleva CH340)
//   - se dibuja directamente en la pantalla (no hay RAM para un búfer como en la PRO)

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <ESP8266mDNS.h>
#include <WiFiClientSecureBearSSL.h>
#include <EEPROM.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <time.h>
#include "secrets.h"
#include "root_ca.h"
#include "assets.h"

#ifndef FW_VERSION
#define FW_VERSION "dev"
#endif
#ifndef SMALLTV_MODEL
#define SMALLTV_MODEL "smalltv"
#endif

// ======================= ajustes (EEPROM) =======================

static const int PIN_BACKLIGHT = 5;  // invertido
static const uint32_t CFG_MAGIC = 0x4E414E31;  // "NAN1"

struct Settings {
  uint32_t magic;
  uint8_t bl, night_bl, night_from, night_to, rot, page0, warn_pct, bad_pct;
  uint8_t invert, night_en;
  uint16_t rotate_s, refresh_min;
  char api_key[100];  // vacía = la compilada en secrets.h
} S;

static void settingsDefaults() {
  memset(&S, 0, sizeof(S));
  S.magic = CFG_MAGIC;
  S.bl = 160; S.night_bl = 20; S.night_from = 23; S.night_to = 7;
  S.rot = 0; S.page0 = 0; S.warn_pct = 30; S.bad_pct = 10;
  S.invert = 1; S.night_en = 0;
  S.rotate_s = 20;  // sin táctil: por defecto pasa de página sola
  S.refresh_min = 5;
}
// Los ajustes van a partir del byte 512 de la EEPROM: si la pantalla tenía otro firmware (p. ej. uno que guarda
// su configuración al principio), al volver a él sigue intacta.
static const int CFG_OFFSET = 512;
static void settingsLoad() {
  EEPROM.begin(CFG_OFFSET + sizeof(Settings));
  EEPROM.get(CFG_OFFSET, S);
  if (S.magic != CFG_MAGIC) settingsDefaults();
  S.api_key[sizeof(S.api_key) - 1] = 0;
}
static void settingsSave() { EEPROM.put(CFG_OFFSET, S); EEPROM.commit(); }

static String apiKey() { return S.api_key[0] ? String(S.api_key) : String(NAN_API_KEY); }

// ======================= pantalla =======================

TFT_eSPI lcd;

// Paleta nan.builders (la misma que la PRO)
static constexpr uint32_t C_BG = 0x0B0B0C, C_SURFACE = 0x121214, C_TEXT = 0xFFFFFF, C_BODY = 0xC9C9CC,
                          C_MUTED = 0x9A9A9E, C_LINE = 0x353536, C_VIOLET = 0x7D39EB, C_VIOLET2 = 0x9B6BF0,
                          C_VIOLET_DIM = 0x2A1C40, C_WARN = 0xFF9A2D, C_BAD = 0xFF2D2D;

static uint16_t rgb(uint32_t c) { return lcd.color565((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF); }
static void setBacklight(uint8_t v) { analogWrite(PIN_BACKLIGHT, 255 - v); }

static bool timeValid() { return time(nullptr) > 1700000000; }
static bool nightNow() {
  if (!S.night_en || !timeValid()) return false;
  time_t t = time(nullptr);
  struct tm lt;
  localtime_r(&t, &lt);
  int h = lt.tm_hour;
  return S.night_from <= S.night_to ? (h >= S.night_from && h < S.night_to) : (h >= S.night_from || h < S.night_to);
}
static void applyBacklight() { setBacklight(nightNow() ? S.night_bl : S.bl); }

// ======================= datos NaN =======================

struct Usage {
  bool ok = false;
  float allowance = 0, used = 0, remaining = 0;
  bool frozen = false;
  time_t periodEnd = 0;
  float dayCredits[14] = {0};
  double dayTokens[14] = {0};
  time_t fetchedAt = 0;
  String err;
  int httpCode = 0;
  char dates[14][11] = {};
  float cacheHit = -1;
} usage;

String lastUrl;  // diagnóstico: la última URL pedida (sin la clave)
uint8_t page = 0;
static const uint8_t PAGES = 2;
uint32_t lastFetchMs = 0, lastPageMs = 0;
bool fetchRequested = true;

static int64_t daysFromCivil(int y, unsigned m, unsigned d) {  // H. Hinnant
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + (int64_t)doe - 719468;
}
static time_t parseIsoUtc(const char* s) {
  int Y, M, D, h = 0, mi = 0, se = 0;
  if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &mi, &se) < 3) return 0;
  return (time_t)(daysFromCivil(Y, M, D) * 86400 + h * 3600 + mi * 60 + se);
}
static String ymd(time_t t) {
  struct tm tmv;
  gmtime_r(&t, &tmv);
  char b[11];
  strftime(b, sizeof(b), "%Y-%m-%d", &tmv);
  return b;
}

static void fetchUsage() {
  lastFetchMs = millis();
  fetchRequested = false;
  if (WiFi.status() != WL_CONNECTED) { usage.err = "sin WiFi"; return; }
  if (!timeValid()) { usage.err = "sin hora (NTP)"; fetchRequested = true; return; }

  time_t now = time(nullptr);
  String days[14];
  for (int i = 0; i < 14; i++) days[i] = ymd(now - (time_t)(13 - i) * 86400);
  String url = "https://api.nan.builders/v1/usage?start_date=" + ymd(now - 14 * 86400) + "&end_date=" + days[13];

  // TLS con BearSSL: certificado raíz real (no setInsecure) y la hora ya puesta por NTP.
  // Si el servidor acepta fragmentos pequeños, se usan búferes de 4 KB (el ESP8266 va justo de RAM).
  BearSSL::X509List trust(ROOT_CA);
  BearSSL::WiFiClientSecure client;
  client.setTrustAnchors(&trust);
  client.setX509Time(now);
  if (client.probeMaxFragmentLength("api.nan.builders", 443, 4096)) client.setBufferSizes(4096, 512);
  client.setTimeout(15000);
  // Petición escrita a mano: el HTTPClient del ESP8266 añade «Content-Length: 0» a los GET
  // y la API de NaN los rechaza con 400 «Invalid request».
  String path = url.substring(url.indexOf('/', 8));
  lastUrl = url;
  if (!client.connect("api.nan.builders", 443)) { usage.err = "TLS: no conecta"; return; }
  client.print(String("GET ") + path + " HTTP/1.0\r\nHost: api.nan.builders\r\nUser-Agent: smalltv-nan\r\n"
               "Accept: application/json\r\nAuthorization: Bearer " + apiKey() + "\r\nConnection: close\r\n\r\n");
  String status = client.readStringUntil('\n');
  int code = status.length() > 12 ? status.substring(9, 12).toInt() : -1;
  usage.httpCode = code;
  while (client.connected() || client.available()) {  // cabeceras hasta la línea en blanco
    String h = client.readStringUntil('\n');
    if (h == "\r" || h.length() == 0) break;
  }
  if (code != 200) {
    usage.err = "HTTP " + String(code) + ": " + client.readString().substring(0, 120);
    client.stop();
    return;
  }

  JsonDocument filter;
  filter["credits"] = true;
  filter["totals"]["prompt_tokens"] = true;
  filter["totals"]["cached_tokens"] = true;
  filter["data"][0]["date"] = true;
  filter["data"][0]["credits"] = true;
  filter["data"][0]["total_tokens"] = true;
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, client, DeserializationOption::Filter(filter));
  client.stop();
  if (e) { usage.err = String("JSON ") + e.c_str(); return; }

  Usage u;
  JsonObject c = doc["credits"];
  u.allowance = (c["allowance"] | 0.0f) + (c["pack_credits"] | 0.0f);
  u.used = c["used"] | 0.0f;
  u.remaining = c["remaining"] | 0.0f;
  u.frozen = c["frozen"] | false;
  u.periodEnd = parseIsoUtc(c["period_end"] | "");
  double pt = doc["totals"]["prompt_tokens"] | 0.0, ct = doc["totals"]["cached_tokens"] | 0.0;
  u.cacheHit = pt > 0 ? (float)(ct / pt) : -1;
  for (JsonObject row : doc["data"].as<JsonArray>()) {
    const char* d = row["date"] | "";
    for (int i = 0; i < 14; i++) {
      if (days[i] == d) {
        u.dayCredits[i] += row["credits"] | 0.0f;
        u.dayTokens[i] += row["total_tokens"] | 0.0;
        break;
      }
    }
  }
  for (int i = 0; i < 14; i++) strlcpy(u.dates[i], days[i].c_str(), sizeof(u.dates[i]));
  u.ok = true;
  u.fetchedAt = now;
  u.httpCode = code;
  usage = u;
  Serial.printf("[nan] ok: restante %.1f / %.0f · heap %u\n", u.remaining, u.allowance, ESP.getFreeHeap());
}

// ======================= dibujo (mismo diseño que la PRO) =======================

static String fmtInt(double v) {
  long long n = llround(v);
  bool neg = n < 0;
  if (neg) n = -n;
  String s = String((long)(n % 1000));
  while (n >= 1000) {
    n /= 1000;
    while (s.length() % 4 != 3) s = "0" + s;
    s = String((long)(n % 1000)) + "." + s;
  }
  return neg ? "-" + s : s;
}
static String fmtNum(double n) {  // 1,2 G / 428 M / 12,5 k
  const double div[] = {1e9, 1e6, 1e3};
  const char* suf[] = {"G", "M", "k"};
  for (int i = 0; i < 3; i++) {
    if (fabs(n) >= div[i]) {
      double v = n / div[i];
      String s = v < 100 ? String(v, 1) : String((long)llround(v));
      s.replace(".", ",");
      return s + " " + suf[i];
    }
  }
  return String((long)llround(n));
}

static void fillRect(int x, int y, int w, int h, uint32_t c) { lcd.fillRect(x, y, w, h, rgb(c)); }
static void drawRect(int x, int y, int w, int h, uint32_t c) { lcd.drawRect(x, y, w, h, rgb(c)); }
static void hline(int x, int y, int w, uint32_t c) { lcd.drawFastHLine(x, y, w, rgb(c)); }
static void vline(int x, int y, int h, uint32_t c) { lcd.drawFastVLine(x, y, h, rgb(c)); }

static void text(const uint8_t* font, const String& s, int x, int y, uint32_t color, uint8_t datum) {
  lcd.loadFont(font);
  lcd.setTextColor(rgb(color), rgb(C_BG));  // fuente suavizada: se funde con el fondo del panel
  lcd.setTextDatum(datum);
  lcd.drawString(s, x, y);
}

static void drawHeader(const char* tag) {
  lcd.setSwapBytes(true);  // el wordmark está en RGB565 nativo
  lcd.pushImage(12, 12, WORDMARK_W, WORDMARK_H, WORDMARK);
  lcd.setSwapBytes(false);
  text(FONT_MONO_11, tag, 228, 20, C_MUTED, MR_DATUM);
  hline(12, 36, 216, C_LINE);
}

static void drawUsage() {
  const int W = 240, P = 12;
  drawHeader("// usage");
  if (!usage.ok) {
    text(FONT_MONO_11, "01  cargando...", P, 50, C_VIOLET2, TL_DATUM);
    if (usage.err.length()) text(FONT_MONO_10, usage.err, P, 70, C_MUTED, TL_DATUM);
    return;
  }
  float frac = usage.allowance > 0 ? usage.remaining / usage.allowance : 0;
  uint32_t accent = frac * 100 > S.warn_pct ? C_VIOLET : frac * 100 > S.bad_pct ? C_WARN : C_BAD;
  if (usage.frozen) accent = C_BAD;
  uint32_t accent2 = accent == C_VIOLET ? C_VIOLET2 : accent;

  text(FONT_MONO_11, "01  créditos", P, 44, accent2, TL_DATUM);
  text(FONT_NUM_BIG, fmtInt(usage.remaining), P - 2, 54, C_TEXT, TL_DATUM);

  text(FONT_MONO_10, "caché 15d", W - P, 46, C_VIOLET2, TR_DATUM);
  if (usage.cacheHit >= 0) {
    String v = usage.cacheHit >= 0.9995f ? String("100") : String(usage.cacheHit * 100, 1);
    v.replace(".", ",");
    text(FONT_NUM_28, v, W - P - 9, 88, C_TEXT, R_BASELINE);
    text(FONT_MONO_11, "%", W - P, 88, C_MUTED, R_BASELINE);
  } else {
    text(FONT_NUM_28, "-", W - P, 88, C_MUTED, R_BASELINE);
  }
  text(FONT_MONO_11, "/ " + fmtInt(usage.allowance), W - P, 104, C_MUTED, R_BASELINE);

  int bx0 = P, by0 = 112, bw = W - 2 * P, bh = 7;
  fillRect(bx0, by0, bw, bh, C_SURFACE);
  drawRect(bx0, by0, bw, bh, C_LINE);
  fillRect(bx0, by0, max(2, (int)lroundf(bw * constrain(frac, 0.f, 1.f))), bh, accent);

  time_t now = time(nullptr);
  float daysLeft = max(0.01f, (float)(usage.periodEnd - now) / 86400.f);
  static const char* meses[] = {"ene", "feb", "mar", "abr", "may", "jun", "jul", "ago", "sep", "oct", "nov", "dic"};
  struct tm pe;
  localtime_r(&usage.periodEnd, &pe);
  String line = "~" + fmtInt(usage.remaining / daysLeft) + "/día · renueva " + String(pe.tm_mday) + " " + meses[pe.tm_mon];
  text(FONT_MONO_10, line, P, 124, C_BODY, TL_DATUM);
  hline(P, 142, W - 2 * P, C_LINE);

  vline(W / 2, 148, 43, C_LINE);
  struct Col { int x; const char* label; int idx; } cols[] = {{P, "02  hoy", 13}, {W / 2 + 10, "03  ayer", 12}};
  for (auto& col : cols) {
    text(FONT_MONO_10, col.label, col.x, 148, C_VIOLET2, TL_DATUM);
    String v = fmtInt(usage.dayCredits[col.idx]);
    text(FONT_NUM_MED, v, col.x, 159, C_TEXT, TL_DATUM);
    int tw = lcd.textWidth(v);
    text(FONT_MONO_10, "cr", col.x + tw + 4, 177, C_MUTED, L_BASELINE);
    text(FONT_MONO_10, fmtNum(usage.dayTokens[col.idx]) + "tok", col.x, 182, C_MUTED, TL_DATUM);
  }
  hline(P, 198, W - 2 * P, C_LINE);

  text(FONT_MONO_10, "$ tail -14d", P, 201, C_MUTED, TL_DATUM);
  struct tm ft;
  localtime_r(&usage.fetchedAt, &ft);
  char hm[16];
  strftime(hm, sizeof(hm), "act. %H:%M", &ft);
  text(FONT_MONO_10, hm, W - P, 201, C_MUTED, TR_DATUM);
  float mx = 0;
  for (float v : usage.dayCredits) mx = max(mx, v);
  if (mx <= 0) mx = 1;
  const int base = 233, hmax = 16, gap = 2;
  float bwf = (W - 2 * P - 13 * gap) / 14.0f;
  for (int i = 0; i < 14; i++) {
    float v = usage.dayCredits[i];
    int h = max(1, (int)lroundf(hmax * v / mx));
    int xa = lroundf(P + i * (bwf + gap)), xb = lroundf(P + i * (bwf + gap) + bwf);
    fillRect(xa, base - h + 1, xb - xa, h, i == 13 ? accent : (v > 0 ? C_VIOLET_DIM : C_LINE));
  }
}

static void drawSystem() {
  const int P = 12;
  drawHeader("// system");
  int y = 46;
  auto row = [&](const char* k, const String& v) {
    text(FONT_MONO_10, k, P, y, C_VIOLET2, TL_DATUM);
    text(FONT_MONO_10, v, 228, y, C_BODY, TR_DATUM);
    y += 17;
  };
  row("fw", FW_VERSION);
  row("modelo", "SmallTV (ESP8266)");
  row("ip", WiFi.localIP().toString());
  row("wifi", String(WiFi.RSSI()) + " dBm");
  row("uptime", String(millis() / 60000) + " min");
  row("heap", String(ESP.getFreeHeap() / 1024) + " KB");
  row("api", usage.ok ? String("ok ") + usage.httpCode : (usage.err.length() ? usage.err : String("-")));
  hline(P, 190, 216, C_LINE);
  text(FONT_MONO_10, "ajustes: http://" + WiFi.localIP().toString(), P, 198, C_MUTED, TL_DATUM);
  text(FONT_MONO_10, "las páginas pasan solas", P, 214, C_MUTED, TL_DATUM);
}

static void render() {
  lcd.fillScreen(rgb(C_BG));
  if (page == 0) drawUsage(); else drawSystem();
}

// ======================= HTTP (misma API que la PRO) =======================

ESP8266WebServer server(80);
ESP8266HTTPUpdateServer updater;

static void handleIndex() {
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html; charset=utf-8", (PGM_P)WEB_INDEX_GZ, sizeof(WEB_INDEX_GZ));
}

static void settingsJson(JsonObject o) {
  o["bl"] = S.bl; o["invert"] = (bool)S.invert; o["rot"] = S.rot; o["page0"] = S.page0; o["rotate_s"] = S.rotate_s;
  o["night_en"] = (bool)S.night_en; o["night_bl"] = S.night_bl; o["night_from"] = S.night_from; o["night_to"] = S.night_to;
  o["refresh_min"] = S.refresh_min; o["warn_pct"] = S.warn_pct; o["bad_pct"] = S.bad_pct;
  String k = apiKey();
  o["key_src"] = S.api_key[0] ? "web" : "firmware";
  o["key_tail"] = k.length() > 4 ? k.substring(k.length() - 4) : "";
}

static void handleApiStatus() {
  JsonDocument d;
  d["fw"] = FW_VERSION;
  d["model"] = SMALLTV_MODEL;
  d["ip"] = WiFi.localIP().toString();
  d["rssi"] = WiFi.RSSI();
  d["uptime_s"] = millis() / 1000;
  d["heap"] = ESP.getFreeHeap();
  d["reset"] = ESP.getResetReason();
  d["last_url"] = lastUrl;
  d["time"] = (long)time(nullptr);
  d["page"] = page;
  d["night"] = nightNow();
  settingsJson(d["settings"].to<JsonObject>());
  JsonObject u = d["usage"].to<JsonObject>();
  u["ok"] = usage.ok; u["err"] = usage.err; u["http"] = usage.httpCode;
  u["remaining"] = usage.remaining; u["allowance"] = usage.allowance; u["used"] = usage.used;
  u["cache_hit"] = usage.cacheHit;
  u["frozen"] = usage.frozen; u["period_end"] = (long)usage.periodEnd; u["fetched_at"] = (long)usage.fetchedAt;
  JsonArray days = u["days"].to<JsonArray>();
  for (int i = 0; i < 14; i++) {
    JsonObject x = days.add<JsonObject>();
    x["d"] = usage.dates[i]; x["c"] = usage.dayCredits[i]; x["t"] = usage.dayTokens[i];
  }
  String out;
  serializeJson(d, out);
  server.send(200, "application/json", out);
}

static void handleApiSettings() {
  auto has = [](const char* k) { return server.hasArg(k); };
  auto num = [](const char* k, long lo, long hi) { return constrain(server.arg(k).toInt(), lo, hi); };
  bool redraw = false, fetch = false;
  if (has("bl"))          S.bl = num("bl", 0, 255);
  if (has("night_en"))    S.night_en = server.arg("night_en") == "1";
  if (has("night_bl"))    S.night_bl = num("night_bl", 0, 255);
  if (has("night_from"))  S.night_from = num("night_from", 0, 23);
  if (has("night_to"))    S.night_to = num("night_to", 0, 23);
  if (has("invert"))      { S.invert = server.arg("invert") == "1"; lcd.invertDisplay(S.invert); }
  if (has("rot"))         { S.rot = num("rot", 0, 3); lcd.setRotation(S.rot); redraw = true; }
  if (has("page0"))       { S.page0 = num("page0", 0, PAGES - 1); page = S.page0; redraw = true; }
  if (has("rotate_s"))    { S.rotate_s = num("rotate_s", 0, 3600); lastPageMs = millis(); }
  if (has("refresh_min")) S.refresh_min = num("refresh_min", 1, 120);
  if (has("warn_pct"))    { S.warn_pct = num("warn_pct", 0, 100); redraw = true; }
  if (has("bad_pct"))     { S.bad_pct = num("bad_pct", 0, 100); redraw = true; }
  if (has("api_key"))     { String k = server.arg("api_key"); k.trim(); strlcpy(S.api_key, k.c_str(), sizeof(S.api_key)); fetch = true; }
  settingsSave();
  applyBacklight();
  if (redraw) render();
  if (fetch) fetchRequested = true;
  JsonDocument d;
  settingsJson(d.to<JsonObject>());
  String out;
  serializeJson(d, out);
  server.send(200, "application/json", out);
}

static void handleApiAction() {
  String a = server.arg("do");
  if (a == "refresh") { fetchRequested = true; lastFetchMs = 0; }
  else if (a == "page") { page = (page + 1) % PAGES; lastPageMs = millis(); render(); }
  else if (a == "restart") { server.send(200, "text/plain", "ok\n"); delay(300); ESP.restart(); }
  else if (a == "revert") { server.send(400, "text/plain", "la SmallTV normal no tiene ranuras A/B: se recupera por el cable USB-C\n"); return; }
  else { server.send(400, "text/plain", "acción desconocida\n"); return; }
  server.send(200, "text/plain", "ok\n");
}

// ======================= setup/loop =======================

void setup() {
  Serial.begin(115200);
  Serial.printf("\n[nan] fw %s (%s), reset: %s\n", FW_VERSION, SMALLTV_MODEL, ESP.getResetReason().c_str());
  settingsLoad();
  page = S.page0;

  // Red y HTTP antes que la pantalla: si la pantalla falla, la actualización sigue viva.
  WiFi.mode(WIFI_STA);
  WiFi.hostname("smalltv");
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");

  server.on("/", HTTP_GET, handleIndex);
  server.on("/api/status", HTTP_GET, handleApiStatus);
  server.on("/api/settings", HTTP_POST, handleApiSettings);
  server.on("/api/action", HTTP_POST, handleApiAction);
  updater.setup(&server, "/update");
  server.begin();

  analogWriteRange(255);
  pinMode(PIN_BACKLIGHT, OUTPUT);
  setBacklight(0);
  lcd.init();
  lcd.setRotation(S.rot);
  lcd.invertDisplay(S.invert);
  lcd.fillScreen(rgb(C_BG));
  drawHeader("// boot");
  text(FONT_MONO_11, "conectando a la WiFi...", 12, 50, C_VIOLET2, TL_DATUM);
  applyBacklight();
}

void loop() {
  static bool mdnsUp = false;
  uint32_t now = millis();
  bool wifi = WiFi.status() == WL_CONNECTED;
  if (wifi && !mdnsUp) {
    mdnsUp = MDNS.begin("smalltv");
    Serial.printf("[nan] IP %s\n", WiFi.localIP().toString().c_str());
    render();
  }
  if (mdnsUp) MDNS.update();
  server.handleClient();

  if (wifi && (fetchRequested ? now - lastFetchMs > 3000 : now - lastFetchMs > S.refresh_min * 60000UL)) {
    fetchUsage();
    render();
  }
  static uint32_t lastRender = 0;
  if (now - lastRender > 60000) { lastRender = now; render(); applyBacklight(); }
  if (S.rotate_s && now - lastPageMs > S.rotate_s * 1000UL) { lastPageMs = now; page = (page + 1) % PAGES; render(); }
  delay(2);
}
