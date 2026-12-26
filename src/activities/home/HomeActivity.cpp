#include "HomeActivity.h"

#include <HalGPIO.h>

#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryIndexFile.h>
#include <Memory.h>
#include <Utf8.h>
#include <Xtc.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "activities/browser/OpenLibraryActivity.h"
#include "activities/network/TtcDeparturesActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

int HomeActivity::getMenuItemCount() const {
  int count = 5;  // File Browser, Library, File Transfer, Settings, TTC Departures
  if (hasAnnasArchive) count++;
  if (!recentBooks.empty()) {
    count += recentBooks.size();
  }
  if (hasLibrarySlot()) {
    count++;
  }
  return count;
}

void HomeActivity::loadRecentBooks(int maxBooks) {
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(coverGridUi ? maxBooks : std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (RecentBooksStore::isMissing(book)) {
      continue;
    }

    recentBooks.push_back(book);
  }
}

void HomeActivity::fillCoverGridFromLibrary() {
  if (recentBooks.size() >= CoverGridHomeUi::MAX_BOOKS) return;
  // Keep the index and record together off the task stack; reuse for every row.
  struct LibraryReader {
    library::LibraryIndexFile index;
    library::ClixRecord record;
  };
  auto reader = makeUniqueNoThrow<LibraryReader>();
  if (!reader) {
    LOG_ERR("HOME", "OOM: library index");
    return;
  }
  auto& index = reader->index;
  auto& record = reader->record;
  if (!index.open(library::libraryIndexPath())) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    library::BuildStats stats;
    if (!library::buildLibraryIndex("/", stats, SETTINGS.libraryUseMetadata != 0) ||
        !index.open(library::libraryIndexPath())) {
      LOG_ERR("HOME", "Cannot populate cover grid from library");
      return;
    }
  }
  for (uint16_t row = 0; row < index.bookCount() && recentBooks.size() < CoverGridHomeUi::MAX_BOOKS; ++row) {
    RecentBook book;
    if (!index.readRecord(index.ordinalForRow(library::SortOrder::RecentDesc, row), record) ||
        !index.readPath(record, book.path))
      continue;
    if (std::any_of(recentBooks.begin(), recentBooks.end(),
                    [&](const RecentBook& existing) { return existing.path == book.path; }) ||
        RecentBooksStore::isMissing(book))
      continue;
    if (!index.readTitle(record, book.title) && !index.readName(record, book.title)) continue;
    index.readAuthor(record, book.author);
    if (index.ioFailed()) break;
    recentBooks.push_back(std::move(book));
  }
}

void HomeActivity::resolveGridCoverPaths() {
  for (auto& book : recentBooks) {
    if (!book.coverBmpPath.empty()) continue;
    // Constructors only derive cache paths; no metadata parsing or image generation.
    // Keep these large objects off the task stack and release each before the next book.
    if (FsHelpers::hasReflowableBookExtension(book.path)) {
      auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
      if (!epub) {
        LOG_ERR("HOME", "OOM: EPUB thumbnail path");
        continue;
      }
      book.coverBmpPath = epub->getThumbBmpPath();
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
      if (!xtc) {
        LOG_ERR("HOME", "OOM: XTC thumbnail path");
        continue;
      }
      book.coverBmpPath = xtc->getThumbBmpPath();
    }
  }
}

