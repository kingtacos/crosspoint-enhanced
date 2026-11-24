#pragma once

#include <string>
#include <vector>

#include "activities/CatalogActivity.h"

/**
 * Standalone book browser & EPUB downloader for the Xteink X4 (no Mac needed).
 *
 * Uses Open Library for fast search & browse shelves, open-slum.org for live
 * unprotected LibGen mirror discovery (cached on SD), and LibGen plain HTTPS
 * with early-abort streaming for direct EPUB downloads straight to the SD card.
 */
class OpenLibraryActivity final : public CatalogActivity {
 public:
  struct Book {
    std::string title;
    std::string author;
    std::string year;
    std::string subtitle;
  };

  OpenLibraryActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : CatalogActivity("OpenLibrary", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;

 private:
  enum class View { HOME, BOOKS };

  static constexpr size_t MAX_BOOKS = 15;

  View view = View::HOME;
  std::string currentTitle;
  std::string currentUrl;
  std::string searchQuery;
  std::string prepareLine;
  std::vector<Book> books;
  std::vector<uint8_t> savedRows;
  std::vector<freeink::ui::ListItem> rowItems;
  std::vector<std::string> libgenMirrors;
  bool mirrorsFromCache = false;
  uint8_t shelfFetchedMask = 0;
  int currentShelfIndex = -1;

  // --- CatalogActivity / UiListActivity contract -----------------------------
  int listCount() const override { return state == State::BROWSING ? static_cast<int>(rowItems.size()) : 0; }
  bool hasSearch() const override { return true; }
  std::string searchPrefill() const override { return searchQuery; }
  void activateIndex(int index) override;
  void buildScreen(UiScreen& screen) override;
  void drawFooter() override;
  void startBrowse() override;
  void retryBrowse() override;
  void downloadFinished(bool cancelled) override;
  void performSearch(const std::string& query) override;
  void onBackButton() override;

  // --- Navigation & UI helpers -----------------------------------------------
  void showHomeMenu();
  void rebuildHomeRows();
  void rebuildBookRows();
  void releaseBooks();
  bool isSavedRow(int index) const {
    return index >= 0 && index < static_cast<int>(savedRows.size()) && savedRows[index] != 0;
  }
  std::string bookPath(const Book& book) const;
  std::string downloadDestination(const Book& book) const;
  bool verifyAndRegisterEpub(const std::string& filename);

  // --- SD cache helpers ------------------------------------------------------
  bool loadCachedMirrors();
  void saveCachedMirrors() const;
  void saveBookListTo(const char* path) const;
  bool loadBookListFrom(const char* path);
  static std::string shelfCachePath(int shelfIdx);

  // --- Network: Open Library + open-slum.org + LibGen ------------------------
  void fetchOpenLibraryList(const std::string& title, const std::string& url);
  void ensureLibgenMirrors(bool forceRefresh = false);
  void downloadBook(Book book);
  std::string findLibgenMd5ForBook(const Book& book, std::string& matchedMirror);
  std::string searchLibgenMirrorForEpub(const std::string& mirror, const std::string& query, const Book& book);
  std::string resolveLibgenGetUrl(const std::string& mirror, const std::string& md5);
};
