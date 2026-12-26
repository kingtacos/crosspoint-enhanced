#include "OpenLibraryActivity.h"

#include <Arduino.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <InflateStream.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#include <SecureHttpClient.h>
#include <StreamingJsonParser.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "activities/ActivityManager.h"
#include "components/CatalogScreens.h"
#include "components/UITheme.h"
#include "network/HttpDownloader.h"
#include "network/WifiPowerSaveGuard.h"
#include "util/BookCacheUtils.h"
#include "util/OpdsFilename.h"

namespace fui = freeink::ui;

namespace {

constexpr char SLUM_STATUS_URL[] = "http://open-slum.org/status.json";
constexpr char LIBGEN_UA[] =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) "
    "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36";
constexpr char CACHE_DIR[] = "/.crosspoint/cache";
constexpr char MIRRORS_CACHE_PATH[] = "/.crosspoint/cache/libgen_mirrors.txt";
constexpr char LAST_LIST_CACHE_PATH[] = "/.crosspoint/cache/ol_last_list.txt";
constexpr char RECENT_SEARCHES_PATH[] = "/.crosspoint/cache/ol_recent.txt";

struct ShelfDef {
  const char* title;
  const char* url;
};

// Plain HTTP skips the ~2s ESP32-C3 wolfSSL TLS 1.3 handshake on public read-only
// catalog endpoints, and minimal `fields` keeps search.json payloads ~1.2 KB (30x smaller).
constexpr ShelfDef SHELVES[] = {
    {"Trending today", "http://openlibrary.org/trending/daily.json?limit=15"},
    {"Trending this week", "http://openlibrary.org/trending/weekly.json?limit=15"},
    {"Fiction",
     "http://openlibrary.org/search.json?subject=fiction&sort=readinglog&language=eng&lang=en&limit=15"
     "&fields=title,author_name,first_publish_year,key,editions,editions.title"},
    {"Sci-Fi & Fantasy",
     "http://openlibrary.org/search.json?subject=science_fiction&sort=readinglog&language=eng&lang=en&limit=15"
     "&fields=title,author_name,first_publish_year,key,editions,editions.title"},
    {"Non-fiction",
     "http://openlibrary.org/search.json?subject=nonfiction&sort=readinglog&language=eng&lang=en&limit=15"
     "&fields=title,author_name,first_publish_year,key,editions,editions.title"},
    {"History",
     "http://openlibrary.org/search.json?subject=history&sort=readinglog&language=eng&lang=en&limit=15"
     "&fields=title,author_name,first_publish_year,key,editions,editions.title"},
    {"Mystery & Thriller",
     "http://openlibrary.org/search.json?subject=mystery&sort=readinglog&language=eng&lang=en&limit=15"
     "&fields=title,author_name,first_publish_year,key,editions,editions.title"},
};

std::string urlEncode(const std::string& input) {
  static constexpr char HEX_DIGITS[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(input.size() * 2);
  for (unsigned char c : input) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else if (c == ' ') {
      out.push_back('+');
    } else {
      out.push_back('%');
      out.push_back(HEX_DIGITS[(c >> 4) & 0xF]);
      out.push_back(HEX_DIGITS[c & 0xF]);
    }
  }
  return out;
}

