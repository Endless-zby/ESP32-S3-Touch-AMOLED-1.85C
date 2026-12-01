#pragma once
#include <Arduino.h>

// Hotel knowledge base ("酒店知识库").
//
// Optional. When Settings::hotelId is non-empty the device fetches
//   https://<KB_HOST>/hotel/callback/ai/getDataset?platformId=<hotelId>
// once after Wi-Fi comes up, converts the nested JSON into compact spoken-
// friendly text ("章节/字段: 值" lines, image URLs and empty values dropped)
// and keeps ONLY that text in PSRAM. Every voice session appends it to the
// system prompt so 小安 can answer hotel-specific questions itself.
//
// Memory: the raw HTTP body (~90 KB) lives in PSRAM only while being parsed;
// the compacted text (~40-60 KB) stays resident in PSRAM. Internal RAM is
// not used for either, so the voice session's ~50 KB internal budget is
// untouched. The fetch runs in its own PSRAM-stacked task so it never blocks
// the audio or UI loops.
namespace HotelKB {

void begin();                       // call once after Wi-Fi connects; no-op without hotelId
void refresh();                     // force a re-fetch (settings changed)
bool ready();                       // text available
const String &text();               // compacted knowledge text (empty when not ready)
// Short prompt material (a few hundred bytes): the 酒店基础信息 lines plus the
// list of section names the model can query with query_hotel_info.
const String &overview();
// Keyword retrieval for the query_hotel_info tool: the best-matching lines for
// `question` (CJK bigrams + ASCII words, a small synonym table) and the model's
// explicit `keywords` (space/、 separated). Appends at most maxBytes to `out`
// and returns the number of lines found (0 = nothing relevant).
int query(const String &question, const String &keywords, String &out, size_t maxBytes);
size_t rawBytes();                  // size of the last HTTP body (diagnostics)
uint32_t fetchedAtMs();             // millis() of the last successful fetch, 0 = never
const char *status();               // short human-readable state for the web page / log

}  // namespace HotelKB
