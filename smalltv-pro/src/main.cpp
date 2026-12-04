// SmallTV-PRO: firmware propio.
//
// SEGURIDAD (fase 1, no tocar a la ligera):
//   El firmware original de GeekMagic vive intacto en el otro slot OTA (app0).
//   - GET /revert                      -> vuelve al original
//   - 3 arranques sin llegar a estable -> vuelve al original (WiFi + 60 s = estable)
//     (desenchufar/enchufar 3 veces rápido sirve de botón del pánico)
//   - sin WiFi a los 90 s              -> vuelve al original
//   - /update se niega a pisar el original (usar ~/.local/bin/smalltv-deploy)
//   No toca la NVS del original (namespace propio) ni monta spiffs (fotos).
//
// PANTALLA (fase 2): panel de consumo de NaN (api.nan.builders/v1/usage).
//   Táctil (GPIO32): toque corto = cambiar página; largo (>1,5 s) = refrescar.
//   GET /cfg?invert=0|1&rot=0..3&bl=0..255  (se guarda)   GET /refresh

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <LovyanGFX.hpp>
#include <time.h>
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_spi_flash.h"
#include "secrets.h"
#include "root_ca.h"
#include "assets.h"

#ifndef FW_VERSION
#define FW_VERSION "dev"
#endif

// ======================= seguridad =======================

static const uint8_t  MAX_BOOTS       = 3;
static const uint32_t STABLE_AFTER_MS = 60000;
static const uint32_t WIFI_TIMEOUT_MS = 90000;

Preferences prefs;
WebServer server(80);
const esp_partition_t* running = nullptr;
const esp_partition_t* fallback = nullptr;
uint8_t bootCount = 0;
bool stable = false;
bool updating = false;
String updateError;

static String partInfo(const esp_partition_t* p) {
  if (!p) return "null";
  esp_app_desc_t d;
  String s = String("{\"label\":\"") + p->label + "\",\"addr\":\"0x" + String(p->address, HEX) + "\"";
  if (esp_ota_get_partition_description(p, &d) == ESP_OK) {
    s += String(",\"project\":\"") + d.project_name + "\",\"version\":\"" + d.version +
         "\",\"date\":\"" + d.date + "\",\"idf\":\"" + d.idf_ver + "\"";
  } else {
    s += ",\"valid\":false";
  }
  return s + "}";
}

static void revertToStock(const char* why) {
  prefs.putString("last_revert", why);
  prefs.putUChar("boots", 0);
  Serial.printf("[safe] volviendo al original (%s)\n", why);
  esp_err_t e = esp_ota_set_boot_partition(fallback);
  if (e != ESP_OK) {
    prefs.putString("last_revert", String(why) + ":FAILED:" + esp_err_to_name(e));
    Serial.printf("[safe] ERROR set_boot_partition: %s\n", esp_err_to_name(e));
    return;
  }
  delay(300);
  ESP.restart();
}

// ======================= pantalla =======================

static const int PIN_BACKLIGHT = 25;   // invertido
static const int BL_CHANNEL = 1;
static const int PIN_TOUCH = 32;       // T9

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789 _panel;
  lgfx::Bus_SPI _bus;
 public:
  LGFX() {
    auto b = _bus.config();
    b.spi_host = VSPI_HOST;
    b.spi_mode = 3;               // sin CS -> modo 3
    b.freq_write = 40000000;
    b.freq_read = 16000000;
    b.spi_3wire = false;
    b.use_lock = true;
    b.dma_channel = SPI_DMA_CH_AUTO;
    b.pin_sclk = 18;
    b.pin_mosi = 23;
    b.pin_miso = -1;
    b.pin_dc = 2;
    _bus.config(b);
    _panel.setBus(&_bus);
    auto p = _panel.config();
    p.pin_cs = -1;
    p.pin_rst = 4;
    p.pin_busy = -1;
    p.panel_width = 240;
    p.panel_height = 240;
    p.memory_width = 240;
    p.memory_height = 320;
    p.offset_x = 0;
    p.offset_y = 0;
    p.offset_rotation = 0;
    p.readable = false;
    p.invert = true;
    p.rgb_order = false;
    p.dlen_16bit = false;
    p.bus_shared = false;
    _panel.config(p);
    setPanel(&_panel);
  }
};

