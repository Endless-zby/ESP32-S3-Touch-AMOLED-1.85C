#include "hotel_kb.h"
#include "config.h"
#include "settings.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// ---------------------------------------------------------------------------
// state
// ---------------------------------------------------------------------------
namespace {
String s_text;                 // compacted knowledge text (String storage comes from the default heap;
                               // during a session malloc>=2KB is redirected to PSRAM, and we build it
                               // explicitly in PSRAM below so it never lands in internal RAM)
volatile bool s_ready = false;
volatile bool s_busy = false;
size_t s_rawBytes = 0;
uint32_t s_fetchedAt = 0;
char s_status[48] = "未配置";
TaskHandle_t s_task = nullptr;

void setStatus(const char *s) { strncpy(s_status, s, sizeof(s_status) - 1); s_status[sizeof(s_status) - 1] = 0; }

// ---------------------------------------------------------------------------
// PSRAM string builder (avoids String reallocations in internal RAM)
// ---------------------------------------------------------------------------
struct PsBuf {
  char *p = nullptr; size_t len = 0, cap = 0;
  bool reserve(size_t n) {
    if (n <= cap) return true;
    size_t nc = cap ? cap : 16384; while (nc < n) nc *= 2;
    char *np = (char *)heap_caps_realloc(p, nc, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!np) return false; p = np; cap = nc; return true;
  }
  bool add(const char *s, size_t n) { if (!reserve(len + n + 1)) return false; memcpy(p + len, s, n); len += n; p[len] = 0; return true; }
  bool add(const char *s) { return add(s, strlen(s)); }
  bool add(char c) { return add(&c, 1); }
  void free_() { if (p) heap_caps_free(p); p = nullptr; len = cap = 0; }
};

// ---------------------------------------------------------------------------
// Minimal streaming JSON walker. The payload is
//   {"message":{"message":"<JSON-encoded string>"}}
// i.e. the knowledge base is a JSON *string* that itself contains JSON. We
// first extract and unescape that string, then walk the inner object and emit
// "a/b/c: value" lines. No DOM is built (ArduinoJson on 90 KB nested data would
// need several hundred KB); everything is single-pass over PSRAM buffers.
// ---------------------------------------------------------------------------
struct Reader {
  const char *s; size_t i, n;
  Reader(const char *str, size_t len) : s(str), i(0), n(len) {}
  void ws() { while (i < n && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) i++; }
  bool peek(char c) { ws(); return i < n && s[i] == c; }
  bool take(char c) { ws(); if (i < n && s[i] == c) { i++; return true; } return false; }
  // parse a JSON string at s[i]=='"' into out (unescaped, UTF-8). Returns false on error.
  bool str(PsBuf &out) {
    ws(); if (i >= n || s[i] != '"') return false; i++;
    while (i < n) {
      char c = s[i++];
      if (c == '"') return true;
      if (c != '\\') { out.add(c); continue; }
      if (i >= n) return false;
      char e = s[i++];
      switch (e) {
        case 'n': out.add('\n'); break; case 't': out.add(' '); break; case 'r': break;
        case 'b': case 'f': break; case '/': out.add('/'); break; case '\\': out.add('\\'); break; case '"': out.add('"'); break;
        case 'u': {
          if (i + 4 > n) return false;
          unsigned cp = 0; for (int k = 0; k < 4; k++) { char h = s[i++]; cp <<= 4; cp |= (h >= '0' && h <= '9') ? h - '0' : (h >= 'a' && h <= 'f') ? h - 'a' + 10 : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : 0; }
          if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= n && s[i] == '\\' && s[i + 1] == 'u') {   // surrogate pair
            unsigned lo = 0; for (int k = 0; k < 4; k++) { char h = s[i + 2 + k]; lo <<= 4; lo |= (h >= '0' && h <= '9') ? h - '0' : (h >= 'a' && h <= 'f') ? h - 'a' + 10 : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : 0; }
            i += 6; cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          }
          char u[5]; int l = 0;
          if (cp < 0x80) u[l++] = cp;
          else if (cp < 0x800) { u[l++] = 0xC0 | (cp >> 6); u[l++] = 0x80 | (cp & 0x3F); }
          else if (cp < 0x10000) { u[l++] = 0xE0 | (cp >> 12); u[l++] = 0x80 | ((cp >> 6) & 0x3F); u[l++] = 0x80 | (cp & 0x3F); }
          else { u[l++] = 0xF0 | (cp >> 18); u[l++] = 0x80 | ((cp >> 12) & 0x3F); u[l++] = 0x80 | ((cp >> 6) & 0x3F); u[l++] = 0x80 | (cp & 0x3F); }
          out.add(u, l); break; }
        default: out.add(e); break;
      }
    }
    return false;
  }
  // skip any JSON value
  bool skip() {
    ws(); if (i >= n) return false;
    char c = s[i];
    if (c == '"') { PsBuf tmp; bool ok = str(tmp); tmp.free_(); return ok; }
    if (c == '{' || c == '[') { int d = 0; bool in = false; for (; i < n; i++) { char x = s[i]; if (in) { if (x == '\\') i++; else if (x == '"') in = false; continue; } if (x == '"') in = true; else if (x == '{' || x == '[') d++; else if (x == '}' || x == ']') { if (--d == 0) { i++; return true; } } } return false; }
    while (i < n && s[i] != ',' && s[i] != '}' && s[i] != ']') i++; return true;
  }
};