std::string toLowerAscii(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

std::string sanitizeField(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == '\t' || c == '\r' || c == '\n') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string stripHtmlTags(const std::string& html) {
  std::string out;
  out.reserve(html.size());
  bool inTag = false;
  bool lastSpace = true;
  for (size_t i = 0; i < html.size(); ++i) {
    char c = html[i];
    if (c == '<') {
      inTag = true;
      continue;
    }
    if (c == '>') {
      inTag = false;
      if (!lastSpace) {
        out.push_back(' ');
        lastSpace = true;
      }
      continue;
    }
    if (inTag) continue;
    if (c == '&') {
      if (html.compare(i, 5, "&amp;") == 0) {
        c = '&';
        i += 4;
      } else if (html.compare(i, 6, "&nbsp;") == 0) {
        c = ' ';
        i += 5;
      } else if (html.compare(i, 6, "&quot;") == 0) {
        c = '"';
        i += 5;
      } else if (html.compare(i, 5, "&#39;") == 0) {
        c = '\'';
        i += 4;
      }
    }
    if (std::isspace(static_cast<unsigned char>(c))) {
      if (!lastSpace) {
        out.push_back(' ');
        lastSpace = true;
      }
    } else {
      out.push_back(c);
      lastSpace = false;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::vector<std::string> tokenizeWords(const std::string& s) {
  std::vector<std::string> words;
  std::string cur;
  for (unsigned char c : s) {
    if (std::isalnum(c)) {
      cur.push_back(static_cast<char>(std::tolower(c)));
    } else if (!cur.empty()) {
      if (cur.size() >= 3) words.push_back(cur);
      cur.clear();
    }
  }
  if (cur.size() >= 3) words.push_back(cur);
  return words;
}

bool isHex32(const char* p, size_t len) {
  if (len < 32) return false;
  for (size_t i = 0; i < 32; ++i) {
    if (!std::isxdigit(static_cast<unsigned char>(p[i]))) return false;
  }
  return true;
}

void ensureCacheDir() {
  if (!Storage.exists("/.crosspoint")) Storage.mkdir("/.crosspoint");
  if (!Storage.exists(CACHE_DIR)) Storage.mkdir(CACHE_DIR);
}

// ---- Streaming Open Library JSON parser -------------------------------------

// True if UTF-8 string contains non-Latin script (CJK, Kana, Hangul, Arabic, Cyrillic, etc.)
// that the built-in Latin UI font renders as replacement boxes.
bool hasNonLatinScript(const std::string& s) {
  const size_t n = s.size();
  for (size_t i = 0; i < n;) {
    const uint8_t b0 = static_cast<uint8_t>(s[i]);
    if (b0 < 0x80) {
      ++i;
      continue;
    }
    uint32_t cp = 0;
    size_t adv = 1;
    if ((b0 & 0xE0) == 0xC0 && i + 1 < n) {
      cp = ((b0 & 0x1F) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3F);
      adv = 2;
    } else if ((b0 & 0xF0) == 0xE0 && i + 2 < n) {
      cp = ((b0 & 0x0F) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 6) |
           (static_cast<uint8_t>(s[i + 2]) & 0x3F);
      adv = 3;
    } else if ((b0 & 0xF8) == 0xF0 && i + 3 < n) {
      cp = ((b0 & 0x07) << 18) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 12) |
           ((static_cast<uint8_t>(s[i + 2]) & 0x3F) << 6) | (static_cast<uint8_t>(s[i + 3]) & 0x3F);
      adv = 4;
    }
    // Allow Latin / Latin Extended (<= 0x024F) and General Punctuation (0x2000..0x206F).
    if (cp > 0x024F && !(cp >= 0x2000 && cp <= 0x206F)) return true;
    i += adv;
  }
  return false;
}

struct OlParseCtx {
  std::vector<OpenLibraryActivity::Book>* out = nullptr;
  size_t maxBooks = 15;
  int depth = 0;
  int itemsArrayDepth = -1;
  bool inBookObj = false;
  int authorArrayDepth = -1;
  int editionsObjDepth = -1;
  int editionsDocsDepth = -1;
  bool done = false;
  std::string currentKey;
  std::string editionTitle;
  OpenLibraryActivity::Book cur;

  static void onKey(void* v, const char* key, size_t len) {
    static_cast<OlParseCtx*>(v)->currentKey.assign(key, len);
  }
  static void onObjectStart(void* v) {
    auto* c = static_cast<OlParseCtx*>(v);
    ++c->depth;
    if (c->itemsArrayDepth > 0 && c->depth == c->itemsArrayDepth + 1 && !c->inBookObj) {
      c->inBookObj = true;
      c->cur = {};
      c->editionTitle.clear();
      c->editionsObjDepth = -1;
      c->editionsDocsDepth = -1;
    } else if (c->inBookObj && c->depth == c->itemsArrayDepth + 2 && c->currentKey == "editions") {
      c->editionsObjDepth = c->depth;
    }
  }
  static void onObjectEnd(void* v) {
    auto* c = static_cast<OlParseCtx*>(v);
    if (c->depth == c->editionsObjDepth) {
      c->editionsObjDepth = -1;
      c->editionsDocsDepth = -1;
    }
    if (c->inBookObj && c->depth == c->itemsArrayDepth + 1) {
      // Prefer the English edition title when the work title is non-Latin (e.g. 変な絵 -> Strange Pictures).
      if (!c->editionTitle.empty() &&
          (c->cur.title.empty() || (hasNonLatinScript(c->cur.title) && !hasNonLatinScript(c->editionTitle)))) {
        c->cur.title = std::move(c->editionTitle);
      }
      if (!c->cur.title.empty() && c->out->size() < c->maxBooks) {
        c->cur.subtitle = c->cur.author;
        if (!c->cur.year.empty()) {
          if (!c->cur.subtitle.empty()) c->cur.subtitle += " · ";
          c->cur.subtitle += c->cur.year;
        }
        c->out->push_back(std::move(c->cur));
        if (c->out->size() >= c->maxBooks) c->done = true;
      }
      c->inBookObj = false;
    }
    --c->depth;
  }
  static void onArrayStart(void* v) {
    auto* c = static_cast<OlParseCtx*>(v);
    ++c->depth;
    if (c->depth == 2 && (c->currentKey == "docs" || c->currentKey == "works")) {
      c->itemsArrayDepth = c->depth;
    } else if (c->inBookObj && c->depth == c->itemsArrayDepth + 2 && c->currentKey == "author_name") {
      c->authorArrayDepth = c->depth;
    } else if (c->editionsObjDepth > 0 && c->depth == c->editionsObjDepth + 1 && c->currentKey == "docs") {
      c->editionsDocsDepth = c->depth;
    }
  }
  static void onArrayEnd(void* v) {
    auto* c = static_cast<OlParseCtx*>(v);
    if (c->depth == c->itemsArrayDepth) {
      c->itemsArrayDepth = -1;
      c->done = true;
    }
    if (c->depth == c->authorArrayDepth) c->authorArrayDepth = -1;
    if (c->depth == c->editionsDocsDepth) c->editionsDocsDepth = -1;
    --c->depth;
  }
  static void onString(void* v, const char* val, size_t len) {
    auto* c = static_cast<OlParseCtx*>(v);
    if (!c->inBookObj) return;
    if (c->depth == c->itemsArrayDepth + 1 && c->currentKey == "title" && c->cur.title.empty()) {
      c->cur.title.assign(val, std::min<size_t>(len, 140));
    } else if (c->depth == c->itemsArrayDepth + 1 && c->currentKey == "key" && c->cur.workKey.empty()) {
      c->cur.workKey.assign(val, std::min<size_t>(len, 48));
    } else if (c->depth == c->authorArrayDepth && c->cur.author.empty()) {
      c->cur.author.assign(val, std::min<size_t>(len, 80));
    } else if (c->editionsDocsDepth > 0 && c->depth == c->editionsDocsDepth + 1 && c->currentKey == "title" &&
               c->editionTitle.empty()) {
      c->editionTitle.assign(val, std::min<size_t>(len, 140));
    }
  }
  static void onNumber(void* v, const char* val, size_t len) {
    auto* c = static_cast<OlParseCtx*>(v);
    if (c->inBookObj && c->depth == c->itemsArrayDepth + 1 && c->currentKey == "first_publish_year" &&
        c->cur.year.empty()) {
      c->cur.year.assign(val, std::min<size_t>(len, 8));
    }
  }
  static void onBool(void*, bool) {}
  static void onNull(void*) {}
};

// ---- Streaming Open Library work detail (/works/OL...W.json) parser ---------

struct WorkDetailParseCtx {
  std::string description;
  int depth = 0;
  bool inDescObj = false;
  bool done = false;
  std::string currentKey;

  static void onKey(void* v, const char* key, size_t len) {
    static_cast<WorkDetailParseCtx*>(v)->currentKey.assign(key, len);
  }
  static void onObjectStart(void* v) {
    auto* c = static_cast<WorkDetailParseCtx*>(v);
    ++c->depth;
    if (c->depth == 2 && c->currentKey == "description") {
      c->inDescObj = true;
    }
  }
  static void onObjectEnd(void* v) {
    auto* c = static_cast<WorkDetailParseCtx*>(v);
    if (c->depth == 2 && c->inDescObj) c->inDescObj = false;
    --c->depth;
  }
  static void onArrayStart(void* v) { ++static_cast<WorkDetailParseCtx*>(v)->depth; }
  static void onArrayEnd(void* v) { --static_cast<WorkDetailParseCtx*>(v)->depth; }
  static void onString(void* v, const char* val, size_t len) {
    auto* c = static_cast<WorkDetailParseCtx*>(v);
    if (c->done) return;
    if ((c->depth == 1 && c->currentKey == "description") || (c->inDescObj && c->depth == 2 && c->currentKey == "value")) {
      // Collapse whitespace/newlines and cap at 420 chars for crisp e-ink preview.
      c->description.reserve(std::min<size_t>(len, 424));
      bool lastSpace = true;
      for (size_t i = 0; i < len && c->description.size() < 420; ++i) {
        const unsigned char ch = static_cast<unsigned char>(val[i]);
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
          if (!lastSpace) {
            c->description.push_back(' ');
            lastSpace = true;
          }
        } else if (ch >= 0x20) {
          c->description.push_back(static_cast<char>(ch));
          lastSpace = false;
        }
      }
      while (!c->description.empty() && c->description.back() == ' ') c->description.pop_back();
      if (len > 420 && !c->description.empty()) c->description += "...";
      c->done = true;
    }
  }
  static void onNumber(void*, const char*, size_t) {}
  static void onBool(void*, bool) {}
  static void onNull(void*) {}
};

// ---- Streaming open-slum.org/status.json LibGen mirror parser ---------------

struct SlumMirror {
  std::string url;
  int latencyMs = 999999;
};

struct SlumParseCtx {
  std::vector<SlumMirror>* out = nullptr;
  int depth = 0;
  int sitesArrayDepth = -1;
  int domainsArrayDepth = -1;
  bool inLibgenSite = false;
  bool inDomainObj = false;
  bool inLastCheck = false;
  bool finishedLibgen = false;
  std::string currentKey;

  std::string domUrl;
  std::string domStatus;
  bool hasProtection = false;
  int domLatency = 999999;

  static void onKey(void* v, const char* key, size_t len) {
    static_cast<SlumParseCtx*>(v)->currentKey.assign(key, len);
  }
  static void onObjectStart(void* v) {
    auto* c = static_cast<SlumParseCtx*>(v);
    ++c->depth;
    if (c->sitesArrayDepth > 0 && c->depth == c->sitesArrayDepth + 1) {
      c->inLibgenSite = false;
    } else if (c->inLibgenSite && c->domainsArrayDepth > 0 && c->depth == c->domainsArrayDepth + 1) {
      c->inDomainObj = true;
      c->inLastCheck = false;
      c->domUrl.clear();
      c->domStatus.clear();
      c->hasProtection = false;
      c->domLatency = 999999;
    } else if (c->inDomainObj && c->currentKey == "last_check") {
      c->inLastCheck = true;
    }
  }
  static void onObjectEnd(void* v) {
    auto* c = static_cast<SlumParseCtx*>(v);
    if (c->inLastCheck && c->depth == c->domainsArrayDepth + 2) {
      c->inLastCheck = false;
    } else if (c->inDomainObj && c->depth == c->domainsArrayDepth + 1) {
      if (c->domStatus == "UP" && !c->hasProtection && c->domUrl.rfind("https://libgen.", 0) == 0) {
        c->out->push_back(SlumMirror{c->domUrl, c->domLatency});
      }
      c->inDomainObj = false;
    } else if (c->sitesArrayDepth > 0 && c->depth == c->sitesArrayDepth + 1) {
      if (c->inLibgenSite) c->finishedLibgen = true;
      c->inLibgenSite = false;
    }
    --c->depth;
  }
  static void onArrayStart(void* v) {
    auto* c = static_cast<SlumParseCtx*>(v);
    ++c->depth;
    if (c->depth == 2 && c->currentKey == "sites") {
      c->sitesArrayDepth = c->depth;
    } else if (c->inLibgenSite && c->currentKey == "domains") {
      c->domainsArrayDepth = c->depth;
    }
  }
  static void onArrayEnd(void* v) {
    auto* c = static_cast<SlumParseCtx*>(v);
    if (c->depth == c->sitesArrayDepth) c->sitesArrayDepth = -1;
    if (c->depth == c->domainsArrayDepth) c->domainsArrayDepth = -1;
    --c->depth;
  }
  static void onString(void* v, const char* val, size_t len) {
    auto* c = static_cast<SlumParseCtx*>(v);
    if (c->sitesArrayDepth > 0 && c->depth == c->sitesArrayDepth + 1 && c->currentKey == "id") {
      if (len == 6 && std::memcmp(val, "libgen", 6) == 0) c->inLibgenSite = true;
    } else if (c->inDomainObj && !c->inLastCheck) {
      if (c->currentKey == "url")
        c->domUrl.assign(val, len);
      else if (c->currentKey == "status")
        c->domStatus.assign(val, len);
    } else if (c->inLastCheck && c->currentKey == "protection_type") {
      if (len > 0) c->hasProtection = true;
    }
  }
  static void onNumber(void* v, const char* val, size_t len) {
    auto* c = static_cast<SlumParseCtx*>(v);
    if (c->inLastCheck && c->currentKey == "latency_ms") {
      c->domLatency = std::atoi(std::string(val, len).c_str());
    }
  }
  static void onBool(void*, bool) {}
  static void onNull(void*) {}
};

// ---- Streaming LibGen HTML row scorer ---------------------------------------

struct LibgenRowMatch {
  std::string bestMd5;
  int bestScore = -10000;
  std::vector<std::string> titleWords;
  std::string authorSurname;

  // True when we have a high-confidence English EPUB match (English + author +
  // most title words) so we can abort the remaining ~80 KB of HTML immediately.
  bool hasStrongMatch() const { return !bestMd5.empty() && bestScore >= 95; }

  void evaluateRow(const std::string& rowHtml) {
    const size_t adsPos = rowHtml.find("ads.php?md5=");
    if (adsPos == std::string::npos || !isHex32(rowHtml.c_str() + adsPos + 12, rowHtml.size() - (adsPos + 12))) {
      return;
    }
    const std::string md5 = toLowerAscii(rowHtml.substr(adsPos + 12, 32));

    std::vector<std::string> cols;
    cols.reserve(9);
    size_t pos = 0;
    while (cols.size() < 9) {
      const size_t tdOpen = rowHtml.find("<td", pos);
      if (tdOpen == std::string::npos) break;
      const size_t tdStart = rowHtml.find('>', tdOpen);
      if (tdStart == std::string::npos) break;
      const size_t tdEnd = rowHtml.find("</td>", tdStart + 1);
      if (tdEnd == std::string::npos) break;
      cols.push_back(stripHtmlTags(rowHtml.substr(tdStart + 1, tdEnd - tdStart - 1)));
      pos = tdEnd + 5;
    }
    if (cols.size() < 8) return;

    if (toLowerAscii(cols[7]) != "epub") return;

    int score = 0;
    const std::string lang = toLowerAscii(cols[4]);
    if (lang.empty() || lang == "en" || lang.find("english") != std::string::npos) {
      score += 40;
    } else {
      score -= 30;
    }

    const std::string hayTitle = toLowerAscii(cols[0]);
    const std::string hayAuthor = toLowerAscii(cols[1]);

    int titleHits = 0;
    for (const auto& w : titleWords) {
      if (hayTitle.find(w) != std::string::npos) ++titleHits;
    }
    if (!titleWords.empty()) {
      score += (titleHits * 40) / static_cast<int>(titleWords.size());
    }

    bool authorHit = false;
    if (!authorSurname.empty() &&
        (hayAuthor.find(authorSurname) != std::string::npos || hayTitle.find(authorSurname) != std::string::npos)) {
      authorHit = true;
      score += 30;
    }

    if (!titleWords.empty() && titleHits == 0) return;
    if (!authorSurname.empty() && !authorHit && titleHits < static_cast<int>((titleWords.size() * 6 + 9) / 10)) {
      return;
    }

    if (score > bestScore) {
      bestScore = score;
      bestMd5 = md5;
    }
  }
};

}  // namespace

void OpenLibraryActivity::onEnter() {
  CatalogActivity::onEnter();
  // Proactively free SD-font glyph caches so Wi-Fi/TLS have maximum SRAM up front.
  if (auto* fcm = renderer.getFontCacheManager()) {
    fcm->releaseSdFontCaches();
  }
  olHttp.setTimeout(15000);
  olHttp.setReuse(true);
  olHttp.setFollowRedirects(3);
  olHttp.setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
  flashIndex.mount();
  // Kick off saved Wi-Fi in the background and show the shelves menu immediately
  // (0 ms perceived wait while browsing shelves or typing a search query).
  startSavedWifiAsync();
  loadRecentSearches();
  showHomeMenu();
}

void OpenLibraryActivity::onExit() {
  olHttp.end();
  releaseBooks();
  flashIndex.unmount();
  CatalogActivity::onExit();
}

void OpenLibraryActivity::startBrowse() {
  if (view == View::BOOKS && !currentUrl.empty()) {
    fetchOpenLibraryList(currentTitle, currentUrl);
  } else {
    showHomeMenu();
  }
}

void OpenLibraryActivity::retryBrowse() {
  if (view == View::BOOKS && !currentUrl.empty()) {
    fetchOpenLibraryList(currentTitle, currentUrl);
  } else {
    showHomeMenu();
  }
}

void OpenLibraryActivity::showHomeMenu() {
  {
    RenderLock lock;
    releaseBooks();
    view = View::HOME;
    currentTitle = tr(STR_OPEN_LIBRARY);
    currentUrl.clear();
    rebuildHomeRows();
    state = State::BROWSING;
  }
  nav.reset();
  requestUpdate();
}

void OpenLibraryActivity::rebuildHomeRows() {
  rowItems.clear();
  savedRows.clear();
  rowItems.reserve(1 + std::size(SHELVES) + recentSearches.size() + (recentSearches.empty() ? 0 : 1));

  fui::ListItem searchItem;
  searchItem.label = tr(STR_SEARCH);
  searchItem.value = ">";
  searchItem.actionValue = 0;
  rowItems.push_back(searchItem);

  for (size_t i = 0; i < std::size(SHELVES); ++i) {
    fui::ListItem item;
    item.label = SHELVES[i].title;
    item.value = ">";
    item.actionValue = static_cast<int16_t>(i + 1);
    rowItems.push_back(item);
  }

  for (size_t i = 0; i < recentSearches.size(); ++i) {
    fui::ListItem item;
    item.label = recentSearches[i].c_str();
    item.subtitle = "Recent search";
    item.value = ">";
    item.actionValue = static_cast<int16_t>(1 + std::size(SHELVES) + i);
    rowItems.push_back(item);
  }

  if (!recentSearches.empty()) {
    fui::ListItem clearItem;
    clearItem.label = "Clear search history";
    clearItem.value = "×";
    clearItem.actionValue = static_cast<int16_t>(1 + std::size(SHELVES) + recentSearches.size());
    rowItems.push_back(clearItem);
  }
}

void OpenLibraryActivity::rebuildDetailRows() {
  rowItems.clear();
  savedRows.clear();
  rowItems.reserve(3);

  fui::ListItem dlItem;
  dlItem.label = "Download & Read";
  dlItem.value = ">";
  dlItem.actionValue = 0;
  rowItems.push_back(dlItem);

  if (!selectedBook.author.empty()) {
    moreByAuthorLabel = "More by " + selectedBook.author;
    fui::ListItem moreItem;
    moreItem.label = moreByAuthorLabel.c_str();
    moreItem.value = ">";
    moreItem.actionValue = 1;
    rowItems.push_back(moreItem);
  }

  fui::ListItem backItem;
  backItem.label = "Back to list";
  backItem.value = "<";
  backItem.actionValue = 2;
  rowItems.push_back(backItem);
}

void OpenLibraryActivity::rebuildBookRows(const bool checkStorage) {
  rowItems.clear();
  rowItems.reserve(books.size() + (hasOnlineSearchRow ? 1 : 0));
  if (checkStorage || savedRows.size() != books.size()) {
    savedRows.assign(books.size(), 0);
  }
  // Single directory scan instead of N sequential Storage.exists() SD lookups.
  // Lowercase-normalize filenames to match FAT32 case-insensitive Storage.exists().
  auto toLowerAscii = [](std::string s) {
    for (char& c : s) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
  };
  std::vector<std::string> existingFiles;
  if (checkStorage && !books.empty()) {
    const char* folder = SETTINGS.opdsDownloadFolder;
    const char* dirPath = (folder && folder[0] != '\0') ? folder : "/";
    HalFile dir = Storage.open(dirPath);
    if (dir && dir.isDirectory()) {
      dir.rewindDirectory();
      char nameBuf[256];
      for (HalFile f = dir.openNextFile(); f; f = dir.openNextFile()) {
        if (!f.isDirectory()) {
          f.getName(nameBuf, sizeof(nameBuf));
          if (nameBuf[0] != '\0') existingFiles.emplace_back(toLowerAscii(nameBuf));
        }
        f.close();
      }
      dir.close();
      std::sort(existingFiles.begin(), existingFiles.end());
    }
  }
  const auto fmt = static_cast<OpdsFilenameFormat>(SETTINGS.opdsFilenameFormat);
  for (size_t i = 0; i < books.size(); ++i) {
    const auto& b = books[i];
    fui::ListItem item;
    item.label = b.title.c_str();
    if (!b.subtitle.empty()) item.subtitle = b.subtitle.c_str();
    if (checkStorage && !existingFiles.empty()) {
      const std::string fname = toLowerAscii(opdsBookFilename(b.author, b.title, fmt));
      if (std::binary_search(existingFiles.begin(), existingFiles.end(), fname)) {
        savedRows[i] = 1;
      }
    }
    if (savedRows[i]) {
      item.value = tr(STR_OPDS_SAVED);
    } else if (!b.libgenMd5.empty()) {
      item.value = "Fast";
    }
    item.actionValue = static_cast<int16_t>(i);
    rowItems.push_back(item);
  }
  if (hasOnlineSearchRow) {
    fui::ListItem onlineItem;
    onlineItem.label = "Search online (Open Library)";
    onlineItem.value = ">";
    onlineItem.actionValue = static_cast<int16_t>(books.size());
    rowItems.push_back(onlineItem);
  }
}

void OpenLibraryActivity::releaseBooks() {
  closeRouting();
  hasOnlineSearchRow = false;
  rowItems.clear();
  savedRows.clear();
  books.clear();
}

std::string OpenLibraryActivity::bookPath(const Book& book) const {
  const char* folder = SETTINGS.opdsDownloadFolder;
  std::string path;
  path.reserve(96);
  if (folder[0] != '\0') path += folder;
  path += '/';
  path += opdsBookFilename(book.author, book.title, static_cast<OpdsFilenameFormat>(SETTINGS.opdsFilenameFormat));
  return path;
}

std::string OpenLibraryActivity::downloadDestination(const Book& book) const {
  const char* folder = SETTINGS.opdsDownloadFolder;
  bool haveFolder = folder[0] != '\0';
  if (haveFolder && !Storage.exists(folder) && !Storage.mkdir(folder)) {
    haveFolder = false;
  }
  std::string path;
  path.reserve(96);
  if (haveFolder) path += folder;
  path += '/';
  path += opdsBookFilename(book.author, book.title, static_cast<OpdsFilenameFormat>(SETTINGS.opdsFilenameFormat));
  return path;
}

bool OpenLibraryActivity::verifyAndRegisterEpub(const std::string& filename) {
  uint8_t magic[4] = {0};
  {
    HalFile check;
    if (Storage.openFileForRead("OLIB", filename.c_str(), check)) {
      check.read(magic, sizeof(magic));
    }
    if (check.isOpen()) check.close();
  }
  if (!(magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4)) {
    LOG_ERR("OLIB", "Not a valid EPUB (magic %02x%02x%02x%02x)", magic[0], magic[1], magic[2], magic[3]);
    Storage.remove(filename.c_str());
    fail(StrId::STR_OPDS_NOT_A_BOOK);
    return false;
  }
  clearBookCache(filename);
  library::markLibraryIndexDirty();
  return true;
}

void OpenLibraryActivity::loadRecentSearches() {
  recentSearches.clear();
  HalFile f;
  if (!Storage.openFileForRead("OLIB", RECENT_SEARCHES_PATH, f)) return;
  std::string content;
  char buf[256];
  int n;
  while ((n = f.read(buf, sizeof(buf))) > 0 && content.size() < 1024) {
    content.append(buf, static_cast<size_t>(n));
  }
  f.close();

  size_t pos = 0;
  while (pos < content.size() && recentSearches.size() < MAX_RECENT_SEARCHES) {
    size_t nl = content.find('\n', pos);
    if (nl == std::string::npos) nl = content.size();
    std::string line = content.substr(pos, nl - pos);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (!line.empty()) recentSearches.push_back(std::move(line));
    pos = nl + 1;
  }
}

void OpenLibraryActivity::recordRecentSearch(const std::string& query) {
  std::string clean = sanitizeField(query);
  while (!clean.empty() && clean.back() == ' ') clean.pop_back();
  if (clean.empty()) return;

  const std::string lower = toLowerAscii(clean);
  recentSearches.erase(std::remove_if(recentSearches.begin(), recentSearches.end(),
                                      [&](const std::string& s) { return toLowerAscii(s) == lower; }),
                       recentSearches.end());
  recentSearches.insert(recentSearches.begin(), std::move(clean));
  if (recentSearches.size() > MAX_RECENT_SEARCHES) recentSearches.resize(MAX_RECENT_SEARCHES);

  ensureCacheDir();
  HalFile f;
  if (!Storage.openFileForWrite("OLIB", RECENT_SEARCHES_PATH, f)) return;
  for (const auto& q : recentSearches) {
    f.write(reinterpret_cast<const uint8_t*>(q.data()), q.size());
    f.write(reinterpret_cast<const uint8_t*>("\n"), 1);
  }
  f.close();
}

void OpenLibraryActivity::clearRecentSearches() {
  Storage.remove(RECENT_SEARCHES_PATH);
  {
    RenderLock lock;
    recentSearches.clear();
    searchQuery.clear();
    if (view == View::HOME) {
      rebuildHomeRows();
    }
  }
  nav.reset();
  requestUpdate();
}

bool OpenLibraryActivity::loadCachedMirrors() {
  HalFile f;
  if (!Storage.openFileForRead("OLIB", MIRRORS_CACHE_PATH, f)) return false;
  std::string content;
  char buf[256];
  int n;
  while ((n = f.read(buf, sizeof(buf))) > 0 && content.size() < 1024) {
    content.append(buf, static_cast<size_t>(n));
  }
  f.close();

  std::vector<std::string> loaded;
  size_t pos = 0;
  while (pos < content.size()) {
    size_t nl = content.find('\n', pos);
    if (nl == std::string::npos) nl = content.size();
    std::string line = content.substr(pos, nl - pos);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.rfind("https://libgen.", 0) == 0) loaded.push_back(std::move(line));
    pos = nl + 1;
  }
  if (loaded.empty()) return false;
  libgenMirrors = std::move(loaded);
  mirrorsFromCache = true;
  LOG_INF("OLIB", "Loaded %u cached LibGen mirrors from SD", static_cast<unsigned>(libgenMirrors.size()));
  return true;
}