LGFX lcd;
LGFX_Sprite spr(&lcd);
bool sprOk = false;

// Paleta nan.builders (:root) en RGB888
static constexpr uint32_t C_BG = 0x0B0B0C, C_SURFACE = 0x121214, C_TEXT = 0xFFFFFF, C_BODY = 0xC9C9CC,
                          C_MUTED = 0x9A9A9E, C_LINE = 0x353536, C_VIOLET = 0x7D39EB, C_VIOLET2 = 0x9B6BF0,
                          C_VIOLET_DIM = 0x2A1C40, C_WARN = 0xFF9A2D, C_BAD = 0xFF2D2D;

static void setBacklight(uint8_t v) { ledcWrite(BL_CHANNEL, 255 - v); }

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
  float cacheHit = -1;  // cached_tokens / prompt_tokens de los últimos 15 días (-1 = sin datos)
} usage;

uint8_t page = 0;
static const uint8_t PAGES = 2;
uint32_t lastFetchMs = 0, lastPageMs = 0;
bool fetchRequested = true;

// ---- ajustes editables desde la web (namespace propio "smalltv") ----
Preferences cfg;
struct Settings {
  uint8_t bl = 160, night_bl = 20, night_from = 23, night_to = 7, rot = 0, page0 = 0, warn_pct = 30, bad_pct = 10;
  bool invert = true, night_en = false;
  uint16_t rotate_s = 0, refresh_min = 5;
  String api_key;  // vacía = la compilada en secrets.h
} S;

static void loadSettings() {
  cfg.begin("smalltv", false);
  S.bl = cfg.getUChar("bl", prefs.getUChar("bl", 160));          // migra los de la 0.4
  S.invert = cfg.getBool("invert", prefs.getBool("invert", true));
  S.rot = cfg.getUChar("rot", prefs.getUChar("rot", 0));
  S.night_en = cfg.getBool("night_en", false);
  S.night_bl = cfg.getUChar("night_bl", 20);
  S.night_from = cfg.getUChar("night_from", 23);
  S.night_to = cfg.getUChar("night_to", 7);
  S.page0 = cfg.getUChar("page0", 0);
  S.rotate_s = cfg.getUShort("rotate_s", 0);
  S.refresh_min = cfg.getUShort("refresh_min", 5);
  S.warn_pct = cfg.getUChar("warn_pct", 30);
  S.bad_pct = cfg.getUChar("bad_pct", 10);
  S.api_key = cfg.getString("api_key", "");
}

static String apiKey() { return S.api_key.length() ? S.api_key : String(NAN_API_KEY); }

static bool timeValid();
static bool nightNow() {
  if (!S.night_en || !timeValid()) return false;
  time_t t = time(nullptr);
  struct tm lt;
  localtime_r(&t, &lt);
  int h = lt.tm_hour;
  return S.night_from <= S.night_to ? (h >= S.night_from && h < S.night_to) : (h >= S.night_from || h < S.night_to);
}
static void applyBacklight() { setBacklight(nightNow() ? S.night_bl : S.bl); }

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

static bool timeValid() { return time(nullptr) > 1700000000; }

