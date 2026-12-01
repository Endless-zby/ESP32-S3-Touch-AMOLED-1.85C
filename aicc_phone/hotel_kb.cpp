#include "hotel_kb.h"
#include "config.h"
#include "settings.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <vector>
#include <algorithm>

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
String s_overview;             // prompt overview, rebuilt after each fetch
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
      s_overview = String();   // rebuilt lazily by overview()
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

// ---------------------------------------------------------------------------
// Retrieval (query_hotel_info tool) and the prompt overview
// ---------------------------------------------------------------------------
namespace {

bool isCjk(const char *p, int &len) {
  const uint8_t c = (uint8_t)p[0];
  if (c < 0x80) { len = 1; return false; }
  len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
  return len == 3;   // the BMP CJK range we care about is 3-byte UTF-8
}

// Characters that carry no meaning for retrieval (dropped from bigrams).
const char *kStop = "的了吗呢吧啊呀哦嗯我你您他她它们是在有要想请问几多少什么哪怎样能可以不帮给把个这那和与及或就都还也又很太好么里边下一";
bool isStopChar(const char *ch) {
  for (const char *s = kStop; *s; s += 3) if (strncmp(s, ch, 3) == 0) return true;
  return false;
}

// Synonyms: what guests say -> what the hotel sheet says.
struct Syn { const char *say; const char *terms; };
const Syn kSyn[] = {
  {"wifi", "无线 网络 WIFI 密码"}, {"网络", "无线 WIFI"}, {"上网", "无线 WIFI 网络"},
  {"早饭", "早餐"}, {"早餐", "早餐 供应"}, {"吃饭", "餐厅 餐饮"}, {"餐厅", "餐厅 餐饮"}, {"晚餐", "餐厅 餐饮 晚餐"}, {"午餐", "餐厅 餐饮 午餐"},
  {"退房", "退房 离店"}, {"入住", "入住"}, {"续住", "续住 延迟"}, {"延迟", "延迟 退房"},
  {"游泳", "泳池 游泳"}, {"泳池", "泳池 游泳"}, {"健身", "健身"}, {"停车", "停车 车位"}, {"车位", "停车 车位"}, {"充电", "充电"},
  {"洗衣", "洗衣 干洗 熨"}, {"干洗", "洗衣 干洗"}, {"熨", "洗衣 熨"},
  {"电话", "电话"}, {"地址", "位置 地址"}, {"在哪", "位置 地址 地标"}, {"怎么走", "位置 公交 地标 地铁"}, {"公交", "公交 车站"}, {"地铁", "地铁"},
  {"牙刷", "牙刷 牙具"}, {"牙膏", "牙刷 牙具"}, {"拖鞋", "拖鞋"}, {"毛巾", "毛巾 浴巾"}, {"浴巾", "毛巾 浴巾"}, {"水", "矿泉水 饮用水"}, {"矿泉水", "矿泉水"},
  {"房价", "房间名称 价格 房型"}, {"房型", "房间名称 床型 大床 双床"}, {"房间", "房间名称 床型"}, {"多少钱", "价格 元 费用 收费"}, {"价格", "价格 元 费用 收费"}, {"免费", "免费 费用"}, {"收费", "费用 收费 价格"},
  {"几点", "时间"}, {"时间", "时间"}, {"发票", "发票 开票"}, {"会议", "会议"}, {"婚宴", "婚宴"}, {"宴会", "婚宴 宴会"},
  {"叫醒", "叫醒"}, {"打扫", "打扫 清洁"}, {"空调", "空调"}, {"热水", "热水"}, {"按摩", "按摩 SPA"}, {"商务", "商务 打印"}, {"打印", "商务 打印"},
  {"行李", "行李 寄存"}, {"寄存", "行李 寄存"}, {"接送", "接送 机场 车站"}, {"机场", "机场 接送"}, {"高铁", "高铁 车站"}, {"景点", "景点 周边 地标"}, {"周边", "周边 景点 地标"},
  {"宠物", "宠物"}, {"吸烟", "吸烟 无烟"}, {"抽烟", "吸烟 无烟"}, {"儿童", "儿童 加床"}, {"加床", "加床"}, {"押金", "押金"},
};

bool memFind(const char *hay, size_t n, const char *needle, size_t m) {
  if (m == 0 || m > n) return false;
  const char first = needle[0];
  for (size_t i = 0; i + m <= n; i++) {
    if (hay[i] != first) continue;
    if (memcmp(hay + i, needle, m) == 0) return true;
  }
  return false;
}

struct Term { String t; int w; };

void addTerm(std::vector<Term> &v, const String &t, int w) {
  if (t.length() == 0) return;
  for (auto &e : v) if (e.t == t) { if (w > e.w) e.w = w; return; }
  if (v.size() < 40) v.push_back({t, w});
}

void addSynonyms(std::vector<Term> &v, const String &q) {
  String lq = q; lq.toLowerCase();
  for (const Syn &s : kSyn) {
    if (lq.indexOf(s.say) < 0) continue;
    const char *p = s.terms;
    while (*p) {
      while (*p == ' ') p++;
      const char *e = p; while (*e && *e != ' ') e++;
      if (e > p) addTerm(v, String(p).substring(0, e - p), 2);
      p = e;
    }
  }
}

void tokenize(const String &q, std::vector<Term> &v, int cjkWeight) {
  const char *s = q.c_str();
  String ascii;
  const char *prev = nullptr; int prevLen = 0;
  for (const char *p = s; *p;) {
    int len; const bool cjk = isCjk(p, len);
    if (cjk) {
      if (ascii.length()) { ascii.toLowerCase(); addTerm(v, ascii, 2); ascii = ""; }
      if (prev && !isStopChar(prev) && !isStopChar(p)) addTerm(v, String(prev).substring(0, prevLen + len), cjkWeight);
      prev = p; prevLen = len;
    } else {
      prev = nullptr;
      if (len == 1 && isalnum((unsigned char)*p)) ascii += *p;
      else if (ascii.length()) { ascii.toLowerCase(); addTerm(v, ascii, 2); ascii = ""; }
    }
    p += len;
  }
  if (ascii.length()) { ascii.toLowerCase(); addTerm(v, ascii, 2); }
}

void buildOverview() {
  s_overview = String();
  if (!s_ready) return;
  String sections;
  const char *s = s_text.c_str();
  while (*s) {
    const char *e = strchr(s, '\n'); if (!e) e = s + strlen(s);
    const size_t n = e - s;
    if (n > 2 && !(s[0] == '-' && s[1] == ' ')) {
      if (strncmp(s, "酒店基础信息/", 19) == 0) { s_overview.concat(s, n); s_overview += '\n'; }
      const char *slash = (const char *)memchr(s, '/', n);
      if (slash) {
        String sec(s); sec = sec.substring(0, slash - s);
        if (sections.indexOf("、" + sec + "、") < 0 && !sections.startsWith(sec + "、")) { sections += sec; sections += "、"; }
      }
    }
    s = *e ? e + 1 : e;
  }
  if (sections.endsWith("、")) sections.remove(sections.length() - 3);   // "、" is 3 UTF-8 bytes (a 1-byte cut left invalid UTF-8 -> server InternalError)
  s_overview += "可查询的资料章节：" + sections;
}
}  // namespace