void HomeActivity::loadGridCover(RecentBook& book, int height, bool& showingLoading, Rect& popupRect) {
  if (!book.coverBmpPath.empty() && Storage.exists(UITheme::getCoverThumbPath(book.coverBmpPath, height).c_str()))
    return;
  // Only one parser lives at a time; EPUB/XTC objects exceed the stack budget.
  if (FsHelpers::hasReflowableBookExtension(book.path)) {
    auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
    if (!epub) {
      LOG_ERR("HOME", "OOM: cover EPUB");
      return;
    }
    book.coverBmpPath = epub->getThumbBmpPath();
    if (Storage.exists(epub->getThumbBmpPath(height).c_str())) return;
    if (!showingLoading) {
      showingLoading = true;
      popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
      GUI.fillPopupProgress(renderer, popupRect, 0);
    }
    if (epub->generateThumbBmpFromSource(height)) {
      return;
    }
  } else if (FsHelpers::hasXtcExtension(book.path)) {
    auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
    if (!xtc) {
      LOG_ERR("HOME", "OOM: cover XTC");
      return;
    }
    book.coverBmpPath = xtc->getThumbBmpPath();
    if (Storage.exists(xtc->getThumbBmpPath(height).c_str())) return;
    if (!showingLoading) {
      showingLoading = true;
      popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
      GUI.fillPopupProgress(renderer, popupRect, 0);
    }
    if (xtc->load() && xtc->generateThumbBmp(height)) {
      return;
    }
  }
  book.coverBmpPath.clear();
}

void HomeActivity::loadRecentCovers(int coverHeight) {
  recentsLoading = true;
  bool showingLoading = false;
  Rect popupRect;

  int progress = 0;
  for (RecentBook& book : recentBooks) {
    // The cover grid shares one slot size; generating at any other height
    // would rescale the dithered thumb at draw time and alias badly.
    const int thumbHeight = coverGridUi ? coverGridUi->thumbHeightFor() : coverHeight;
    if (coverGridUi) {
      loadGridCover(book, thumbHeight, showingLoading, popupRect);
      ++progress;
      if (showingLoading) GUI.fillPopupProgress(renderer, popupRect, progress * 100 / recentBooks.size());
      continue;
    }
    if (!book.coverBmpPath.empty()) {
      std::string coverPath = UITheme::getCoverThumbPath(book.coverBmpPath, thumbHeight);
      if (!Storage.exists(coverPath.c_str())) {
        // If epub/txt/md, try to load the metadata for title/author and cover
        if (FsHelpers::hasReflowableBookExtension(book.path)) {
          Epub epub(book.path, "/.crosspoint");
          // Skip loading css since we only need metadata here
          epub.load(false, true);

          // Try to generate thumbnail image for Continue Reading card
          if (!showingLoading) {
            showingLoading = true;
            popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
          }
          GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
          bool success = epub.generateThumbBmp(thumbHeight);
          if (!success) {
            RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
            book.coverBmpPath = "";
          }
          coverRendered = false;
          requestUpdate();
        } else if (FsHelpers::hasXtcExtension(book.path)) {
          // Handle XTC file
          Xtc xtc(book.path, "/.crosspoint");
          if (xtc.load()) {
            // Try to generate thumbnail image for Continue Reading card
            if (!showingLoading) {
              showingLoading = true;
              popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
            }
            GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
            bool success = xtc.generateThumbBmp(thumbHeight);
            if (!success) {
              RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
              book.coverBmpPath = "";
            }
            coverRendered = false;
            requestUpdate();
          }
        }
      }
    }
    progress++;
  }

  recentsLoaded = true;
  recentsLoading = false;
}