static void fetchUsage() {
  lastFetchMs = millis();
  fetchRequested = false;
  if (WiFi.status() != WL_CONNECTED) { usage.err = "sin WiFi"; return; }
  if (!timeValid()) { usage.err = "sin hora (NTP)"; fetchRequested = true; return; }

  time_t now = time(nullptr);
  String days[14];
  for (int i = 0; i < 14; i++) days[i] = ymd(now - (time_t)(13 - i) * 86400);
  // 15 días: las barras usan los 14 últimos; la caché, el total de los 15.
  String url = "https://api.nan.builders/v1/usage?start_date=" + ymd(now - 14 * 86400) + "&end_date=" + days[13];

  WiFiClientSecure client;
  client.setCACert(ROOT_CA);
  client.setTimeout(15);
  HTTPClient http;
  http.useHTTP10(true);  // sin chunked: podemos parsear el stream directamente
  http.setTimeout(15000);
  if (!http.begin(client, url)) { usage.err = "begin"; return; }
  http.addHeader("Authorization", "Bearer " + apiKey());
  int code = http.GET();
  usage.httpCode = code;
  if (code != 200) {
    usage.err = "HTTP " + String(code);
    http.end();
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
  DeserializationError e = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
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
  Serial.printf("[nan] ok: restante %.1f / %.0f\n", u.remaining, u.allowance);
}

// ======================= dibujo =======================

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

// Se dibuja por franjas de BAND_H px (no hay RAM contigua para 240x240x16).
// Todas las coordenadas son de pantalla; OY es el origen de la franja actual.
static const int BAND_H = 80;
int OY = 0;
static void fillRect(int x, int y, int w, int h, uint32_t c) { spr.fillRect(x, y - OY, w, h, c); }
static void drawRect(int x, int y, int w, int h, uint32_t c) { spr.drawRect(x, y - OY, w, h, c); }
static void hline(int x, int y, int w, uint32_t c) { spr.drawFastHLine(x, y - OY, w, c); }
static void vline(int x, int y, int h, uint32_t c) { spr.drawFastVLine(x, y - OY, h, c); }

static void text(const uint8_t* font, const String& s, int x, int y, uint32_t color, textdatum_t datum) {
  spr.loadFont(font);
  spr.setTextColor(color);  // sin fondo: no tapa lo que hay encima (el sprite ya está pintado de C_BG)
  spr.setTextDatum(datum);
  spr.drawString(s, x, y - OY);
}

static void drawHeader(const char* tag) {
  spr.pushImage(12, 12 - OY, WORDMARK_W, WORDMARK_H, (const lgfx::rgb565_t*)WORDMARK);
  text(FONT_MONO_11, tag, 228, 20, C_MUTED, textdatum_t::middle_right);
  hline(12, 36, 216, C_LINE);
}

static void drawUsage() {
  const int W = 240, P = 12;
  drawHeader("// usage");
  if (!usage.ok) {
    text(FONT_MONO_11, "01  cargando…", P, 50, C_VIOLET2, textdatum_t::top_left);
    if (usage.err.length()) text(FONT_MONO_10, usage.err, P, 70, C_MUTED, textdatum_t::top_left);
    return;
  }
  float frac = usage.allowance > 0 ? usage.remaining / usage.allowance : 0;
  uint32_t accent = frac * 100 > S.warn_pct ? C_VIOLET : frac * 100 > S.bad_pct ? C_WARN : C_BAD;
  if (usage.frozen) accent = C_BAD;
  uint32_t accent2 = accent == C_VIOLET ? C_VIOLET2 : accent;

  text(FONT_MONO_11, "01  créditos", P, 44, accent2, textdatum_t::top_left);
  text(FONT_NUM_BIG, fmtInt(usage.remaining), P - 2, 54, C_TEXT, textdatum_t::top_left);

  // Columna derecha: caché (15 días) justo encima de "/ 7.000".
  text(FONT_MONO_10, "caché 15d", W - P, 46, C_VIOLET2, textdatum_t::top_right);
  if (usage.cacheHit >= 0) {
    String v = usage.cacheHit >= 0.9995f ? String("100") : String(usage.cacheHit * 100, 1);
    v.replace(".", ",");
    text(FONT_NUM_28, v, W - P - 9, 88, C_TEXT, textdatum_t::baseline_right);
    text(FONT_MONO_11, "%", W - P, 88, C_MUTED, textdatum_t::baseline_right);
  } else {
    text(FONT_NUM_28, "-", W - P, 88, C_MUTED, textdatum_t::baseline_right);
  }
  text(FONT_MONO_11, "/ " + fmtInt(usage.allowance), W - P, 104, C_MUTED, textdatum_t::baseline_right);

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
  text(FONT_MONO_10, line, P, 124, C_BODY, textdatum_t::top_left);
  hline(P, 142, W - 2 * P, C_LINE);

  // 02 hoy / 03 ayer
  vline(W / 2, 148, 43, C_LINE);
  struct Col { int x; const char* label; int idx; } cols[] = {{P, "02  hoy", 13}, {W / 2 + 10, "03  ayer", 12}};
  for (auto& col : cols) {
    text(FONT_MONO_10, col.label, col.x, 148, C_VIOLET2, textdatum_t::top_left);
    String v = fmtInt(usage.dayCredits[col.idx]);
    text(FONT_NUM_MED, v, col.x, 159, C_TEXT, textdatum_t::top_left);
    int tw = spr.textWidth(v);
    text(FONT_MONO_10, "cr", col.x + tw + 4, 177, C_MUTED, textdatum_t::baseline_left);
    text(FONT_MONO_10, fmtNum(usage.dayTokens[col.idx]) + "tok", col.x, 182, C_MUTED, textdatum_t::top_left);
  }
  hline(P, 198, W - 2 * P, C_LINE);

  // últimos 14 días
  text(FONT_MONO_10, "$ tail -14d", P, 201, C_MUTED, textdatum_t::top_left);
  struct tm ft;
  localtime_r(&usage.fetchedAt, &ft);
  char hm[16];
  strftime(hm, sizeof(hm), "act. %H:%M", &ft);
  text(FONT_MONO_10, hm, W - P, 201, C_MUTED, textdatum_t::top_right);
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
    text(FONT_MONO_10, k, P, y, C_VIOLET2, textdatum_t::top_left);
    text(FONT_MONO_10, v, 228, y, C_BODY, textdatum_t::top_right);
    y += 17;
  };
  row("fw", FW_VERSION);
  row("slot", String(running->label) + " (orig: " + fallback->label + ")");
  row("ip", WiFi.localIP().toString());
  row("wifi", String(WiFi.RSSI()) + " dBm");
  row("uptime", String(millis() / 60000) + " min");
  row("heap", String(ESP.getFreeHeap() / 1024) + " KB");
  row("api", usage.ok ? String("ok ") + usage.httpCode : (usage.err.length() ? usage.err : String("-")));
  row("revert", prefs.getString("last_revert", "-"));
  hline(P, 190, 216, C_LINE);
  text(FONT_MONO_10, "toque: página", P, 198, C_MUTED, textdatum_t::top_left);
  text(FONT_MONO_10, "largo: refrescar", P, 214, C_MUTED, textdatum_t::top_left);
}