void OpenLibraryActivity::saveCachedMirrors() const {
  if (libgenMirrors.empty()) return;
  ensureCacheDir();
  HalFile f;
  if (!Storage.openFileForWrite("OLIB", MIRRORS_CACHE_PATH, f)) return;
  for (const auto& m : libgenMirrors) {
    f.write(reinterpret_cast<const uint8_t*>(m.data()), m.size());
    f.write(reinterpret_cast<const uint8_t*>("\n"), 1);
  }
  f.close();
}

std::string OpenLibraryActivity::shelfCachePath(const int shelfIdx) {
  return std::string(CACHE_DIR) + "/ol_shelf_" + std::to_string(shelfIdx) + ".txt";
}

void OpenLibraryActivity::saveBookListTo(const char* path) const {
  if (books.empty()) return;
  ensureCacheDir();
  HalFile f;
  if (!Storage.openFileForWrite("OLIB", path, f)) return;
  for (const auto& b : books) {
    std::string line = sanitizeField(b.title) + "\t" + sanitizeField(b.author) + "\t" + sanitizeField(b.year) + "\t" +
                       sanitizeField(b.workKey) + "\n";
    f.write(reinterpret_cast<const uint8_t*>(line.data()), line.size());
  }
  f.close();
}

bool OpenLibraryActivity::loadBookListFrom(const char* path) {
  HalFile f;
  if (!Storage.openFileForRead("OLIB", path, f)) return false;
  std::string content;
  char buf[256];
  int n;
  while ((n = f.read(buf, sizeof(buf))) > 0 && content.size() < 4096) {
    content.append(buf, static_cast<size_t>(n));
  }
  f.close();

  std::vector<Book> restored;
  size_t pos = 0;
  while (pos < content.size() && restored.size() < MAX_BOOKS) {
    size_t nl = content.find('\n', pos);
    if (nl == std::string::npos) nl = content.size();
    std::string line = content.substr(pos, nl - pos);
    pos = nl + 1;
    const size_t t1 = line.find('\t');
    if (t1 == std::string::npos) continue;
    const size_t t2 = line.find('\t', t1 + 1);
    if (t2 == std::string::npos) continue;
    const size_t t3 = line.find('\t', t2 + 1);
    Book b;
    b.title = line.substr(0, t1);
    b.author = line.substr(t1 + 1, t2 - t1 - 1);
    if (t3 == std::string::npos) {
      b.year = line.substr(t2 + 1);
    } else {
      b.year = line.substr(t2 + 1, t3 - t2 - 1);
      b.workKey = line.substr(t3 + 1);
    }
    b.subtitle = b.author;
    if (!b.year.empty()) {
      if (!b.subtitle.empty()) b.subtitle += " · ";
      b.subtitle += b.year;
    }
    if (!b.title.empty()) restored.push_back(std::move(b));
  }
  if (restored.empty()) return false;

  RenderLock lock;
  books = std::move(restored);
  rebuildBookRows();
  state = State::BROWSING;
  lock.unlock();
  requestUpdate();
  return true;
}