bool isUrl(const char *v) { return strncmp(v, "http://", 7) == 0 || strncmp(v, "https://", 8) == 0; }
bool isEmptyVal(const char *v) { return !*v || strcmp(v, "无") == 0 || strcmp(v, "null") == 0 || strcmp(v, "暂无") == 0; }

// Append text to `out` respecting the global byte cap. Newlines inside values
// become "；" so each knowledge line stays one line.
bool put(PsBuf &out, const char *s, bool collapseNl = true) {
  size_t n = strlen(s);
  if (out.len + n + 2 > KB_MAX_TEXT_BYTES) return false;
  if (!collapseNl) return out.add(s, n);
  for (const char *p = s; *p; p++) { if (*p == '\n') out.add("；"); else if (*p != '\r') out.add(*p); }
  return true;
}
void emitLine(PsBuf &out, const char *path, const char *val) {
  if (isUrl(val) || isEmptyVal(val)) return;
  if (out.len + strlen(path) + strlen(val) + 4 > KB_MAX_TEXT_BYTES) return;
  out.add(path); out.add(": "); put(out, val); out.add('\n');
}
// scalar -> display text ("12.0" -> "12", true/false -> 是/否)
void scalarText(const char *raw, size_t n, PsBuf &dst) {
  String v(String(raw).substring(0, n)); v.trim();
  if (v == "true") { dst.add("是"); return; } if (v == "false") { dst.add("否"); return; } if (v == "null") return;
  if (v.endsWith(".0")) v.remove(v.length() - 2);
  dst.add(v.c_str());
}
// strip "(单位)" from a field name: "价格(元)" -> "价格"
void keyBase(const char *k, char *dst, size_t cap) { size_t i = 0; for (; k[i] && i + 1 < cap; i++) { if (k[i] == '(' || (unsigned char)k[i] == 0xEF /* （ */) break; dst[i] = k[i]; } dst[i] = 0; }

// One record of a table -> "字段值 字段:值 ..." on a single line.
// Nested objects/arrays-of-objects are skipped; string arrays are joined with 、;
// URL values and empty values are dropped; "是否X": 是 -> "X", 否 -> "X否".
void recordLine(Reader &r, PsBuf &out) {
  if (!r.take('{')) { r.skip(); return; }
  bool first = true;
  if (r.take('}')) return;
  do {
    PsBuf key; if (!r.str(key)) { key.free_(); return; }
    if (!r.take(':')) { key.free_(); return; }
    PsBuf val; bool haveVal = false;
    r.ws();
    if (r.peek('"')) { PsBuf v; if (r.str(v) && v.p && !isUrl(v.p) && !isEmptyVal(v.p)) { val.add(v.p, v.len); haveVal = true; } v.free_(); }
    else if (r.peek('[')) {
      r.take('[');
      if (!r.take(']')) {
        bool any = false;
        do { r.ws();
          if (r.peek('"')) { PsBuf v; if (r.str(v) && v.p && !isUrl(v.p) && !isEmptyVal(v.p)) { if (any) val.add("、"); val.add(v.p, v.len); any = true; } v.free_(); }
          else if (r.peek('{') || r.peek('[')) r.skip();
          else { size_t st = r.i; r.skip(); PsBuf t; scalarText(r.s + st, r.i - st, t); if (t.len) { if (any) val.add("、"); val.add(t.p, t.len); any = true; } t.free_(); }
        } while (r.take(','));
        r.take(']'); haveVal = any;
      }
    }
    else if (r.peek('{')) r.skip();
    else { size_t st = r.i; r.skip(); scalarText(r.s + st, r.i - st, val); haveVal = val.len > 0; }
    if (haveVal && key.p) {
      char kb[96]; keyBase(key.p, kb, sizeof(kb));
      if (!first) out.add(' ');
      const bool yn = (strcmp(val.p, "是") == 0 || strcmp(val.p, "否") == 0);
      if (yn && strncmp(kb, "是否", 6) == 0) { out.add(kb + 6); if (strcmp(val.p, "否") == 0) out.add("否"); }
      else { out.add(kb); if (strlen(kb) > 9 /* >3 CJK chars */) out.add(':'); put(out, val.p); }
      first = false;
    }
    key.free_(); val.free_();
  } while (r.take(','));
  r.take('}');
}