void HomeActivity::stepRecentCoverLoad() {
  if (recentsLoaded.load(std::memory_order_acquire)) return;
  while (true) {
    size_t idx = 0;
    int thumbHeight = 0;
    bool isGrid = false;
    std::string bookPath;
    std::string bookTitle;
    std::string bookAuthor;
    std::string existingCoverPath;
    {
      RenderLock lock(*this);
      if (recentsLoaded.load(std::memory_order_acquire) || pendingCoverHeight <= 0) return;
      if (nextCoverIndex >= recentBooks.size()) {
        recentsLoaded.store(true, std::memory_order_release);
        recentsLoading = false;
        return;
      }
      idx = nextCoverIndex++;
      isGrid = (coverGridUi != nullptr);
      thumbHeight = isGrid ? coverGridUi->thumbHeightFor() : pendingCoverHeight;
      bookPath = recentBooks[idx].path;
      bookTitle = recentBooks[idx].title;
      bookAuthor = recentBooks[idx].author;
      existingCoverPath = recentBooks[idx].coverBmpPath;
    }

    if (!existingCoverPath.empty() &&
        Storage.exists(UITheme::getCoverThumbPath(existingCoverPath, thumbHeight).c_str())) {
      continue;
    }

    // Generate at most ONE missing cover thumbnail per idle loop tick, completely
    // off RenderLock so button input and UI transitions are never frozen.
    std::string resolvedCoverPath = existingCoverPath;
    bool generated = false;
    bool clearPath = false;
    if (isGrid) {
      if (FsHelpers::hasReflowableBookExtension(bookPath)) {
        auto epub = makeUniqueNoThrow<Epub>(bookPath, "/.crosspoint");
        if (epub) {
          resolvedCoverPath = epub->getThumbBmpPath();
          if (Storage.exists(epub->getThumbBmpPath(thumbHeight).c_str())) {
            generated = true;
          } else if (epub->generateThumbBmpFromSource(thumbHeight)) {
            generated = true;
          } else {
            clearPath = true;
          }
        }
      } else if (FsHelpers::hasXtcExtension(bookPath)) {
        auto xtc = makeUniqueNoThrow<Xtc>(bookPath, "/.crosspoint");
        if (xtc) {
          resolvedCoverPath = xtc->getThumbBmpPath();
          if (Storage.exists(xtc->getThumbBmpPath(thumbHeight).c_str())) {
            generated = true;
          } else if (xtc->load() && xtc->generateThumbBmp(thumbHeight)) {
            generated = true;
          } else {
            clearPath = true;
          }
        }
      } else {
        clearPath = true;
      }
    } else if (!existingCoverPath.empty()) {
      if (FsHelpers::hasReflowableBookExtension(bookPath)) {
        Epub epub(bookPath, "/.crosspoint");
        epub.load(false, true);
        if (epub.generateThumbBmp(thumbHeight)) {
          generated = true;
        } else {
          RECENT_BOOKS.updateBook(bookPath, bookTitle, bookAuthor, "");
          clearPath = true;
        }
      } else if (FsHelpers::hasXtcExtension(bookPath)) {
        Xtc xtc(bookPath, "/.crosspoint");
        if (xtc.load()) {
          if (xtc.generateThumbBmp(thumbHeight)) {
            generated = true;
          } else {
            RECENT_BOOKS.updateBook(bookPath, bookTitle, bookAuthor, "");
            clearPath = true;
          }
        }
      }
    }

    {
      RenderLock lock(*this);
      if (idx < recentBooks.size()) {
        if (clearPath) {
          recentBooks[idx].coverBmpPath.clear();
        } else {
          recentBooks[idx].coverBmpPath = std::move(resolvedCoverPath);
        }
      }
      coverRendered = false;
      if (coverGridUi) coverGridUi->refreshCoverPaths();
    }
    if (generated || clearPath) {
      requestUpdate();
    }
    return;  // Yield back to main loop for input polling before the next cover.
  }
}

void HomeActivity::onEnter() {
  Activity::onEnter();

  hasOpdsServers = OPDS_STORE.hasServers();
  // Plugin System is the global opt-in. Once enabled, expose the Plugins entry
  // even when no SD plugins are installed yet so Plugin Hub can be installed
  // from inside the Plugins screen (or users can sideload plugins manually).
  hasPlugins = SETTINGS.pluginsEnabled != 0;
  // Standalone Open Library + LibGen browser runs directly on the X4.
  hasAnnasArchive = true;

  const auto& metrics = UITheme::getInstance().getMetrics();
  if (UITheme::getInstance().hasCoverGridHome()) {
    // Screen-lifetime interaction tables and component properties exceed the stack budget.
    coverGridUi = makeUniqueNoThrow<CoverGridHomeUi>(renderer);
    if (!coverGridUi) LOG_ERR("HOME", "OOM: cover grid UI; using standard home");
  }
  loadRecentBooks(coverGridUi ? CoverGridHomeUi::MAX_BOOKS : metrics.homeRecentBooksCount);
  hasContinueReading = !recentBooks.empty();
  if (coverGridUi) {
    fillCoverGridFromLibrary();
    resolveGridCoverPaths();
    coverGridUi->begin(recentBooks, hasLibrarySlot(), hasContinueReading, hasAnnasArchive);
  }

  const auto base = static_cast<int>(recentBooks.size());
  selectorIndex = initialMenuItem == HomeMenuItem::NONE ? 0 : base + menuItemToIndex(initialMenuItem, hasLibrarySlot(), hasAnnasArchive);

  // Trigger first update
  requestUpdate();
}