void OpenLibraryActivity::openBookDetail(const int index) {
  if (index < 0 || index >= static_cast<int>(books.size())) return;
  Book chosen = books[index];
  {
    RenderLock lock;
    selectedBook = chosen;
    selectedBookIndex = index;
    selectedSynopsis.clear();
    view = View::DETAIL;
    rebuildDetailRows();
    state = State::BROWSING;
  }
  nav.reset();

  // Fetch synopsis over plain HTTP (~250ms, no TLS) if we have a workKey.
  // Skip blocking beginLoading() full-screen refresh so we don't pay an extra
  // e-ink refresh just to flash a spinner for ~250 ms.
  if (!chosen.workKey.empty()) {
    std::string synopsis = fetchWorkSynopsis(chosen.workKey);
    RenderLock lock;
    selectedSynopsis = std::move(synopsis);
    rebuildDetailRows();
    state = State::BROWSING;
  }
  requestUpdate();
}

void OpenLibraryActivity::returnToBookList() {
  const int restoreIdx = selectedBookIndex;
  {
    RenderLock lock;
    view = View::BOOKS;
    selectedSynopsis.clear();
    rebuildBookRows(/*checkStorage=*/false);
    state = State::BROWSING;
  }
  nav.reset();
  if (restoreIdx >= 0 && restoreIdx < static_cast<int>(books.size())) {
    nav.selected = restoreIdx;
  }
  requestUpdate();
}