// Is the array at r.i a table (>=2 elements, all objects)? Non-consuming peek.
bool looksLikeTable(Reader &r) {
  size_t save = r.i; r.ws(); if (!r.take('[')) { r.i = save; return false; }
  int objs = 0; bool ok = true;
  do { r.ws(); if (r.peek('{')) { objs++; r.skip(); } else { ok = false; break; } } while (r.take(','));
  r.i = save; return ok && objs >= 2;
}

void walk(Reader &r, PsBuf &out, char *path, size_t plen, size_t pcap, int depth) {
  r.ws();
  if (r.peek('{')) {
    r.take('{');
    if (r.take('}')) return;
    do {
      PsBuf key; if (!r.str(key)) return;
      if (!r.take(':')) { key.free_(); return; }
      size_t klen = key.len; size_t newlen = plen + (plen ? 1 : 0) + klen;
      if (newlen + 1 < pcap && depth < 8) {
        if (plen) path[plen] = '/';
        memcpy(path + plen + (plen ? 1 : 0), key.p, klen); path[newlen] = 0;
        walk(r, out, path, newlen, pcap, depth + 1);
        path[plen] = 0;
      } else r.skip();
      key.free_();
    } while (r.take(','));
    r.take('}');
    return;
  }
  if (r.peek('[')) {
    if (looksLikeTable(r)) {
      // header + one line per record
      r.take('[');
      if (out.len + plen + 24 < KB_MAX_TEXT_BYTES) { out.add(path); out.add("：\n"); }
      do { r.ws(); if (out.len + 4 < KB_MAX_TEXT_BYTES) { out.add("- "); recordLine(r, out); out.add('\n'); } else r.skip(); } while (r.take(','));
      r.take(']');
      return;
    }
    r.take('[');
    if (r.take(']')) return;
    int idx = 0;
    do {
      r.ws();
      if (r.peek('"')) {
        PsBuf v; if (!r.str(v)) return;
        if (v.p && !isUrl(v.p)) { char numpath[256]; snprintf(numpath, sizeof(numpath), "%s/%d", path, ++idx); emitLine(out, numpath, v.p); }
        v.free_();
      } else if (r.peek('{') || r.peek('[')) {
        char numpath[256]; snprintf(numpath, sizeof(numpath), "%s/%d", path, ++idx);
        size_t nl = strlen(numpath); if (nl + 1 < pcap) { memcpy(path, numpath, nl + 1); walk(r, out, path, nl, pcap, depth + 1); path[plen] = 0; } else r.skip();
      } else {
        size_t st = r.i; r.skip(); PsBuf t; scalarText(r.s + st, r.i - st, t);
        char numpath[256]; snprintf(numpath, sizeof(numpath), "%s/%d", path, ++idx);
        if (t.len) emitLine(out, numpath, t.p); t.free_();
      }
    } while (r.take(','));
    r.take(']');
    return;
  }
  if (r.peek('"')) { PsBuf v; if (r.str(v)) emitLine(out, path, v.p ? v.p : ""); v.free_(); return; }
  size_t st = r.i; r.skip(); PsBuf t; scalarText(r.s + st, r.i - st, t);
  if (t.len) emitLine(out, path, t.p); t.free_();
}