void HomeActivity::onExit() {
  Activity::onExit();

  coverGridUi.reset();

  // Free the stored cover buffer if any
  freeCoverBuffer();
}

bool HomeActivity::storeCoverBuffer() {
  // render() must have already set the cover rect; without it we'd be back to
  // cloning the whole framebuffer.
  if (coverRectW <= 0 || coverRectH <= 0) return false;
  freeCoverBuffer();
  const size_t needed = renderer.getRegionByteSize(coverRectX, coverRectY, coverRectW, coverRectH);
  if (needed == 0) return false;
  coverBuffer = static_cast<uint8_t*>(malloc(needed));
  if (!coverBuffer) {
    LOG_ERR("HOME", "OOM: cover buffer (%u bytes)", (unsigned)needed);
    return false;
  }
  coverBufferSize = needed;
  if (!renderer.copyRegionToBuffer(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize)) {
    free(coverBuffer);
    coverBuffer = nullptr;
    coverBufferSize = 0;
    return false;
  }
  return true;
}

bool HomeActivity::restoreCoverBuffer() {
  if (!coverBuffer || coverRectW <= 0 || coverRectH <= 0) return false;
  return renderer.copyBufferToRegion(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize);
}

void HomeActivity::freeCoverBuffer() {
  if (coverBuffer) {
    free(coverBuffer);
    coverBuffer = nullptr;
  }
  coverBufferSize = 0;
  coverBufferStored = false;
}