bool OpenLibraryActivity::fetchOpenLibraryStream(const std::string& url,
                                                 const freeink::SecureHttpClient::DataCallback& onData) {
  WifiPowerSaveGuard psGuard;
  if (!olHttp.begin(url)) return false;
  olHttp.addHeader("Accept", "application/json");
  GzipPushStream gzip;
  const bool canGzip = gzip.init();
  if (canGzip) {
    olHttp.addHeader("Accept-Encoding", "gzip");
  }
  bool checkedEncoding = false;
  bool isGzip = false;
  bool gzipErr = false;
  const int status = olHttp.GET([&](const uint8_t* data, const size_t len) {
    if (!checkedEncoding) {
      checkedEncoding = true;
      const std::string* enc = olHttp.getUniqueHeader("content-encoding");
      isGzip = canGzip && enc != nullptr && enc->find("gzip") != std::string::npos;
    }
    if (!isGzip) {
      return onData(data, len);
    }
    if (gzipErr) return true;  // drain remaining bytes to preserve HTTP/1.1 keep-alive
    auto emit = [](void* ctx, const uint8_t* out, size_t outLen) -> bool {
      return (*static_cast<const freeink::SecureHttpClient::DataCallback*>(ctx))(out, outLen);
    };
    if (!gzip.push(data, len, emit, const_cast<freeink::SecureHttpClient::DataCallback*>(&onData))) {
      gzipErr = true;
    }
    return true;
  });
  return status >= 200 && status < 300 && !gzipErr;
}

std::string OpenLibraryActivity::fetchWorkSynopsis(const std::string& workKey) {
  if (workKey.empty() || workKey[0] != '/') return {};
  if (!wifiConnected() && !waitForSavedWifi(4000)) return {};

  std::string url = "http://openlibrary.org" + workKey + ".json";
  WorkDetailParseCtx ctx;
  JsonCallbacks cb{&ctx,
                   WorkDetailParseCtx::onKey,
                   WorkDetailParseCtx::onString,
                   WorkDetailParseCtx::onNumber,
                   WorkDetailParseCtx::onBool,
                   WorkDetailParseCtx::onNull,
                   WorkDetailParseCtx::onObjectStart,
                   WorkDetailParseCtx::onObjectEnd,
                   WorkDetailParseCtx::onArrayStart,
                   WorkDetailParseCtx::onArrayEnd};
  StreamingJsonParser parser(cb);

  fetchOpenLibraryStream(url, [&parser, &ctx](const uint8_t* data, const size_t len) {
    if (!ctx.done && !parser.hasError()) {
      parser.feed(reinterpret_cast<const char*>(data), len);
    }
    // Always return true so the small response drains cleanly and keeps HTTP/1.1 keep-alive warm.
    return true;
  });
  return ctx.description;
}