// Build the compact text from the raw HTTP body. Returns false on parse error.
bool compact(const char *body, size_t blen, PsBuf &out) {
  // find "message":{"code":0,"message":"<...>"}  -> second "message" key whose value is a string
  const char *p = strstr(body, "\"message\"");
  if (!p) return false;
  p = strstr(p + 9, "\"message\"");
  if (!p) return false;
  p = strchr(p + 9, ':'); if (!p) return false;
  Reader outer(p + 1, blen - (p + 1 - body));
  PsBuf inner; if (!outer.str(inner)) { inner.free_(); return false; }
  Reader r(inner.p, inner.len);
  char path[320] = {0};
  walk(r, out, path, 0, sizeof(path), 0);
  inner.free_();
  return out.len > 0;
}

void fetchTask(void *) {
  s_busy = true; setStatus("正在获取");
  String url = String("https://") + KB_HOST + "/hotel/callback/ai/getDataset?platformId=" + g_settings.hotelId;
  Serial.printf("[KB] GET %s\n", url.c_str());
  PsBuf body; bool ok = false;
  {
    NetworkClientSecure client; client.setInsecure();   // same trust policy as the Qwen WSS link
    HTTPClient http; http.setTimeout(15000); http.setReuse(false);
    if (http.begin(client, url)) {
      int code = http.GET();
      if (code == 200) {
        int total = http.getSize(); WiFiClient *st = http.getStreamPtr();
        body.reserve(total > 0 ? total + 1 : 96 * 1024);
        uint8_t buf[2048]; uint32_t t0 = millis();
        while (http.connected() && (total < 0 || (int)body.len < total)) {
          int avail = st->available();
          if (avail > 0) { int rd = st->readBytes(buf, min(avail, (int)sizeof(buf))); if (rd > 0) { if (!body.add((const char *)buf, rd)) { setStatus("内存不足"); break; } } }
          else { if (millis() - t0 > 20000) break; vTaskDelay(pdMS_TO_TICKS(5)); }
          if (body.len > KB_MAX_RAW_BYTES) { setStatus("数据过大"); break; }
        }
        ok = body.len > 0 && (total < 0 || (int)body.len >= total);
        if (!ok) Serial.printf("[KB] short body %u/%d\n", (unsigned)body.len, total);
      } else { Serial.printf("[KB] HTTP %d\n", code); char b[40]; snprintf(b, sizeof(b), "HTTP %d", code); setStatus(b); }
      http.end();
    } else setStatus("连接失败");
  }
  if (ok) {
    s_rawBytes = body.len;
    PsBuf out;
    if (compact(body.p, body.len, out)) {
      // hand over: build the String from PSRAM bytes (String copies; the copy is
      // allocated while extmem redirection is active only during sessions, so
      // force PSRAM explicitly by sizing >= 2 KB blocks — String uses malloc,
      // which for a 40 KB block goes to PSRAM under the default heap policy).
      s_text = String();
      s_text.reserve(out.len + 1);
      s_text.concat(out.p, out.len);
      s_ready = true; s_fetchedAt = millis();
      char b[48]; snprintf(b, sizeof(b), "已加载 %u 字", (unsigned)(out.len / 3)); setStatus(b);   // ~3 bytes per CJK char
      Serial.printf("[KB] ok raw=%u text=%u bytes heap=%u psram=%u\n", (unsigned)body.len, (unsigned)out.len, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
    } else { setStatus("解析失败"); Serial.println("[KB] parse failed"); }
    out.free_();
  }
  body.free_();
  s_busy = false;
  s_task = nullptr;
  vTaskDelete(nullptr);
}

void start() {
  if (s_busy || s_task) return;
  if (g_settings.hotelId.length() == 0) { s_ready = false; s_text = String(); setStatus("未配置"); return; }
  if (WiFi.status() != WL_CONNECTED) { setStatus("等待网络"); return; }
  // PSRAM stack: TLS + HTTP needs ~12 KB of stack; keep internal RAM free.
  if (xTaskCreatePinnedToCoreWithCaps(fetchTask, "hotelkb", 14336, nullptr, 3, &s_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
    s_task = nullptr; setStatus("任务创建失败");
  }
}
}  // namespace

void HotelKB::begin() { start(); }
void HotelKB::refresh() { s_ready = false; start(); }
bool HotelKB::ready() { return s_ready; }
const String &HotelKB::text() { static String empty; return s_ready ? s_text : empty; }
size_t HotelKB::rawBytes() { return s_rawBytes; }
uint32_t HotelKB::fetchedAtMs() { return s_fetchedAt; }
const char *HotelKB::status() { return s_status; }