static void render() {
  if (!sprOk) return;
  for (OY = 0; OY < 240; OY += BAND_H) {
    spr.fillScreen(C_BG);
    if (page == 0) drawUsage(); else drawSystem();
    spr.pushSprite(0, OY);
  }
  OY = 0;
}

// ======================= táctil =======================

uint16_t touchBase = 0;
static void touchCalibrate() {
  uint32_t acc = 0;
  for (int i = 0; i < 16; i++) { acc += touchRead(PIN_TOUCH); delay(5); }
  touchBase = acc / 16;
  Serial.printf("[touch] base %u\n", touchBase);
}

static void touchPoll() {
  static bool down = false;
  static uint32_t since = 0, lastSample = 0;
  static bool longDone = false;
  uint32_t now = millis();
  if (now - lastSample < 30) return;
  lastSample = now;
  uint16_t v = touchRead(PIN_TOUCH);
  bool pressed = touchBase && v < touchBase * 0.7f;
  if (pressed && !down) { down = true; since = now; longDone = false; }
  else if (pressed && down && !longDone && now - since > 1500) {
    longDone = true;
    fetchRequested = true;
  } else if (!pressed && down) {
    down = false;
    if (!longDone && now - since > 40) { page = (page + 1) % PAGES; lastPageMs = now; render(); }
  }
}