void OpenLibraryActivity::activateIndex(const int index) {
  if (index < 0 || index >= static_cast<int>(rowItems.size())) return;
  app.clearTapFlash();

  if (view == View::HOME) {
    if (index == 0) {
      launchSearch();
      return;
    }
    const size_t shelfIdx = static_cast<size_t>(index - 1);
    if (shelfIdx < std::size(SHELVES)) {
      currentShelfIndex = static_cast<int>(shelfIdx);
      const std::string cacheFile = shelfCachePath(currentShelfIndex);
      if ((shelfFetchedMask & (1u << shelfIdx)) != 0) {
        {
          RenderLock lock;
          releaseBooks();
          view = View::BOOKS;
          currentTitle = SHELVES[shelfIdx].title;
          currentUrl = SHELVES[shelfIdx].url;
        }
        nav.reset();
        if (loadBookListFrom(cacheFile.c_str())) return;
      }
      fetchOpenLibraryList(SHELVES[shelfIdx].title, SHELVES[shelfIdx].url);
      return;
    }
    const size_t recentIdx = shelfIdx - std::size(SHELVES);
    if (recentIdx < recentSearches.size()) {
      performSearch(recentSearches[recentIdx]);
    } else if (!recentSearches.empty() && recentIdx == recentSearches.size()) {
      clearRecentSearches();
    }
    return;
  }

  if (view == View::DETAIL) {
    const int16_t action = rowItems[index].actionValue;
    if (action == 0) {
      Book chosen = selectedBook;
      saveBookListTo(LAST_LIST_CACHE_PATH);
      downloadBook(std::move(chosen));
    } else if (action == 1 && !selectedBook.author.empty()) {
      performSearch(selectedBook.author);
    } else {
      returnToBookList();
    }
    return;
  }

  if (hasOnlineSearchRow && index == static_cast<int>(books.size())) {
    hasOnlineSearchRow = false;
    std::string url = "http://openlibrary.org/search.json?q=" + urlEncode(searchQuery) +
                      "&language=eng&lang=en&limit=15&fields=title,author_name,first_publish_year,key,editions,editions.title";
    fetchOpenLibraryList("\"" + searchQuery + "\"", url);
    return;
  }

  if (index >= static_cast<int>(books.size())) return;
  if (isSavedRow(index)) {
    std::string path = bookPath(books[index]);
    APP_STATE.openEpubPath = path;
    APP_STATE.saveToFile();
    if (!teardownWifiWithoutReboot()) silentRestartToReader();
    activityManager.goToReader(std::move(path));
    return;
  }

  openBookDetail(index);
}

void OpenLibraryActivity::performSearch(const std::string& query) {
  if (query.empty()) {
    requestUpdate();
    return;
  }
  searchQuery = query;
  recordRecentSearch(query);
  currentShelfIndex = -1;

  // Try the zero-RAM memory-mapped flash index first (~5-15 ms, completely offline!).
  if (flashIndex.isMounted()) {
    auto hits = flashIndex.search(query, MAX_BOOKS);
    if (!hits.empty()) {
      std::vector<Book> found;
      found.reserve(hits.size());
      for (auto& h : hits) {
        Book b;
        b.title = std::move(h.title);
        b.author = std::move(h.author);
        b.year = std::move(h.year);
        b.libgenMd5 = std::move(h.md5Hex);
        b.subtitle = b.author;
        if (!b.year.empty()) {
          if (!b.subtitle.empty()) b.subtitle += " · ";
          b.subtitle += b.year;
        }
        found.push_back(std::move(b));
      }
      {
        RenderLock lock;
        releaseBooks();
        view = View::BOOKS;
        currentTitle = "\"" + query + "\"";
        currentUrl = "http://openlibrary.org/search.json?q=" + urlEncode(query) +
                     "&language=eng&lang=en&limit=15&fields=title,author_name,first_publish_year,key,editions,editions.title";
        hasOnlineSearchRow = true;
        books = std::move(found);
        rebuildBookRows();
        state = State::BROWSING;
      }
      nav.reset();
      requestUpdate();
      return;
    }
  }

  hasOnlineSearchRow = false;
  // Plain HTTP (~300ms, zero TLS handshake) + minimal fields + English edition titles.
  std::string url = "http://openlibrary.org/search.json?q=" + urlEncode(query) +
                    "&language=eng&lang=en&limit=15&fields=title,author_name,first_publish_year,key,editions,editions.title";
  fetchOpenLibraryList("\"" + query + "\"", url);
}

void OpenLibraryActivity::onBackButton() {
  if (state == State::ERROR) {
    if (view == View::DETAIL) {
      returnToBookList();
    } else if (view == View::BOOKS) {
      showHomeMenu();
    } else {
      onGoHome();
    }
    return;
  }
  if (view == View::DETAIL) {
    returnToBookList();
    return;
  }
  if (view == View::BOOKS) {
    showHomeMenu();
    return;
  }
  onGoHome();
}

void OpenLibraryActivity::downloadFinished(bool) {
  if (view == View::DETAIL) view = View::BOOKS;
  // Restore the book list instantly from SD cache instead of re-fetching Open Library!
  if (view == View::BOOKS && loadBookListFrom(LAST_LIST_CACHE_PATH)) return;
  if (view == View::BOOKS && !currentUrl.empty()) {
    fetchOpenLibraryList(currentTitle, currentUrl);
  } else {
    showHomeMenu();
  }
}