void HomeActivity::loop() {
  const int menuCount = getMenuItemCount();
  const auto& metrics = UITheme::getInstance().getMetrics();

  auto activateSelection = [this] {
    if (selectorIndex < recentBooks.size()) {
      onRecentBookSelected(recentBooks[selectorIndex].path);
      return;
    }
    const int menuIndex = selectorIndex - static_cast<int>(recentBooks.size());
    switch (indexToMenuItem(menuIndex, hasLibrarySlot(), hasAnnasArchive)) {
      case HomeMenuItem::FILE_BROWSER:
        onFileBrowserOpen();
        break;
      case HomeMenuItem::LIBRARY:
        onLibraryOpen();
        break;
      case HomeMenuItem::OPDS_BROWSER:  // the library slot
        hasPlugins ? onPluginsOpen() : onOpdsBrowserOpen();
        break;
      case HomeMenuItem::FILE_TRANSFER:
        onFileTransferOpen();
        break;
      case HomeMenuItem::SETTINGS_MENU:
        onSettingsOpen();
        break;
      case HomeMenuItem::TTC_DEPARTURES:
        if (auto board = makeUniqueNoThrow<TtcDeparturesActivity>(renderer, mappedInput)) {
          activityManager.replaceActivity(std::move(board));
        }
        break;
      case HomeMenuItem::ANNAS_ARCHIVE:
        if (auto browser = makeUniqueNoThrow<OpenLibraryActivity>(renderer, mappedInput)) {
          activityManager.replaceActivity(std::move(browser));
        }
        break;
      case HomeMenuItem::NONE:
        break;
    }
  };

  // Cover grid home splits navigation by button group (see below); the flat
  // next/previous cycle is for the classic list home only.
  if (!coverGridUi) {
    buttonNavigator.onNext([this, menuCount] {
      selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
      requestUpdate();
    });

    buttonNavigator.onPrevious([this, menuCount] {
      selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
      requestUpdate();
    });
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }

  // Back is otherwise unused on the home menu: open the most recently read
  // book directly (recentBooks is most-recent-first and already pruned of
  // files missing from the SD card).
  if (mappedInput.wasPressed(MappedInputManager::Button::Back) && hasContinueReading && !recentBooks.empty()) {
    onRecentBookSelected(recentBooks[0].path);
    return;
  }

  if (coverGridUi) {
    const int touched = coverGridUi->selectedAction(mappedInput);
    if (touched >= 0 && touched < menuCount) {
      selectorIndex = touched;
      activateSelection();
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      activateSelection();
      return;
    }
    // Side page buttons walk the covers, front Left/Right walk the tabs
    // (selectorIndex is flat: books first, then the tab items). A press while
    // selection sits in the other band jumps into this band first.
    const int bookCount = static_cast<int>(recentBooks.size());
    const auto cycleBand = [this](const int base, const int count, const int dir) {
      if (count <= 0) return;
      int idx = selectorIndex - base;
      if (idx < 0 || idx >= count) {
        idx = dir > 0 ? 0 : count - 1;
      } else {
        idx = (idx + count + dir) % count;
      }
      selectorIndex = base + idx;
      requestUpdate();
    };
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up},
                                         [&cycleBand, bookCount] { cycleBand(0, bookCount, -1); });
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down},
                                         [&cycleBand, bookCount] { cycleBand(0, bookCount, +1); });
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left}, [this, &cycleBand] {
      const int bookCount = static_cast<int>(recentBooks.size());
      cycleBand(bookCount, getMenuItemCount() - bookCount, -1);
    });
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right}, [this, &cycleBand] {
      const int bookCount = static_cast<int>(recentBooks.size());
      cycleBand(bookCount, getMenuItemCount() - bookCount, +1);
    });
    return;
  }

  // Match the rendered cover grid, which lays tiles inside getContentArea()
  // (origin content.x + contentSidePadding, span content.width). Using
  // screen-relative getScreenWidth()/contentSidePadding here offset the touch
  // targets from the drawn covers by content.x on bezel-inset panels (EEGO A4).
  const Rect content = UITheme::getInstance().getContentArea(renderer);
  const int coverColumnCount = std::max(1, metrics.homeRecentBooksCount);
  const int recentCount = std::min(static_cast<int>(recentBooks.size()), coverColumnCount);
  const int coverColumnWidth = (content.width - 2 * metrics.contentSidePadding) / coverColumnCount;
  int touchedBook = -1;
  const auto coverTouch = mappedInput.colTouch(touchedBook, content.x + metrics.contentSidePadding, coverColumnWidth,
                                               recentCount, metrics.homeTopPadding,
                                               metrics.homeTopPadding + metrics.homeCoverTileHeight, coverColumnWidth);
  if (coverTouch != MappedInputManager::RowTouch::None) {
    if (coverTouch == MappedInputManager::RowTouch::Down) {
      if (selectorIndex != touchedBook) {
        selectorIndex = touchedBook;
        requestUpdate();
      }
    } else {
      selectorIndex = touchedBook;
      haptic_feedback::touchAction();
      activateSelection();
    }
    return;
  }

  const int menuTop = metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset;
  const int renderedMenuCount =
      menuCount - (metrics.homeContinueReadingInMenu ? 0 : static_cast<int>(recentBooks.size()));
  int menuRow = -1;
  // Row height from the theme, not the metrics table: RoundedRaff draws
  // font-derived rows and the touch grid must match the visuals exactly.
  const int menuRowHeight = GUI.getMenuRowHeight(renderer);
  const auto menuTouch = mappedInput.rowTouch(menuRow, menuTop, menuRowHeight + metrics.menuSpacing, renderedMenuCount,
                                              0, INT32_MAX, menuRowHeight);
  if (menuTouch != MappedInputManager::RowTouch::None) {
    const int touchedIndex =
        metrics.homeContinueReadingInMenu ? menuRow : menuRow + static_cast<int>(recentBooks.size());
    if (menuTouch == MappedInputManager::RowTouch::Down) {
      if (selectorIndex != touchedIndex) {
        selectorIndex = touchedIndex;
        requestUpdate();
      }
    } else {
      selectorIndex = touchedIndex;
      haptic_feedback::touchAction();
      activateSelection();
    }
    return;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    activateSelection();
    return;
  }

  // Generate any missing cover thumbnails incrementally off RenderLock when idle.
  if (firstRenderDone && !recentsLoaded && !gpio.rawInputActive()) {
    stepRecentCoverLoad();
  }
}

void HomeActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  // Content columns clear the bezel insets on rounded panels. The header
  // self-insets in drawHeader, so only the cover/menu need it here.
  const Rect content = UITheme::getInstance().getContentArea(renderer);

  if (coverGridUi) {
    const int base = static_cast<int>(recentBooks.size());
    const bool dockOnlyChange =
        firstRenderDone && lastRenderedSelector >= base && selectorIndex >= base && coverGridUi->dockTopY() > 0;
    const bool coverOnlyChange = firstRenderDone && recentsLoaded && lastRenderedSelector >= 0 &&
                                 lastRenderedSelector < base && selectorIndex >= 0 && selectorIndex < base &&
                                 lastRenderedSelector != selectorIndex;
    freeink::ui::Rect coverDirtyRect{};
    if (coverOnlyChange && coverGridUi->updateCoverSelectionOnly(lastRenderedSelector, selectorIndex, coverDirtyRect)) {
      // Border-only tile selection move: zero clearScreen, zero SD/BMP reads.
      lastRenderedSelector = selectorIndex;
      renderer.displayWindowAsync(coverDirtyRect.x, coverDirtyRect.y, coverDirtyRect.width, coverDirtyRect.height);
      return;
    }
    coverGridUi->setSelection(selectorIndex);
    if (dockOnlyChange) {
      coverGridUi->setDockOnlyPass(true);
      UITheme::getInstance().drawCoverGridHome(*coverGridUi);
      coverGridUi->setDockOnlyPass(false);
    } else {
      renderer.clearScreen();
      UITheme::getInstance().drawCoverGridHome(*coverGridUi);
    }
    // Front Left/Right walk the tabs, so their hints read Left/Right; the
    // side page buttons (unhinted) walk the covers.
    const auto labels = mappedInput.mapLabels(hasContinueReading ? tr(STR_RESUME) : "", tr(STR_SELECT),
                                              tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    lastRenderedSelector = selectorIndex;
    if (dockOnlyChange) {
      // Hardware partial-window refresh of ONLY the bottom dock + tab label (zero cover redraw / SD reads).
      const int dockY = coverGridUi->dockTopY();
      renderer.displayWindowAsync(0, dockY, pageWidth, std::max(0, pageHeight - dockY));
    } else {
      renderer.displayBufferAsyncSynced(HalDisplay::FAST_REFRESH);
    }
    // Slot heights are recorded during the draw above; a change (first layout
    // pass, orientation switch) means the paths must point at those sizes and
    // any missing thumbs must be generated. Refreshing the paths right away
    // lets the next pass draw already-cached thumbs before generation runs.
    const bool coverSpecChanged = coverGridUi->takeThumbHeightChanged();
    if (coverSpecChanged) {
      coverGridUi->refreshCoverPaths();
      recentsLoaded = false;
      nextCoverIndex = 0;
    }
    // Check if every recent book's cover thumb is already cached on SD so we
    // don't waste extra e-ink refreshes on every Home visit.
    auto allGridCoversCached = [&]() {
      const int h = coverGridUi->thumbHeightFor();
      for (const auto& book : recentBooks) {
        if (book.coverBmpPath.empty()) continue;
        if (!Storage.exists(UITheme::getCoverThumbPath(book.coverBmpPath, h).c_str())) return false;
      }
      return true;
    };
    if (!firstRenderDone) {
      pendingCoverHeight = coverGridUi->thumbHeightFor();
      nextCoverIndex = 0;
      if (allGridCoversCached()) {
        recentsLoaded = true;
      }
      firstRenderDone = true;
    }
    return;
  }
  // Build menu items dynamically: Library first, Open Library second.
  std::vector<const char*> menuItems = {tr(STR_LIBRARY)};
  std::vector<UIIcon> menuIcons = {Library};
  if (hasAnnasArchive) {
    menuItems.push_back(tr(STR_OPEN_LIBRARY));
    menuIcons.push_back(Book);
  }
  menuItems.push_back(tr(STR_BROWSE_FILES));
  menuIcons.push_back(Folder);
  if (hasLibrarySlot()) {
    menuItems.push_back(hasPlugins ? tr(STR_PLUGINS) : tr(STR_OPDS_BROWSER));
    menuIcons.push_back(Plugins);
  }
  menuItems.push_back(tr(STR_FILE_TRANSFER));
  menuIcons.push_back(Transfer);
  menuItems.push_back(tr(STR_SETTINGS_TITLE));
  menuIcons.push_back(Settings);
  menuItems.push_back(tr(STR_TTC_DEPARTURES));
  menuIcons.push_back(Recent);

  if (metrics.homeContinueReadingInMenu && !recentBooks.empty()) {
    // Insert Continue Reading at the top if enabled in theme
    menuItems.insert(menuItems.begin(), tr(STR_CONTINUE_READING));
    menuIcons.insert(menuIcons.begin(), Book);
  }

  const int menuY = metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset;
  const int menuH = std::max(0, pageHeight - menuY - metrics.buttonHintsHeight);
  const int menuBaseIndex = metrics.homeContinueReadingInMenu ? 0 : static_cast<int>(recentBooks.size());
  const int rowH = GUI.getMenuRowHeight(renderer);
  const int rowPitch = rowH + metrics.menuSpacing;
  const int pageItems = std::max(1, rowPitch > 0 ? menuH / rowPitch : 1);
  const int prevRow = lastRenderedSelector - menuBaseIndex;
  const int curRow = selectorIndex - menuBaseIndex;
  const bool sameMenuPage = prevRow >= 0 && curRow >= 0 && (prevRow / pageItems) == (curRow / pageItems);
  // Only RoundedRaff (homeContinueReadingInMenu) starts row 0 flush at menuY;
  // BaseTheme/Classic offsets rows by +verticalSpacing.
  const int rowTopOffset = metrics.homeContinueReadingInMenu ? 0 : metrics.verticalSpacing;
  const bool menuOnlyMove = firstRenderDone.load(std::memory_order_acquire) &&
                            recentsLoaded.load(std::memory_order_acquire) && lastRenderedSelector >= menuBaseIndex &&
                            selectorIndex >= menuBaseIndex && lastRenderedSelector != selectorIndex && sameMenuPage;

  if (menuOnlyMove) {
    // Fast path for classic/RoundedRaff Home menu navigation: skip clearScreen,
    // cover buffer restore, header, dithered cover frame, and button hints.
    // Clear and clip strictly to the 2 changed menu rows, then async-window them.
    const int pageStart = (curRow / pageItems) * pageItems;
    const int minVis = std::min(prevRow - pageStart, curRow - pageStart);
    const int maxVis = std::max(prevRow - pageStart, curRow - pageStart);
    const int winTop = std::max(menuY, menuY + rowTopOffset + minVis * rowPitch - 2);
    const int winBot =
        std::min(pageHeight - metrics.buttonHintsHeight, menuY + rowTopOffset + maxVis * rowPitch + rowH + 2);
    const int winH = std::max(0, winBot - winTop);
    const auto savedClip = renderer.getClipRect();
    renderer.fillRect(0, winTop, pageWidth, winH, false);
    renderer.setClipRect(0, winTop, pageWidth, winH);
    GUI.drawButtonMenu(
        renderer, Rect{content.x, menuY, content.width, menuH}, static_cast<int>(menuItems.size()), curRow,
        [&menuItems](int index) { return std::string(menuItems[index]); },
        [&menuIcons](int index) { return menuIcons[index]; });
    renderer.setClipRect(savedClip[0], savedClip[1], savedClip[2], savedClip[3]);
    lastRenderedSelector = selectorIndex;
    renderer.displayWindowAsync(0, winTop, pageWidth, winH);
    return;
  }

  renderer.clearScreen();
  bool bufferRestored = coverRendered && coverBufferStored && restoreCoverBuffer();

  // Band spans topPadding..homeTopPadding: the cover tile starts at the fixed
  // homeTopPadding, so the height must shrink by topPadding or the band (and a
  // centered title, e.g. RoundedRaff's book title) sinks into the tile.
  // Home is the stack root: no back button in its header.
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.homeTopPadding - metrics.topPadding},
                 metrics.homeContinueReadingInMenu && !recentBooks.empty() ? recentBooks[0].title.c_str() : nullptr,
                 nullptr, false);

  // Record the tile rect so storeCoverBuffer (called from the theme) knows
  // which sub-region of the framebuffer to snapshot. ~16 KB in Portrait
  // instead of the 48 KB full framebuffer the previous bind captured.
  coverRectX = content.x;
  coverRectY = metrics.homeTopPadding;
  coverRectW = content.width;
  coverRectH = metrics.homeCoverTileHeight;

  GUI.drawRecentBookCover(renderer, Rect{content.x, metrics.homeTopPadding, content.width, metrics.homeCoverTileHeight},
                          recentBooks, selectorIndex, coverRendered, coverBufferStored, bufferRestored,
                          std::bind(&HomeActivity::storeCoverBuffer, this));

  GUI.drawButtonMenu(
      renderer, Rect{content.x, menuY, content.width, menuH}, static_cast<int>(menuItems.size()), curRow,
      [&menuItems](int index) { return std::string(menuItems[index]); },
      [&menuIcons](int index) { return menuIcons[index]; });

  const auto labels = mappedInput.mapLabels(recentBooks.empty() ? "" : tr(STR_RESUME), tr(STR_SELECT), tr(STR_DIR_UP),
                                            tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBufferAsyncSynced(HalDisplay::FAST_REFRESH);
  lastRenderedSelector = selectorIndex;

  if (!firstRenderDone) {
    const int themeThumbHeight = GUI.homeCoverThumbHeight(renderer);
    const int h = themeThumbHeight > 0 ? themeThumbHeight : metrics.homeCoverHeight;
    pendingCoverHeight = h;
    nextCoverIndex = 0;
    bool allCached = true;
    for (const auto& book : recentBooks) {
      if (!book.coverBmpPath.empty() && !Storage.exists(UITheme::getCoverThumbPath(book.coverBmpPath, h).c_str())) {
        allCached = false;
        break;
      }
    }
    if (allCached) {
      recentsLoaded = true;
    }
    firstRenderDone = true;
  }
}

void HomeActivity::onRecentBookSelected(const std::string& path) { activityManager.goToReader(path); }

void HomeActivity::onFileBrowserOpen() { activityManager.goToFileBrowser(); }

void HomeActivity::onLibraryOpen() { activityManager.goToLibrary(); }

void HomeActivity::onSettingsOpen() { activityManager.goToSettings(); }

void HomeActivity::onFileTransferOpen() { activityManager.goToFileTransfer(); }

void HomeActivity::onOpdsBrowserOpen() { activityManager.goToBrowser(); }

void HomeActivity::onPluginsOpen() { activityManager.goToPlugins(hasOpdsServers); }