// ======================= HTTP =======================

static void handleIndex() {
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html; charset=utf-8", (const char*)WEB_INDEX_GZ, sizeof(WEB_INDEX_GZ));
}

static void settingsJson(JsonObject o) {
  o["bl"] = S.bl; o["invert"] = S.invert; o["rot"] = S.rot; o["page0"] = S.page0; o["rotate_s"] = S.rotate_s;
  o["night_en"] = S.night_en; o["night_bl"] = S.night_bl; o["night_from"] = S.night_from; o["night_to"] = S.night_to;
  o["refresh_min"] = S.refresh_min; o["warn_pct"] = S.warn_pct; o["bad_pct"] = S.bad_pct;
  String k = apiKey();
  o["key_src"] = S.api_key.length() ? "web" : "firmware";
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
  d["stable"] = stable;
  d["boot_count"] = bootCount;
  d["last_revert"] = prefs.getString("last_revert", "");
  d["running"] = running->label;
  d["fallback"] = fallback->label;
  esp_app_desc_t ad;
  d["fallback_ver"] = esp_ota_get_partition_description(fallback, &ad) == ESP_OK ? String(ad.idf_ver) : String("?");
  d["touch_base"] = touchBase;
  d["touch_now"] = touchRead(PIN_TOUCH);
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
  if (has("bl"))          { S.bl = num("bl", 0, 255); cfg.putUChar("bl", S.bl); }
  if (has("night_en"))    { S.night_en = server.arg("night_en") == "1"; cfg.putBool("night_en", S.night_en); }
  if (has("night_bl"))    { S.night_bl = num("night_bl", 0, 255); cfg.putUChar("night_bl", S.night_bl); }
  if (has("night_from"))  { S.night_from = num("night_from", 0, 23); cfg.putUChar("night_from", S.night_from); }
  if (has("night_to"))    { S.night_to = num("night_to", 0, 23); cfg.putUChar("night_to", S.night_to); }
  if (has("invert"))      { S.invert = server.arg("invert") == "1"; cfg.putBool("invert", S.invert); lcd.invertDisplay(S.invert); }
  if (has("rot"))         { S.rot = num("rot", 0, 3); cfg.putUChar("rot", S.rot); lcd.setRotation(S.rot); redraw = true; }
  if (has("page0"))       { S.page0 = num("page0", 0, PAGES - 1); cfg.putUChar("page0", S.page0); page = S.page0; redraw = true; }
  if (has("rotate_s"))    { S.rotate_s = num("rotate_s", 0, 3600); cfg.putUShort("rotate_s", S.rotate_s); lastPageMs = millis(); }
  if (has("refresh_min")) { S.refresh_min = num("refresh_min", 1, 120); cfg.putUShort("refresh_min", S.refresh_min); }
  if (has("warn_pct"))    { S.warn_pct = num("warn_pct", 0, 100); cfg.putUChar("warn_pct", S.warn_pct); redraw = true; }
  if (has("bad_pct"))     { S.bad_pct = num("bad_pct", 0, 100); cfg.putUChar("bad_pct", S.bad_pct); redraw = true; }
  if (has("api_key"))     { S.api_key = server.arg("api_key"); S.api_key.trim(); cfg.putString("api_key", S.api_key); fetch = true; }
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
  else if (a == "revert") { server.send(200, "text/plain", "ok\n"); delay(500); revertToStock("web"); return; }
  else { server.send(400, "text/plain", "acción desconocida\n"); return; }
  server.send(200, "text/plain", "ok\n");
}