void OpenLibraryActivity::buildScreen(UiScreen& screen) {
  screenHeader(screen, currentTitle.empty() ? tr(STR_OPEN_LIBRARY) : currentTitle.c_str());
  if (state == State::DOWNLOADING && !prepareLine.empty()) {
    catalogCenteredBlock(screen, {{statusMessage.c_str(), true}, {prepareLine.c_str()}});
    return;
  }
  if (buildStatusScreen(screen, /*boldError=*/false, /*showDownloadTotal=*/true)) return;

  if (view == View::DETAIL) {
    const auto& theme = screen.theme();
    const int16_t pad = static_cast<int16_t>(UITheme::getInstance().getMetrics().contentSidePadding);
    const int16_t contentW = static_cast<int16_t>(screen.body().width - 2 * pad);
    const int16_t lh = screen.target().lineHeight(theme.bodyText.font);

    fui::TextStyle titleStyle = theme.bodyText;
    titleStyle.bold = true;
    titleStyle.maxLines = 3;
    const int16_t titleH = std::max(lh, fui::measureWrappedText(screen.target(), selectedBook.title.c_str(), titleStyle, contentW).height);
    screen.target().text(screen.takeTop(titleH, 6).inset(fui::Insets{0, pad, 0, pad}), selectedBook.title.c_str(), titleStyle);

    if (!selectedBook.subtitle.empty()) {
      fui::TextStyle subStyle = theme.bodyText;
      subStyle.maxLines = 2;
      const int16_t subH = std::max(lh, fui::measureWrappedText(screen.target(), selectedBook.subtitle.c_str(), subStyle, contentW).height);
      screen.target().text(screen.takeTop(subH, 10).inset(fui::Insets{0, pad, 0, pad}), selectedBook.subtitle.c_str(), subStyle);
    }

    const char* synopsisText = selectedSynopsis.empty() ? "No synopsis available on Open Library." : selectedSynopsis.c_str();
    fui::TextStyle synStyle = theme.bodyText;
    synStyle.maxLines = 8;
    const int16_t synH = std::max(lh, fui::measureWrappedText(screen.target(), synopsisText, synStyle, contentW).height);
    const int16_t actionsNeeded = static_cast<int16_t>(rowItems.size() * theme.rowHeight + 16);
    const int16_t maxSynH = std::max<int16_t>(lh * 2, static_cast<int16_t>(screen.body().height - actionsNeeded));
    screen.target().text(screen.takeTop(std::min(synH, maxSynH), 12).inset(fui::Insets{0, pad, 0, pad}), synopsisText, synStyle);

    fui::ListProps props;
    props.items = rowItems.data();
    props.count = static_cast<uint16_t>(rowItems.size());
    props.action = ACTION_ROW;
    props.inputMask = fui::InputTouch;
    props.valueInset = 8;
    syncListViewport(screen, props);
    screen.list(props);
    return;
  }

  if (rowItems.empty()) {
    screen.centeredText(tr(STR_NO_ENTRIES), screen.theme().bodyText);
    return;
  }

  fui::ListProps props;
  props.items = rowItems.data();
  props.count = static_cast<uint16_t>(rowItems.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  props.valueInset = 8;
  syncListViewport(screen, props);
  screen.list(props);
}

void OpenLibraryActivity::drawFooter() {
  MappedInputManager::Labels labels;
  switch (state) {
    case State::BROWSING: {
      const char* confirmLabel = tr(STR_OPEN);
      if (view == View::DETAIL) {
        confirmLabel = tr(STR_SELECT);
      } else if (view == View::BOOKS && nav.selected >= 0 && nav.selected < static_cast<int>(books.size())) {
        confirmLabel = isSavedRow(nav.selected) ? tr(STR_OPEN) : tr(STR_SELECT);
      }
      const char* upLabel = (view != View::DETAIL && nav.selected == 0) ? tr(STR_SEARCH) : tr(STR_DIR_UP);
      labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, upLabel, tr(STR_DIR_DOWN));
      break;
    }
    case State::DOWNLOADING:
      labels = mappedInput.mapLabels(tr(STR_CANCEL), "", "", "");
      break;
    case State::ERROR:
      labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_RETRY), "", "");
      break;
    default:
      labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
      break;
  }
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void OpenLibraryActivity::fetchOpenLibraryList(const std::string& title, const std::string& url) {
  {
    RenderLock lock;
    releaseBooks();
    view = View::BOOKS;
    currentTitle = title;
    currentUrl = url;
  }
  nav.reset();
  beginLoading();

  if (!wifiConnected() && !waitForSavedWifi(7000)) {
    launchWifiSelection();
    return;
  }

  std::vector<Book> parsed;
  parsed.reserve(MAX_BOOKS);

  OlParseCtx ctx;
  ctx.out = &parsed;
  ctx.maxBooks = MAX_BOOKS;
  JsonCallbacks cb{&ctx,
                   OlParseCtx::onKey,
                   OlParseCtx::onString,
                   OlParseCtx::onNumber,
                   OlParseCtx::onBool,
                   OlParseCtx::onNull,
                   OlParseCtx::onObjectStart,
                   OlParseCtx::onObjectEnd,
                   OlParseCtx::onArrayStart,
                   OlParseCtx::onArrayEnd};
  StreamingJsonParser parser(cb);

  const bool ok = fetchOpenLibraryStream(url, [&parser, &ctx](const uint8_t* data, const size_t len) {
    if (!ctx.done && !parser.hasError()) {
      parser.feed(reinterpret_cast<const char*>(data), len);
    }
    // Drain the remaining tail of limit=15 responses so HTTP/1.1 keep-alive stays open.
    return true;
  });

  RenderLock lock;
  if ((!ok && !ctx.done) || parser.hasError()) {
    state = State::ERROR;
    errorMessage = tr(STR_FETCH_FEED_FAILED);
    lock.unlock();
    requestUpdate();
    return;
  }

  books = std::move(parsed);
  rebuildBookRows();
  state = books.empty() ? State::ERROR : State::BROWSING;
  if (books.empty()) errorMessage = tr(STR_NO_ENTRIES);
  lock.unlock();
  if (!books.empty() && currentShelfIndex >= 0 && currentShelfIndex < static_cast<int>(std::size(SHELVES))) {
    saveBookListTo(shelfCachePath(currentShelfIndex).c_str());
    shelfFetchedMask |= static_cast<uint8_t>(1u << currentShelfIndex);
  }
  requestUpdate();
}

void OpenLibraryActivity::ensureLibgenMirrors(const bool forceRefresh) {
  if (!forceRefresh && !libgenMirrors.empty()) return;
  if (!forceRefresh && loadCachedMirrors()) return;

  std::vector<SlumMirror> found;
  SlumParseCtx ctx;
  ctx.out = &found;
  JsonCallbacks cb{&ctx,
                   SlumParseCtx::onKey,
                   SlumParseCtx::onString,
                   SlumParseCtx::onNumber,
                   SlumParseCtx::onBool,
                   SlumParseCtx::onNull,
                   SlumParseCtx::onObjectStart,
                   SlumParseCtx::onObjectEnd,
                   SlumParseCtx::onArrayStart,
                   SlumParseCtx::onArrayEnd};
  StreamingJsonParser parser(cb);

  HttpDownloader::FetchOptions opts;
  opts.accept = "application/json";

  HttpDownloader::fetchUrl(
      SLUM_STATUS_URL,
      [&parser, &ctx](const uint8_t* data, const size_t len) {
        parser.feed(reinterpret_cast<const char*>(data), len);
        // Early-abort as soon as the `libgen` site block finishes (skips the rest of status.json).
        return !parser.hasError() && !ctx.finishedLibgen;
      },
      opts);

  if (!found.empty()) {
    std::sort(found.begin(), found.end(),
              [](const SlumMirror& a, const SlumMirror& b) { return a.latencyMs < b.latencyMs; });
    libgenMirrors.clear();
    for (const auto& m : found) libgenMirrors.push_back(m.url);
    mirrorsFromCache = false;
    saveCachedMirrors();
    LOG_INF("OLIB", "Refreshed %u LibGen mirrors from open-slum.org", static_cast<unsigned>(libgenMirrors.size()));
    return;
  }

  if (libgenMirrors.empty()) {
    libgenMirrors = {"https://libgen.bz", "https://libgen.li", "https://libgen.vg"};
    mirrorsFromCache = false;
    LOG_INF("OLIB", "Using fallback LibGen mirrors");
  }
}

/**
 * Resolves a book to a direct EPUB download URL using ONE reused TLS 1.3
 * connection per LibGen mirror across all three steps:
 *   1. GET /index.php?req=...   (finds best English EPUB MD5)
 *   2. GET /ads.php?md5=...     (reuses TLS socket; extracts get.php?md5=...&key=...)
 *   3. HEAD /get.php?md5=...    (reuses TLS socket; captures 307 Location to CDN)
 *
 * Returning the CDN URL lets downloadFile() stream the EPUB over plain HTTP
 * (skipping a second TLS handshake and all wolfSSL bulk decryption overhead).
 */
