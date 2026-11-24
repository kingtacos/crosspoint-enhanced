#include "OpenLibraryActivity.h"

#include <Arduino.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <Logging.h>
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
#include "util/BookCacheUtils.h"
#include "util/OpdsFilename.h"

namespace fui = freeink::ui;

namespace {

constexpr char SLUM_STATUS_URL[] = "https://open-slum.org/status.json";

const HttpDownloader::Header BROWSER_UA{"User-Agent",
                                        "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) "
                                        "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36"};

struct ShelfDef {
  const char* title;
  const char* url;
};

constexpr ShelfDef SHELVES[] = {
    {"Trending today", "https://openlibrary.org/trending/daily.json?limit=15"},
    {"Trending this week", "https://openlibrary.org/trending/weekly.json?limit=15"},
    {"Fiction",
     "https://openlibrary.org/search.json?subject=fiction&sort=readinglog&limit=15"
     "&fields=key,title,author_name,first_publish_year,isbn"},
    {"Sci-Fi & Fantasy",
     "https://openlibrary.org/search.json?subject=science_fiction&sort=readinglog&limit=15"
     "&fields=key,title,author_name,first_publish_year,isbn"},
    {"Non-fiction",
     "https://openlibrary.org/search.json?subject=nonfiction&sort=readinglog&limit=15"
     "&fields=key,title,author_name,first_publish_year,isbn"},
    {"History",
     "https://openlibrary.org/search.json?subject=history&sort=readinglog&limit=15"
     "&fields=key,title,author_name,first_publish_year,isbn"},
    {"Mystery & Thriller",
     "https://openlibrary.org/search.json?subject=mystery&sort=readinglog&limit=15"
     "&fields=key,title,author_name,first_publish_year,isbn"},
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

// ---- Streaming Open Library JSON parser -------------------------------------

struct OlParseCtx {
  std::vector<OpenLibraryActivity::Book>* out = nullptr;
  size_t maxBooks = 15;
  int depth = 0;
  int itemsArrayDepth = -1;
  bool inBookObj = false;
  int authorArrayDepth = -1;
  int isbnArrayDepth = -1;
  std::string currentKey;
  OpenLibraryActivity::Book cur;

  static void onKey(void* v, const char* key, size_t len) {
    auto* c = static_cast<OlParseCtx*>(v);
    c->currentKey.assign(key, len);
  }
  static void onObjectStart(void* v) {
    auto* c = static_cast<OlParseCtx*>(v);
    ++c->depth;
    if (c->itemsArrayDepth > 0 && c->depth == c->itemsArrayDepth + 1 && !c->inBookObj) {
      c->inBookObj = true;
      c->cur = {};
    }
  }
  static void onObjectEnd(void* v) {
    auto* c = static_cast<OlParseCtx*>(v);
    if (c->inBookObj && c->depth == c->itemsArrayDepth + 1) {
      if (!c->cur.title.empty() && c->out->size() < c->maxBooks) {
        c->cur.subtitle = c->cur.author;
        if (!c->cur.year.empty()) {
          if (!c->cur.subtitle.empty()) c->cur.subtitle += " · ";
          c->cur.subtitle += c->cur.year;
        }
        c->out->push_back(std::move(c->cur));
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
    } else if (c->inBookObj && c->depth == c->itemsArrayDepth + 2) {
      if (c->currentKey == "author_name") {
        c->authorArrayDepth = c->depth;
      } else if (c->currentKey == "isbn") {
        c->isbnArrayDepth = c->depth;
      }
    }
  }
  static void onArrayEnd(void* v) {
    auto* c = static_cast<OlParseCtx*>(v);
    if (c->depth == c->itemsArrayDepth) c->itemsArrayDepth = -1;
    if (c->depth == c->authorArrayDepth) c->authorArrayDepth = -1;
    if (c->depth == c->isbnArrayDepth) c->isbnArrayDepth = -1;
    --c->depth;
  }
  static void onString(void* v, const char* val, size_t len) {
    auto* c = static_cast<OlParseCtx*>(v);
    if (!c->inBookObj) return;
    if (c->depth == c->itemsArrayDepth + 1 && c->currentKey == "title" && c->cur.title.empty()) {
      c->cur.title.assign(val, std::min<size_t>(len, 140));
    } else if (c->depth == c->authorArrayDepth && c->cur.author.empty()) {
      c->cur.author.assign(val, std::min<size_t>(len, 80));
    } else if (c->depth == c->isbnArrayDepth) {
      std::string clean;
      for (size_t i = 0; i < len; ++i) {
        unsigned char ch = static_cast<unsigned char>(val[i]);
        if (std::isdigit(ch) || ch == 'X' || ch == 'x') clean.push_back(static_cast<char>(std::toupper(ch)));
      }
      if (clean.size() == 13) {
        if (c->cur.isbn1.size() != 13) {
          c->cur.isbn2 = c->cur.isbn1;
          c->cur.isbn1 = std::move(clean);
        } else if (c->cur.isbn2.empty() && clean != c->cur.isbn1) {
          c->cur.isbn2 = std::move(clean);
        }
      } else if (clean.size() == 10 && c->cur.isbn1.empty()) {
        c->cur.isbn1 = std::move(clean);
      }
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
      if (c->currentKey == "url") c->domUrl.assign(val, len);
      else if (c->currentKey == "status") c->domStatus.assign(val, len);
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
  bool exactIsbn = false;

  void evaluateRow(const std::string& rowHtml) {
    // Must contain ads.php?md5=<32-hex>
    const size_t adsPos = rowHtml.find("ads.php?md5=");
    if (adsPos == std::string::npos || !isHex32(rowHtml.c_str() + adsPos + 12, rowHtml.size() - (adsPos + 12))) {
      return;
    }
    const std::string md5 = toLowerAscii(rowHtml.substr(adsPos + 12, 32));

    // Extract <td> cells (columns: 0=title, 1=author, 2=pub, 3=year, 4=lang, 5=pages, 6=size, 7=ext)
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

    const std::string ext = toLowerAscii(cols[7]);
    if (ext != "epub") return;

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

    if (!exactIsbn) {
      if (!titleWords.empty() && titleHits == 0) return;
      if (!authorSurname.empty() && !authorHit && titleHits < static_cast<int>((titleWords.size() * 6 + 9) / 10)) {
        return;
      }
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
  // Show the shelf menu immediately (0 ms) and connect to saved Wi-Fi silently
  // in the background so Wi-Fi is ready by the time you pick a shelf or search.
  startSavedWifiAsync();
  showHomeMenu();
}

void OpenLibraryActivity::onExit() {
  releaseBooks();
  CatalogActivity::onExit();
}

void OpenLibraryActivity::startBrowse() { showHomeMenu(); }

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
  rowItems.reserve(1 + std::size(SHELVES));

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
}

void OpenLibraryActivity::rebuildBookRows() {
  rowItems.clear();
  rowItems.reserve(books.size());
  savedRows.assign(books.size(), 0);
  for (size_t i = 0; i < books.size(); ++i) {
    const auto& b = books[i];
    fui::ListItem item;
    item.label = b.title.c_str();
    if (!b.subtitle.empty()) item.subtitle = b.subtitle.c_str();
    if (Storage.exists(bookPath(b).c_str())) {
      savedRows[i] = 1;
      item.value = tr(STR_OPDS_SAVED);
    }
    item.actionValue = static_cast<int16_t>(i);
    rowItems.push_back(item);
  }
}

void OpenLibraryActivity::releaseBooks() {
  closeRouting();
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
      fetchOpenLibraryList(SHELVES[shelfIdx].title, SHELVES[shelfIdx].url);
    }
    return;
  }

  if (index >= static_cast<int>(books.size())) return;
  if (isSavedRow(index)) {
    std::string path = bookPath(books[index]);
    APP_STATE.openEpubPath = path;
    APP_STATE.saveToFile();
    silentRestartToReader();
    activityManager.goToReader(std::move(path));
    return;
  }

  Book chosen = books[index];
  downloadBook(std::move(chosen));
}

void OpenLibraryActivity::performSearch(const std::string& query) {
  if (query.empty()) {
    requestUpdate();
    return;
  }
  searchQuery = query;
  std::string url = "https://openlibrary.org/search.json?q=" + urlEncode(query) +
                    "&limit=15&fields=key,title,author_name,first_publish_year,isbn";
  fetchOpenLibraryList("\"" + query + "\"", url);
}

void OpenLibraryActivity::onBackButton() {
  if (state == State::ERROR) {
    if (view == View::BOOKS) {
      showHomeMenu();
    } else {
      onGoHome();
    }
    return;
  }
  if (view == View::BOOKS) {
    showHomeMenu();
    return;
  }
  onGoHome();
}

void OpenLibraryActivity::downloadFinished(bool) {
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
      if (view == View::BOOKS && nav.selected >= 0 && nav.selected < static_cast<int>(books.size())) {
        confirmLabel = isSavedRow(nav.selected) ? tr(STR_OPEN) : tr(STR_DOWNLOAD);
      }
      const char* upLabel = (nav.selected == 0) ? tr(STR_SEARCH) : tr(STR_DIR_UP);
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

  if (!waitForSavedWifi(7000)) {
    launchWifiSelection();
    return;
  }

  std::vector<Book> parsed;
  parsed.reserve(MAX_BOOKS);

  OlParseCtx ctx;
  ctx.out = &parsed;
  ctx.maxBooks = MAX_BOOKS;
  JsonCallbacks cb{&ctx,           OlParseCtx::onKey,        OlParseCtx::onString, OlParseCtx::onNumber,
                   OlParseCtx::onBool, OlParseCtx::onNull,   OlParseCtx::onObjectStart, OlParseCtx::onObjectEnd,
                   OlParseCtx::onArrayStart, OlParseCtx::onArrayEnd};
  StreamingJsonParser parser(cb);

  HttpDownloader::FetchOptions opts;
  opts.accept = "application/json";
  opts.headers.push_back(BROWSER_UA);

  const bool ok = HttpDownloader::fetchUrl(
      url,
      [&parser](const uint8_t* data, const size_t len) {
        parser.feed(reinterpret_cast<const char*>(data), len);
        return !parser.hasError();
      },
      opts);

  RenderLock lock;
  if (!ok || parser.hasError()) {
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
  requestUpdate();
}

void OpenLibraryActivity::ensureLibgenMirrors() {
  static std::vector<std::string> cachedMirrors;
  static unsigned long cachedAtMs = 0;
  constexpr unsigned long MIRROR_TTL_MS = 15UL * 60 * 1000;

  if (!cachedMirrors.empty() && millis() - cachedAtMs < MIRROR_TTL_MS) {
    libgenMirrors = cachedMirrors;
    return;
  }
  if (!libgenMirrors.empty()) return;

  std::vector<SlumMirror> found;
  SlumParseCtx ctx;
  ctx.out = &found;
  JsonCallbacks cb{&ctx,           SlumParseCtx::onKey,        SlumParseCtx::onString, SlumParseCtx::onNumber,
                   SlumParseCtx::onBool, SlumParseCtx::onNull, SlumParseCtx::onObjectStart, SlumParseCtx::onObjectEnd,
                   SlumParseCtx::onArrayStart, SlumParseCtx::onArrayEnd};
  StreamingJsonParser parser(cb);

  HttpDownloader::FetchOptions opts;
  opts.accept = "application/json";
  opts.headers.push_back(BROWSER_UA);

  if (HttpDownloader::fetchUrl(
          SLUM_STATUS_URL,
          [&parser](const uint8_t* data, const size_t len) {
            parser.feed(reinterpret_cast<const char*>(data), len);
            return !parser.hasError();
          },
          opts) &&
      !found.empty()) {
    std::sort(found.begin(), found.end(),
              [](const SlumMirror& a, const SlumMirror& b) { return a.latencyMs < b.latencyMs; });
    for (const auto& m : found) {
      libgenMirrors.push_back(m.url);
    }
    cachedMirrors = libgenMirrors;
    cachedAtMs = millis();
    LOG_INF("OLIB", "Loaded %u LibGen mirrors from open-slum.org", static_cast<unsigned>(libgenMirrors.size()));
    return;
  }

  libgenMirrors = {"https://libgen.bz", "https://libgen.li", "https://libgen.vg"};
  LOG_INF("OLIB", "Using fallback LibGen mirrors");
}

std::string OpenLibraryActivity::searchLibgenMirrorForEpub(const std::string& mirror, const std::string& query,
                                                           const Book& book, const bool exactIsbn) {
  std::string url = mirror + "/index.php?req=" + urlEncode(query) +
                    "&columns%5B%5D=t&columns%5B%5D=a&columns%5B%5D=i"
                    "&objects%5B%5D=f&topics%5B%5D=l&topics%5B%5D=f&res=25&filesuns=all";

  LibgenRowMatch matcher;
  matcher.titleWords = tokenizeWords(book.title);
  matcher.exactIsbn = exactIsbn;
  const auto authorWords = tokenizeWords(book.author);
  if (!authorWords.empty()) matcher.authorSurname = authorWords.back();

  std::string buf;
  buf.reserve(4096);
  bool inTable = false;

  HttpDownloader::FetchOptions opts;
  opts.headers.push_back(BROWSER_UA);

  const bool ok = HttpDownloader::fetchUrl(
      url,
      [&](const uint8_t* data, const size_t len) {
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
            if (buf.size() > 8192) buf.clear();  // safety cap on malformed row
            break;
          }
          matcher.evaluateRow(buf.substr(trStart, trEnd - trStart + 5));
          buf.erase(0, trEnd + 5);
          // Early-abort once we hit a high-confidence English EPUB so we don't
          // download the remaining 80 KB of search table HTML.
          if (!matcher.bestMd5.empty() && (matcher.bestScore >= 100 || (exactIsbn && matcher.bestScore >= 40))) {
            return false;
          }
        }
        return true;
      },
      opts);

  if (!ok && matcher.bestMd5.empty()) return {};
  return matcher.bestMd5;
}

std::string OpenLibraryActivity::findLibgenMd5ForBook(const Book& book, std::string& matchedMirror) {
  struct Attempt {
    std::string query;
    bool exactIsbn;
  };
  // Title + Author hits on the first try for ~95% of books; trying random
  // Open Library edition ISBNs first often wastes 1-2 extra HTTPS round-trips.
  std::vector<Attempt> attempts;
  if (!book.title.empty()) {
    std::string q = book.title;
    if (!book.author.empty()) {
      q += ' ';
      q += book.author;
    }
    attempts.push_back({std::move(q), false});
  }
  if (!book.isbn1.empty()) attempts.push_back({book.isbn1, true});

  for (const auto& mirror : libgenMirrors) {
    bool mirrorResponded = false;
    for (const auto& att : attempts) {
      std::string md5 = searchLibgenMirrorForEpub(mirror, att.query, book, att.exactIsbn);
      if (HttpDownloader::lastStatus() == 200) mirrorResponded = true;
      if (!md5.empty()) {
        matchedMirror = mirror;
        return md5;
      }
      if (!mirrorResponded) break;  // mirror unreachable; fail over to next mirror
    }
    if (mirrorResponded) break;  // mirror worked fine, book simply not on LibGen
  }
  return {};
}

std::string OpenLibraryActivity::resolveLibgenGetUrl(const std::string& mirror, const std::string& md5) {
  std::string url = mirror + "/ads.php?md5=" + md5;
  std::string buf;
  buf.reserve(1024);
  std::string foundHref;

  HttpDownloader::FetchOptions opts;
  opts.headers.push_back(BROWSER_UA);

  HttpDownloader::fetchUrl(
      url,
      [&](const uint8_t* data, const size_t len) {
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
            // Decode &amp; -> &
            size_t amp = 0;
            while ((amp = foundHref.find("&amp;", amp)) != std::string::npos) {
              foundHref.replace(amp, 5, "&");
            }
            return false;  // got the link; abort remaining HTML
          }
        }
        if (buf.size() > 512) buf.erase(0, buf.size() - 256);
        return true;
      },
      opts);

  if (foundHref.empty()) return {};
  return mirror + "/" + foundHref;
}

void OpenLibraryActivity::downloadBook(Book book) {
  const std::string filename = downloadDestination(book);
  {
    RenderLock lock;
    releaseBooks();
    state = State::DOWNLOADING;
    statusMessage = book.title;
    downloadProgress = 0;
    downloadTotal = 0;
    cancelDownload = false;
    prepareLine = "Finding EPUB...";
  }
  // Single clean status refresh before network lookups (instead of 4-5 flashes).
  requestUpdate(true);

  ensureLibgenMirrors();

  std::string matchedMirror;
  const std::string md5 = findLibgenMd5ForBook(book, matchedMirror);
  if (md5.empty()) {
    RenderLock lock;
    prepareLine.clear();
    state = State::ERROR;
    errorMessage = "EPUB not found on LibGen.";
    lock.unlock();
    requestUpdate();
    return;
  }

  const std::string downloadUrl = resolveLibgenGetUrl(matchedMirror, md5);
  if (downloadUrl.empty()) {
    RenderLock lock;
    prepareLine.clear();
    state = State::ERROR;
    errorMessage = "Could not get LibGen download link.";
    lock.unlock();
    requestUpdate();
    return;
  }

  {
    RenderLock lock;
    prepareLine.clear();
  }

  const std::vector<HttpDownloader::Header> headers = {BROWSER_UA};
  const auto result = downloadFile(downloadUrl, filename, "", "", headers);
  if (result == HttpDownloader::OK && !verifyAndRegisterEpub(filename)) return;
  finishDownload(result);
}