static void handleRoot() {
  String s = "{";
  s += "\"fw\":\"" FW_VERSION "\",";
  s += "\"uptime_s\":" + String(millis() / 1000) + ",";
  s += "\"stable\":" + String(stable ? "true" : "false") + ",";
  s += "\"boot_count\":" + String(bootCount) + ",";
  s += "\"last_revert\":\"" + prefs.getString("last_revert", "") + "\",";
  s += "\"heap\":" + String(ESP.getFreeHeap()) + ",";
  s += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  s += "\"flash_size\":" + String(ESP.getFlashChipSize()) + ",";
  s += "\"display\":" + String(sprOk ? "true" : "false") + ",";
  s += "\"touch_base\":" + String(touchBase) + ",\"touch_now\":" + String(touchRead(PIN_TOUCH)) + ",";
  s += "\"usage\":{\"ok\":" + String(usage.ok ? "true" : "false") + ",\"remaining\":" + String(usage.remaining, 1) +
       ",\"http\":" + String(usage.httpCode) + ",\"err\":\"" + usage.err + "\",\"fetched_at\":" + String((long)usage.fetchedAt) + "},";
  s += "\"running\":" + partInfo(running) + ",";
  s += "\"fallback\":" + partInfo(fallback);
  s += "}";
  server.send(200, "application/json", s);
}

static void handleRevert() {
  server.send(200, "text/plain", "Volviendo al firmware original...\n");
  delay(500);
  revertToStock("manual");
}

// Compatibilidad con la 0.4: /cfg?bl=&rot=&invert= (GET)
static void handleCfg() { handleApiSettings(); }

static void handleDump() {
  String part = server.arg("part");
  uint32_t addr = 0, size = 0;
  if (part == "all") { addr = 0; size = ESP.getFlashChipSize(); }
  else if (part == "bootloader") { addr = 0x1000; size = 0x7000; }
  else if (part == "ptable") { addr = 0x8000; size = 0x1000; }
  else {
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, part.c_str());
    if (!p) { server.send(404, "text/plain", "particion desconocida\n"); return; }
    addr = p->address; size = p->size;
  }
  WiFiClient c = server.client();
  c.printf("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
           "Content-Disposition: attachment; filename=\"smalltv-%s.bin\"\r\n"
           "Content-Length: %u\r\nConnection: close\r\n\r\n", part.c_str(), size);
  static uint8_t buf[4096];
  for (uint32_t off = 0; off < size; off += sizeof(buf)) {
    uint32_t n = min((uint32_t)sizeof(buf), size - off);
    if (spi_flash_read(addr + off, buf, n) != ESP_OK) break;
    if (c.write(buf, n) != n) break;
    if ((off & 0xFFFF) == 0) delay(1);
  }
  c.stop();
}

static void handleUpdateDone() {
  bool ok = !Update.hasError() && updateError.isEmpty();
  server.send(ok ? 200 : 500, "text/plain", ok ? "Update OK, reiniciando\n" : ("Update ERROR: " + updateError + "\n"));
  if (ok) {
    prefs.putUChar("boots", 0);
    delay(500);
    ESP.restart();
  }
  updating = false;
}

static void handleUpdateUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    updating = true;
    updateError = "";
    esp_app_desc_t d;
    if (server.arg("force") != "1" && esp_ota_get_partition_description(fallback, &d) == ESP_OK &&
        strncmp(d.idf_ver, "v4.4.6", 6) == 0) {
      updateError = "el otro slot tiene el firmware original; usa smalltv-deploy (o ?force=1)";
      return;
    }
    Serial.printf("[ota] %s\n", up.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) updateError = Update.errorString();
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (updateError.isEmpty() && Update.write(up.buf, up.currentSize) != up.currentSize)
      updateError = Update.errorString();
  } else if (up.status == UPLOAD_FILE_END) {
    if (updateError.isEmpty() && !Update.end(true)) updateError = Update.errorString();
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    updateError = "aborted";
  }
}