const String &HotelKB::overview() {
  static String empty;
  if (!s_ready) return empty;
  if (s_overview.length() == 0) buildOverview();
  return s_overview;
}

int HotelKB::query(const String &question, const String &keywords, String &out, size_t maxBytes) {
  if (!s_ready || s_text.length() == 0) return 0;
  std::vector<Term> terms;
  // explicit keywords from the model (space / 、 / , separated) weigh most
  {
    String k = keywords; k.replace("、", " "); k.replace(",", " "); k.replace("，", " ");
    int st = 0;
    while (st < (int)k.length()) {
      int sp = k.indexOf(' ', st); if (sp < 0) sp = k.length();
      String w = k.substring(st, sp); w.trim();
      if (w.length()) { addTerm(terms, w, 5); tokenize(w, terms, 2); }
      st = sp + 1;
    }
  }
  tokenize(question, terms, 2);
  addSynonyms(terms, question + " " + keywords);
  if (terms.empty()) return 0;

  // Pass 1: document frequency. A term found in more than ~8% of the lines
  // ("酒店", "服务", "房型" in every 物品 record...) separates nothing: drop it,
  // or keep it at a low weight when the model asked for it explicitly.
  struct Line { const char *p; size_t n; };
  std::vector<Line> lines; lines.reserve(700);
  for (const char *s = s_text.c_str(); *s;) {
    const char *e = strchr(s, '\n'); if (!e) e = s + strlen(s);
    if (e > s) lines.push_back({s, (size_t)(e - s)});
    s = *e ? e + 1 : e;
  }
  // Lower-cased copy of the text (PSRAM-sized String) so ASCII terms match
  // case-insensitively; CJK is unaffected. Line i starts at the same offset.
  String lower = s_text; lower.toLowerCase();
  const char *lbase = lower.c_str(), *tbase = s_text.c_str();
  auto lineHas = [&](size_t i, const String &needle) {
    const char *hay = lbase + (lines[i].p - tbase);
    return memFind(hay, lines[i].n, needle.c_str(), needle.length());
  };
  std::vector<String> lterms; std::vector<int> weights;
  {
    const int dfMax = max(40, (int)lines.size() / 12);
    for (const Term &t : terms) {
      String lt = t.t; lt.toLowerCase();
      int df = 0;
      for (size_t i = 0; i < lines.size() && df <= dfMax; i++) if (lineHas(i, lt)) df++;
      if (df > dfMax) { if (t.w >= 5) { lterms.push_back(lt); weights.push_back(3); } }
      else { lterms.push_back(lt); weights.push_back(t.w); }
    }
  }
  if (lterms.empty()) return 0;

  // Pass 2: score. Records ("- ") inherit half of a strongly matching table header.
  struct Hit { int line; int score; };
  std::vector<Hit> hits;
  int headerScore = 0, best = 0;
  std::vector<bool> isTableHeader(lines.size(), false);
  for (size_t i = 0; i < lines.size(); i++) {
    int score = 0;
    for (size_t k = 0; k < lterms.size(); k++) if (lineHas(i, lterms[k])) score += weights[k];
    const bool record = lines[i].n > 2 && lines[i].p[0] == '-' && lines[i].p[1] == ' ';
    if (record) { if (headerScore >= 4) score += headerScore / 2; }
    else {
      headerScore = score;
      // "章节/表名：" lines only introduce records; they are emitted as a prefix, never as a hit
      const char *end = lines[i].p + lines[i].n;
      isTableHeader[i] = (lines[i].n >= 3 && memcmp(end - 3, "：", 3) == 0) || end[-1] == ':';
      if (isTableHeader[i]) continue;
    }
    if (score > 0) { hits.push_back({(int)i, score}); if (score > best) best = score; }
  }
  if (hits.empty()) return 0;
  const int thr = max(2, (best + 1) / 2);
  hits.erase(std::remove_if(hits.begin(), hits.end(), [&](const Hit &h) { return h.score < thr; }), hits.end());
  std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) { return a.score != b.score ? a.score > b.score : a.line < b.line; });
  if (hits.size() > 12) hits.resize(12);
  std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) { return a.line < b.line; });

  // Emit in document order; a record group is prefixed with its table header once.
  size_t used = 0; int found = 0; int lastHeader = -1, header = -1;
  size_t hi = 0;
  for (size_t i = 0; i < lines.size() && hi < hits.size(); i++) {
    const bool record = lines[i].n > 2 && lines[i].p[0] == '-' && lines[i].p[1] == ' ';
    if (!record) header = (int)i;
    if ((int)i != hits[hi].line) continue;
    hi++;
    if (record && header >= 0 && header != lastHeader) {
      if (used + lines[header].n + 1 > maxBytes) break;
      out.concat(lines[header].p, lines[header].n); out += '\n'; used += lines[header].n + 1; lastHeader = header;
    } else if (!record) lastHeader = (int)i;
    size_t n = lines[i].n;
    bool cut = false;
    if (n > 300) { n = 300; while (n > 0 && ((uint8_t)lines[i].p[n] & 0xC0) == 0x80) n--; cut = true; }   // UTF-8 boundary
    if (used + n + 4 > maxBytes) break;
    out.concat(lines[i].p, n); if (cut) out += "…"; out += '\n'; used += n + 4; found++;
  }
  return found;
}