std::string OpenLibraryActivity::resolveLibgenDownloadUrl(const Book& book) {
  std::string query = book.title;
  if (!book.author.empty()) {
    query += ' ';
    query += book.author;
  }
  if (query.empty()) return {};

  WifiPowerSaveGuard psGuard;

  for (int pass = 0; pass < 2; ++pass) {
    bool anyMirrorResponded = false;

    for (const auto& mirror : libgenMirrors) {
      freeink::SecureHttpClient http;
      http.setInsecure();
      http.setTimeout(15000);
      http.setReuse(true);
      http.setFollowRedirects(0);
      http.setUserAgent(LIBGEN_UA);

      std::string buf;
      buf.reserve(4096);
      std::string targetMd5 = book.libgenMd5;

      // Step 1: Search LibGen only if we don't already have a pre-computed MD5
      // from FlashBookIndex (skipping index.php saves ~1.5-2s!).
      if (targetMd5.empty()) {
        const std::string searchUrl = mirror + "/index.php?req=" + urlEncode(query) +
                                      "&columns%5B%5D=t&columns%5B%5D=a"
                                      "&objects%5B%5D=f&topics%5B%5D=l&topics%5B%5D=f&res=25&filesuns=all";
        if (!http.begin(searchUrl)) continue;

        LibgenRowMatch matcher;
        matcher.titleWords = tokenizeWords(book.title);
        const auto authorWords = tokenizeWords(book.author);
        if (!authorWords.empty()) matcher.authorSurname = authorWords.back();

        bool inTable = false;

        const int searchStatus = http.GET([&](const uint8_t* data, const size_t len) {
          if (matcher.hasStrongMatch()) return true;  // drain quickly, keep TLS socket alive
          buf.append(reinterpret_cast<const char*>(data), len);
          if (!inTable) {
            const size_t tpos = buf.find("tablelibgen");
            if (tpos == std::string::npos) {
              if (buf.size() > 64) buf.erase(0, buf.size() - 64);
              return true;
            }
            buf.erase(0, tpos);
            inTable = true;
          }
          while (true) {
            const size_t trStart = buf.find("<tr");
            if (trStart == std::string::npos) {
              if (buf.size() > 16) buf.erase(0, buf.size() - 16);
              break;
            }
            const size_t trEnd = buf.find("</tr>", trStart);
            if (trEnd == std::string::npos) {
              if (trStart > 0) buf.erase(0, trStart);
              if (buf.size() > 8192) buf.clear();
              break;
            }
            matcher.evaluateRow(buf.substr(trStart, trEnd - trStart + 5));
            buf.erase(0, trEnd + 5);
            if (matcher.hasStrongMatch()) {
              buf.clear();
              break;
            }
          }
          return true;
        });

        if (searchStatus == 200) anyMirrorResponded = true;
        if (searchStatus != 200) continue;       // mirror unreachable; try next
        if (matcher.bestMd5.empty()) return {};  // mirror worked; book not on LibGen
        targetMd5 = matcher.bestMd5;
      }

      // Step 2: Fetch ads.php on the ALREADY-OPEN TLS connection (0 ms handshake).
      const std::string adsUrl = mirror + "/ads.php?md5=" + targetMd5;
      if (!http.begin(adsUrl)) continue;

      buf.clear();
      std::string foundHref;
      const int adsStatus = http.GET([&](const uint8_t* data, const size_t len) {
        if (!foundHref.empty()) return true;  // drain remaining few KB to keep TLS socket alive
        buf.append(reinterpret_cast<const char*>(data), len);
        const size_t pos = buf.find("get.php?md5=");
        if (pos != std::string::npos) {
          size_t end = pos;
          while (end < buf.size() && buf[end] != '"' && buf[end] != '\'' && buf[end] != '<' &&
                 !std::isspace(static_cast<unsigned char>(buf[end]))) {
            ++end;
          }
          if (end < buf.size()) {
            foundHref = buf.substr(pos, end - pos);
            size_t amp = 0;
            while ((amp = foundHref.find("&amp;", amp)) != std::string::npos) {
              foundHref.replace(amp, 5, "&");
            }
            buf.clear();
          }
        }
        if (buf.size() > 512) buf.erase(0, buf.size() - 256);
        return true;
      });
      if (adsStatus != 200 || foundHref.empty()) continue;

      const std::string getUrl = mirror + "/" + foundHref;

      // Step 3: HEAD get.php on the SAME TLS connection (0 ms handshake, 0 body)
      // to grab the 307 CDN redirect so bulk download can run over plain HTTP.
      if (http.begin(getUrl)) {
        const auto discard = [](const uint8_t*, size_t) { return true; };
        const int headStatus = http.sendRequest("HEAD", nullptr, 0, discard);
        if (headStatus == 301 || headStatus == 302 || headStatus == 303 || headStatus == 307 || headStatus == 308) {
          const std::string loc = http.getHeader("location");
          if (!loc.empty()) {
            std::string resolved;
            if (freeink::SecureHttpClient::resolveUrl(getUrl, loc, resolved)) {
              LOG_INF("OLIB", "Resolved CDN URL on reused TLS socket");
              return resolved;
            }
          }
        }
      }
      return getUrl;
    }

    if (pass == 0 && !anyMirrorResponded && mirrorsFromCache) {
      ensureLibgenMirrors(/*forceRefresh=*/true);
      continue;
    }
    break;
  }

  return {};
}

void OpenLibraryActivity::downloadBook(Book book) {
  const unsigned long tapStartMs = millis();
  // Close any idle Open Library keep-alive socket before LibGen TLS & download.
  olHttp.end();
  const std::string filename = downloadDestination(book);
  // Set prepareLine BEFORE beginDownload() so beginDownload's single
  // requestUpdate(true) renders it in one pass while LibGen resolves.
  {
    RenderLock lock;
    releaseBooks();
    prepareLine = "Finding EPUB on LibGen...";
  }
  beginDownload(book.title);

  if (!wifiConnected() && !waitForSavedWifi(7000)) {
    RenderLock lock;
    prepareLine.clear();
    lock.unlock();
    launchWifiSelection();
    return;
  }

  ensureLibgenMirrors();

  const unsigned long resolveStartMs = millis();
  const std::string downloadUrl = resolveLibgenDownloadUrl(book);
  const unsigned long resolveMs = millis() - resolveStartMs;
  if (downloadUrl.empty()) {
    RenderLock lock;
    prepareLine.clear();
    state = State::ERROR;
    errorMessage = "EPUB not found on LibGen.";
    lock.unlock();
    requestUpdate();
    return;
  }

  {
    RenderLock lock;
    prepareLine.clear();
  }

  // Prefer plain HTTP for the CDN bulk EPUB transfer: skips a second TLS 1.3
  // handshake and wolfSSL software decryption (~4-5x faster on ESP32-C3).
  // Keep the framebuffer live so CatalogActivity renders the real-time progress bar.
  const unsigned long xferStartMs = millis();
  HttpDownloader::DownloadError result = HttpDownloader::HTTP_ERROR;
  if (downloadUrl.rfind("https://", 0) == 0 && downloadUrl.find("libgen.") == std::string::npos) {
    const std::string httpUrl = "http://" + downloadUrl.substr(8);
    result = downloadFile(httpUrl, filename);
    if (result == HttpDownloader::HTTP_ERROR) {
      result = downloadFile(downloadUrl, filename);
    }
  } else {
    result = downloadFile(downloadUrl, filename);
  }
  const unsigned long xferMs = millis() - xferStartMs;

  if (result == HttpDownloader::OK) {
    if (!verifyAndRegisterEpub(filename)) return;
    // Jump straight into reading the freshly downloaded book (zero reboot when
    // heap is healthy after esp_wifi_deinit(), saving ~2s!).
    APP_STATE.openEpubPath = filename;
    APP_STATE.saveToFile();
    const bool noReboot = teardownWifiWithoutReboot();
    LOG_INF("OLIB", "Tap-to-reader: %lu ms total (resolve %lu ms, download %lu ms, %s)",
            millis() - tapStartMs, resolveMs, xferMs, noReboot ? "zero-reboot" : "reboot");
    if (!noReboot) silentRestartToReader();
    activityManager.goToReader(filename);
    return;
  }
  finishDownload(result);
}