// ======================= setup/loop =======================

void setup() {
  // 1) Lo primero: contador de arranques y vía de escape.
  prefs.begin("safeboot", false);
  running = esp_ota_get_running_partition();
  fallback = esp_ota_get_next_update_partition(nullptr);
  bootCount = prefs.getUChar("boots", 0) + 1;
  prefs.putUChar("boots", bootCount);
  if (bootCount > MAX_BOOTS) revertToStock("bootloop");

  Serial.begin(115200);
  Serial.printf("\n[safe] fw %s, arranque %u, slot %s\n", FW_VERSION, bootCount, running->label);
  esp_ota_mark_app_valid_cancel_rollback();

  // 2) Red y HTTP antes que la pantalla: si la pantalla falla, la OTA sigue viva.
  loadSettings();
  page = S.page0;
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("smalltv");
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");

  server.on("/", HTTP_GET, handleIndex);
  server.on("/api/status", HTTP_GET, handleApiStatus);
  server.on("/api/settings", HTTP_POST, handleApiSettings);
  server.on("/api/action", HTTP_POST, handleApiAction);
  server.on("/status.json", HTTP_GET, handleRoot);
  server.on("/revert", HTTP_GET, handleRevert);
  server.on("/dump", HTTP_GET, handleDump);
  server.on("/cfg", HTTP_GET, handleCfg);
  server.on("/refresh", HTTP_GET, []() { fetchRequested = true; server.send(200, "text/plain", "ok\n"); });
  server.on("/update", HTTP_GET, []() {
    server.send(200, "text/html",
      "<form method=POST enctype=multipart/form-data><input type=file name=firmware accept=.bin>"
      "<input type=submit value=Subir></form>");
  });
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.begin();

  // 3) Pantalla.
  ledcSetup(BL_CHANNEL, 5000, 8);
  ledcAttachPin(PIN_BACKLIGHT, BL_CHANNEL);
  setBacklight(0);
  lcd.init();
  lcd.invertDisplay(S.invert);
  lcd.setRotation(S.rot);
  lcd.fillScreen(C_BG);
  spr.setColorDepth(16);
  sprOk = spr.createSprite(240, BAND_H) != nullptr;
  Serial.printf("[lcd] sprite %s, heap %u\n", sprOk ? "ok" : "FALLO", ESP.getFreeHeap());
  render();
  applyBacklight();

  touchCalibrate();
}

void loop() {
  static bool mdnsUp = false;
  uint32_t now = millis();
  bool wifi = WiFi.status() == WL_CONNECTED;

  if (wifi && !mdnsUp) { mdnsUp = MDNS.begin("smalltv"); Serial.printf("[safe] IP %s\n", WiFi.localIP().toString().c_str()); }
  if (!stable && wifi && now > STABLE_AFTER_MS) {
    stable = true;
    prefs.putUChar("boots", 0);
    Serial.println("[safe] estable");
  }
  if (!wifi && !stable && !updating && now > WIFI_TIMEOUT_MS) revertToStock("no-wifi");

  server.handleClient();
  touchPoll();

  if (!updating && wifi && (fetchRequested ? now - lastFetchMs > 3000 : now - lastFetchMs > S.refresh_min * 60000UL)) {
    fetchUsage();
    render();
  }
  // refresco de reloj/estado cada minuto
  static uint32_t lastRender = 0;
  if (now - lastRender > 60000) { lastRender = now; render(); applyBacklight(); }
  if (S.rotate_s && now - lastPageMs > S.rotate_s * 1000UL) { lastPageMs = now; page = (page + 1) % PAGES; render(); }
  delay(2);
}
