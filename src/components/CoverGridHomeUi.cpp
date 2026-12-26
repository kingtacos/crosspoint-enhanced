#include "CoverGridHomeUi.h"

#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>
#include <utility>

#include "MappedInputManager.h"
#include "UITheme.h"
#include "fontIds.h"
#include "icons/blocks.h"
#include "icons/book.h"
#include "icons/folder.h"
#include "icons/library.h"
#include "icons/recent.h"
#include "icons/settings2.h"
#include "icons/transfer.h"
#include "util/BookProgress.h"

namespace fui = freeink::ui;
namespace {
constexpr fui::ActionId SELECT = 1;
// Grid cell padding around each cover; also feeds the screen's horizontal
// inset so the cover columns land on the header chrome's inset line.
constexpr int16_t COVER_CELL_INSET = 6;
constexpr int COVER_ROW_EXTRA_HEIGHT = 8;
}  // namespace

CoverGridHomeUi::CoverGridHomeUi(GfxRenderer& renderer)
    : UiAppHost(renderer), coverCache(renderer), renderer(renderer) {}

void CoverGridHomeUi::begin(const std::vector<RecentBook>& recent, bool opds, bool continuing, bool annas) {
  books = &recent;
  hasOpds = opds;
  hasAnnas = annas;
  hasContinueReading = continuing;
  if (!recent.empty()) coverCache.begin();
  resetUi();
  app.on(SELECT, &CoverGridHomeUi::onAction, this);
  app.setScreen(&CoverGridHomeUi::screenFn, this);
  refreshCoverPaths();
  progress = hasContinueReading && !books->empty() ? loadBookProgress(books->front().path) : -1;
  if (progress >= 0) snprintf(progressText, sizeof(progressText), "%d%%", progress);
}

void CoverGridHomeUi::refreshCoverPaths() {
  coverCache.invalidate();
  for (size_t i = 0; i < books->size() && i < coverPaths.size(); ++i) refreshCoverPath(i);
}

void CoverGridHomeUi::refreshCoverPath(size_t index) {
  if (index >= books->size() || index >= coverPaths.size()) return;
  coverCache.invalidate(index);
  coverPaths[index] =
      thumbHeight > 0 ? UITheme::getCoverThumbPath((*books)[index].coverBmpPath, thumbHeight) : std::string();
}

int CoverGridHomeUi::thumbHeightFor() const { return thumbHeight > 0 ? thumbHeight : THUMB_HEIGHT; }

bool CoverGridHomeUi::takeThumbHeightChanged() { return std::exchange(thumbHeightChanged, false); }

void CoverGridHomeUi::noteThumbHeight(int slotHeight) {
  // One shared height for every slot (hero and grid covers are the same
  // size). The +8 surplus gives the paint clip a little bleed so the art's
  // rightward nudge never exposes the left edge; covers narrower than the
  // 2:3 slot may show a thin sliver at the sides rather than being cropped.
  const int height = std::max(1, slotHeight + 8);
  if (thumbHeight != height) {
    thumbHeight = height;
    thumbHeightChanged = true;
    refreshCoverPaths();
  }
}

void CoverGridHomeUi::onAction(const fui::ActionEvent& event, void* user) {
  auto& self = *static_cast<CoverGridHomeUi*>(user);
  self.pending = event.value;
  self.app.clearTapFlash();
}

int CoverGridHomeUi::selectedAction(const MappedInputManager& input) {
  pending = -1;
  const auto touch = routeTouch(input);
  return touch.snap.touchReleased ? pending : -1;
}

void CoverGridHomeUi::screenFn(UiScreen& screen, void* user) { static_cast<CoverGridHomeUi*>(user)->draw(screen); }

void CoverGridHomeUi::draw(UiScreen& screen) {
  coverCache.prepare();
  const auto& theme = screen.theme();
  const auto safe = UITheme::getInstance().getScreenSafeArea(renderer, true);
  // Sides clear the rounded corners like the header, so the grid lines up under it.
  const int corner = BoardConfig::ACTIVE.cornerRadius;
  const auto left = static_cast<int16_t>(std::max(safe.x, corner));
  const auto right = static_cast<int16_t>(std::max(renderer.getScreenWidth() - safe.x - safe.width, corner));
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(safe.y), right,
                                                static_cast<int16_t>(renderer.getScreenHeight() - safe.y - safe.height),
                                                left});
  // Horizontal inset sized so the outer cover columns (content x plus the
  // grid's cell inset) sit on the theme's side-padding line: the heading and
  // tabs then align with the clock and battery, which tuck a few px further
  // in (headerStatusInset's optical bias).
  const int16_t hInset = std::max<int16_t>(
      0, static_cast<int16_t>(UITheme::getInstance().getMetrics().headerSidePadding - COVER_CELL_INSET - left));
  // Drop the status band, hero, and grid down: touch boards get a full step
  // (no button-hint band to fit), button boards a modest nudge. The tabs stay
  // put (bottom-anchored below).
  const int16_t topInset =
      BoardConfig::hasTouch() ? static_cast<int16_t>(theme.spaceLg) : static_cast<int16_t>(theme.spaceSm + 4);
  screen.insetContent(fui::Insets{topInset, hInset, theme.spaceSm, hInset});
  const bool landscape = renderer.getScreenWidth() > renderer.getScreenHeight();
  // Reserve the band's slot in the flow (its content draws at a fixed screen
  // position in drawHeaderBand); the slot doubles as padding above the heading.
  screen.takeTop(UITheme::getInstance().getMetrics().batteryBarHeight, theme.spaceSm);
  // Button boards run tighter above the tabs to make room for the top step.
  const int16_t tabGap = BoardConfig::hasTouch() ? theme.spaceSm : static_cast<int16_t>(2);
  const auto& board = BoardConfig::ACTIVE;
  auto tabRect = screen.takeBottom(UITheme::getInstance().getMetrics().coverGridTabBarHeight, tabGap);
  // Reserve a slim strip directly above the icon bar for the selected tab's name.
  const int16_t labelH = static_cast<int16_t>(renderer.getLineHeight(UI_10_FONT_ID));
  const auto tabLabelRect = screen.takeBottom(labelH, 2);
  // The board's tab height sits at the bottom of the theme's slot, then its
  // offset lower; the slot itself is unchanged, so the grid keeps its size.
  const auto tabHeight = static_cast<int16_t>(tabRect.height * board.tabBarHeightPct / 100);
  tabRect.y = static_cast<int16_t>(tabRect.y + tabRect.height - tabHeight + board.tabBarOffsetY);
  tabRect.height = tabHeight;
  // The board's share of the row the tabs spread across, centered.
  const auto fitTabWidth = [&board](fui::Rect rect) {
    const auto width = static_cast<int16_t>(rect.width * board.tabBarWidthPct / 100);
    rect.x = static_cast<int16_t>(rect.x + (rect.width - width) / 2);
    rect.width = width;
    return rect;
  };
  const auto drawSelectedTabLabel = [&]() {
    // Crisp 1px divider separating the cover grid from the bottom dock.
    const fui::Rect frameRect = screen.frame().screen();
    screen.target().fill(fui::Rect{static_cast<int16_t>(frameRect.x + 18), static_cast<int16_t>(tabLabelRect.y - 4),
                                   static_cast<int16_t>(frameRect.width - 36), 1},
                         fui::Paint::solid(fui::Color::Black));
    if (!books || selected < static_cast<int>(books->size())) return;
    static constexpr StrId TAB_LABELS[] = {StrId::STR_LIBRARY,      StrId::STR_OPEN_LIBRARY, StrId::STR_BROWSE_FILES,
                                           StrId::STR_OPDS_BROWSER, StrId::STR_FILE_TRANSFER, StrId::STR_SETTINGS_TITLE,
                                           StrId::STR_TTC_DEPARTURES};
    const int target = selected - static_cast<int>(books->size());
    int visible = 0;
    int slot = -1;
    for (int i = 0; i < static_cast<int>(std::size(TAB_LABELS)); ++i) {
      if (i == 1 && !hasAnnas) continue;
      if (i == 3 && !hasOpds) continue;
      if (visible++ == target) {
        slot = i;
        break;
      }
    }
    if (slot < 0) return;
    const char* label = I18N.get(TAB_LABELS[slot]);
    const int w = renderer.getTextWidth(UI_10_FONT_ID, label, EpdFontFamily::BOLD);
    renderer.drawText(UI_10_FONT_ID, tabLabelRect.x + (tabLabelRect.width - w) / 2, tabLabelRect.y, label, true,
                      EpdFontFamily::BOLD);
  };
  lastDockTopY = std::max<int>(0, tabLabelRect.y - 6);
  if (dockOnlyPass) {
    renderer.fillRect(0, lastDockTopY, renderer.getScreenWidth(), renderer.getScreenHeight() - lastDockTopY, false);
    if (books->empty()) {
      drawTabs(screen, fitTabWidth(tabRect.inset(fui::Insets{0, COVER_CELL_INSET, 0, COVER_CELL_INSET})));
    } else if (gridBounds.width > 0) {
      tabRect.x = gridBounds.x + grid.cellInset.left;
      tabRect.width = gridBounds.width - grid.cellInset.left - grid.cellInset.right;
      drawTabs(screen, fitTabWidth(tabRect));
    } else {
      drawTabs(screen, fitTabWidth(tabRect));
    }
    drawSelectedTabLabel();
    return;
  }
  if (books->empty()) {
    drawTabs(screen, fitTabWidth(tabRect.inset(fui::Insets{0, COVER_CELL_INSET, 0, COVER_CELL_INSET})));
    drawSelectedTabLabel();
    drawEmpty(screen);
    drawHeaderBand();
    return;
  }
  // Hero cover matches the grid covers: the body splits into three equal
  // cover rows (hero + two grid rows), so the featured section is one row
  // tall and every cover on screen shares one size. The metadata floor still
  // applies when the rows would be too short for the hero's text lines.
  const fui::Rect body = screen.body();
  const int rowGap = std::max<int>(4, body.width / 100);
  grid.gap = grid.rowGap = rowGap;
  const int coverRowHeight = std::max(1, (body.height - theme.spaceSm - 2 * rowGap) / 3 + COVER_ROW_EXTRA_HEIGHT);
  const int16_t featuredHeight = std::min<int>(
      body.height, std::max<int>(coverRowHeight, screen.target().lineHeight(theme.bodyText.font) * (landscape ? 1 : 2) +
                                                     screen.target().lineHeight(theme.smallText.font) * 2 + 32));
  drawCurrent(screen, screen.takeTop(featuredHeight, theme.spaceSm), coverRowHeight);
  drawGrid(screen);
  tabRect.x = gridBounds.x + grid.cellInset.left;
  tabRect.width = gridBounds.width - grid.cellInset.left - grid.cellInset.right;
  drawTabs(screen, fitTabWidth(tabRect));
  drawSelectedTabLabel();
  drawHeaderBand();
}

void CoverGridHomeUi::drawHeaderBand() {
  // The stock full-width band at the theme's topPadding, exactly like every
  // pushed screen's header: the battery/clock hold one position across the
  // whole UI, and the grid is widened to meet them (see the hInset above).
  const ThemeMetrics& metrics = UITheme::getInstance().getMetrics();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.batteryBarHeight}, nullptr);
}

void CoverGridHomeUi::drawEmpty(UiScreen& screen) {
  const auto& theme = screen.theme();
  const auto body = screen.body();
  auto title = theme.titleText;
  title.bold = true;
  title.align = fui::TextAlign::Center;
  auto message = theme.bodyText;
  message.align = fui::TextAlign::Center;
  constexpr int16_t ICON_SIZE = 32;
  const int16_t titleHeight = screen.target().lineHeight(title.font);
  const int16_t messageHeight = screen.target().lineHeight(message.font);
  const int16_t contentHeight = ICON_SIZE + theme.spaceLg + titleHeight + theme.spaceSm + messageHeight;
  int16_t y = body.y + std::max(0, (body.height - contentHeight) / 2);
  renderer.drawIcon(BookIcon, body.x + (body.width - ICON_SIZE) / 2, y, ICON_SIZE);
  y += ICON_SIZE + theme.spaceLg;
  screen.target().text(fui::Rect{body.x, y, body.width, titleHeight}, tr(STR_NO_OPEN_BOOK), title);
  y += titleHeight + theme.spaceSm;
  screen.target().text(fui::Rect{body.x, y, body.width, messageHeight}, tr(STR_START_READING), message);
}

void CoverGridHomeUi::drawCurrent(UiScreen& screen, fui::Rect rect, const int coverRowHeight) {
  const auto& theme = screen.theme();
  const auto& book = books->front();
  card.title = book.title.c_str();
  card.author = book.author.empty() ? nullptr : book.author.c_str();
  card.meta = nullptr;
  card.progressLabel = progress >= 0 ? progressText : nullptr;
  card.centerTextOnCover = true;
  card.progress = std::max(0, progress);
  card.progressMax = progress >= 0 ? 100 : 0;
  card.action = SELECT;
  // The featured card's selected state is a slim accent bar drawn after the
  // card (see below), not a bookCard indicator: every ring/outline treatment
  // tried here either overwhelmed the large cover or made the heading above
  // read as misaligned.
  card.state = fui::StateNormal;
  card.styles = theme.listRow;
  card.styles.selected.background = fui::Paint::dither(fui::Color::LightGray);
  // The grid thumbs' selection ring draws with this border: gray like Lyra's
  // selection box, not solid black.
  card.styles.selected.border = fui::Paint::dither(fui::Color::LightGray);
  card.styles.selected.foreground = fui::Paint::solid(fui::Color::Black);
  card.styles.selected.radius = theme.listRowRadius;
  card.styles.active = card.styles.selected;
  card.titleText = theme.bodyText;
  card.titleText.maxLines = renderer.getScreenWidth() > renderer.getScreenHeight() ? 1 : 2;
  card.authorText = theme.smallText;
  card.progressText = theme.smallText;
  card.progressHeight = 6;
  card.padding = fui::Insets{6, 6, 6, 6};
  card.gap = theme.spaceLg + theme.spaceSm;
  // Fit the shared 2:3 cover box within both the row and a grid column. No
  // gap reserve: the cell insets already keep adjacent covers apart, and the
  // SpaceBetween layout absorbs whatever slack remains.
  const int maxCoverWidth = rect.width / GRID_COLUMNS - 2 * COVER_CELL_INSET;
  card.coverSize.height = std::max(1, std::min(std::min<int>(rect.height, coverRowHeight) - 12, maxCoverWidth * 3 / 2));
  card.coverSize.width = std::max(1, card.coverSize.height * 2 / 3);
  noteThumbHeight(card.coverSize.height);
  gridBounds = layoutGrid(screen.body());
  rect.x = gridBounds.x;
  rect.width = gridBounds.width;
  card.coverPainterUserData = this;
  card.coverPainter = [](fui::DrawTarget& target, fui::Rect cover, const fui::BookCardProps&, void* user) {
    return static_cast<CoverGridHomeUi*>(user)->paintFramedCover(target, cover, 0);
  };
  fui::bookCard(screen.frame(), rect, card);

  const int16_t barH = card.coverSize.height;
  heroBarRect =
      fui::Rect{static_cast<int16_t>(rect.x - 5), static_cast<int16_t>(rect.y + (rect.height - barH) / 2), 3, barH};
  if (selected == 0 && !BoardConfig::hasTouch()) {
    // Button boards only: a vertical accent bar left of the card, cover-height
    // and vertically centered on it, marks the featured card as the button
    // cursor without framing the cover. Touch boards tap directly and need no
    // cursor on the hero card.
    screen.target().fill(heroBarRect, fui::Paint::dither(fui::Color::LightGray));
  }
}

fui::Rect CoverGridHomeUi::layoutGrid(fui::Rect rect) {
  // Exactly the hero's box: the three-equal-rows split in draw() already
  // guarantees it fits, and sharing the size keeps one cached thumb per book.
  grid.cellInset = fui::Insets{COVER_CELL_INSET, COVER_CELL_INSET, COVER_CELL_INSET, COVER_CELL_INSET};
  grid.coverSize = card.coverSize;
  grid.rowHeight = grid.coverSize.height + 12;
  // Full content width: the SpaceBetween column layout pins the outer covers
  // to the rect edges, so the grid reaches the chrome's inset line instead of
  // centering at its natural width.
  rect.height = GRID_ROWS * grid.rowHeight + (GRID_ROWS - 1) * grid.rowGap;
  return rect;
}

void CoverGridHomeUi::drawGrid(UiScreen& screen) {
  const auto rect = gridBounds;
  grid.count = books->size() > 1 ? books->size() - 1 : 0;
  grid.columns = GRID_COLUMNS;
  grid.columnLayout = fui::CoverGridColumnLayout::SpaceBetween;
  grid.action = SELECT;
  grid.inputMask = fui::InputTouch;
  grid.selectedIndex = selected > 0 && selected < static_cast<int>(books->size()) ? selected - 1 : -1;
  // Same thick cover ring as the featured card; the dithered Cell background
  // was easy to miss behind a dark cover.
  grid.selectionIndicator = fui::CoverGridSelectionIndicator::CoverFrame;
  // Thick dithered ring purely outside the cover (6px gap, 6px width) so
  // erasing the ring on selection move never disturbs cover pixels.
  grid.selectedCoverFrameGap = 6;
  grid.selectedCoverFrameWidth = 6;
  grid.cellStyles = card.styles;
  grid.labelHeight = 0;
  grid.labelGap = 0;
  grid.scrollIndicator = false;
  grid.itemProvider = [](uint16_t index, void*) { return fui::coverGridItem(nullptr, index + 1); };
  grid.coverPainterUserData = this;
  grid.coverPainter = [](fui::DrawTarget& target, fui::Rect cover, const fui::CoverGridItem&, uint16_t index,
                         void* user) {
    return static_cast<CoverGridHomeUi*>(user)->paintFramedCover(target, cover, index + 1);
  };
  fui::coverGrid(screen.frame(), rect, grid);
}

void CoverGridHomeUi::drawTabs(UiScreen& screen, fui::Rect rect) {
  static constexpr const uint8_t* ICONS[] = {LibraryIcon,  BookIcon,      FolderIcon, BlocksIcon,
                                             TransferIcon, Settings2Icon, RecentIcon};
  int count = 0;
  for (size_t i = 0; i < tabItems.size(); ++i) {
    if (i == 1 && !hasAnnas) continue;
    if (i == 3 && !hasOpds) continue;
    auto& tab = tabItems[count];
    tab.value = books->size() + count;
    tab.selected = selected == tab.value;
    tab.label = nullptr;
    ++count;
  }
  tabs.tabs = tabItems.data();
  tabs.count = count;
  tabs.layout = fui::TabBarLayout::SpaceBetween;
  tabs.action = SELECT;
  tabs.inputMask = fui::InputTouch;
  tabs.iconSize = 32;
  tabs.iconPainterUserData = this;
  tabs.iconPainter = [](fui::DrawTarget&, fui::Rect iconRect, const fui::TabItem& tab, uint8_t, void* user) {
    const auto& self = *static_cast<CoverGridHomeUi*>(user);
    const int target = tab.value - static_cast<int>(self.books->size());
    int visible = 0;
    int slot = -1;
    for (int i = 0; i < static_cast<int>(std::size(ICONS)); ++i) {
      if (i == 1 && !self.hasAnnas) continue;
      if (i == 3 && !self.hasOpds) continue;
      if (visible++ == target) {
        slot = i;
        break;
      }
    }
    if (slot >= 0) {
      self.renderer.drawIcon(ICONS[slot], iconRect.x, iconRect.y, iconRect.width);
    }
    return true;
  };
  // No pill fill; a crisp 3px underline marks the selected tab.
  tabs.tabStyles.explicitlySet = true;
  tabs.selectedUnderline = 3;
  tabs.distributedSlotWidth = 0;
  fui::tabBar(screen.frame(), rect, tabs);
}

bool CoverGridHomeUi::paintFramedCover(fui::DrawTarget& target, fui::Rect rect, size_t index) {
  if (index < coverRects.size()) coverRects[index] = rect;
  constexpr int16_t SHADOW_OFFSET = 2;
  const auto ink = fui::Paint::solid(fui::Color::Black);
  target.fill(fui::Rect{rect.right(), static_cast<int16_t>(rect.y + SHADOW_OFFSET), SHADOW_OFFSET, rect.height}, ink);
  target.fill(fui::Rect{static_cast<int16_t>(rect.x + SHADOW_OFFSET), rect.bottom(), rect.width, SHADOW_OFFSET}, ink);
  // The false spine draws inside the cover paint (HomeCoverCache), glued to
  // the art's left edge, so it stays aligned whatever each cover's margin is.
  const bool drawn = index < coverPaths.size() && coverCache.paint(rect, index, coverPaths[index]);
  return drawn;
}

bool CoverGridHomeUi::updateCoverSelectionOnly(const int prevSel, const int newSel, fui::Rect& dirtyOut) {
  if (!books || BoardConfig::hasTouch()) return false;
  const int count = std::min<int>(static_cast<int>(books->size()), static_cast<int>(coverRects.size()));
  if (prevSel < 0 || prevSel >= count || newSel < 0 || newSel >= count || prevSel == newSel) return false;
  if (prevSel == 0 && heroBarRect.empty()) return false;
  if (newSel == 0 && heroBarRect.empty()) return false;
  if (prevSel > 0 && coverRects[prevSel].empty()) return false;
  if (newSel > 0 && coverRects[newSel].empty()) return false;

  selected = newSel;
  constexpr int16_t RING_GAP = 6;
  constexpr int16_t SHADOW_OFFSET = 2;
  fui::DrawTarget& target = uiTarget;

  auto indicatorBounds = [&](int idx) -> fui::Rect {
    if (idx == 0) return heroBarRect;
    const fui::Rect& c = coverRects[idx];
    return fui::Rect{static_cast<int16_t>(c.x - RING_GAP), static_cast<int16_t>(c.y - RING_GAP),
                     static_cast<int16_t>(c.width + RING_GAP * 2), static_cast<int16_t>(c.height + RING_GAP * 2)};
  };

  auto drawOrEraseRing = [&](int idx, bool draw) {
    if (idx == 0) {
      if (draw) {
        target.fill(heroBarRect, fui::Paint::dither(fui::Color::LightGray));
      } else {
        renderer.fillRect(heroBarRect.x, heroBarRect.y, heroBarRect.width, heroBarRect.height, false);
      }
      return;
    }
    const fui::Rect& c = coverRects[idx];
    const fui::Rect outer = indicatorBounds(idx);
    const fui::Paint paint = draw ? fui::Paint::dither(fui::Color::LightGray) : fui::Paint::solid(fui::Color::White);
    // Top, bottom, left, right strips purely outside the cover rect.
    target.fill(fui::Rect{outer.x, outer.y, outer.width, RING_GAP}, paint);
    target.fill(fui::Rect{outer.x, c.bottom(), outer.width, RING_GAP}, paint);
    target.fill(fui::Rect{outer.x, c.y, RING_GAP, c.height}, paint);
    target.fill(fui::Rect{c.right(), c.y, RING_GAP, c.height}, paint);
    if (!draw) {
      // Restore the crisp 2px drop shadow on the right and bottom of the cover.
      const auto ink = fui::Paint::solid(fui::Color::Black);
      target.fill(fui::Rect{c.right(), static_cast<int16_t>(c.y + SHADOW_OFFSET), SHADOW_OFFSET, c.height}, ink);
      target.fill(fui::Rect{static_cast<int16_t>(c.x + SHADOW_OFFSET), c.bottom(), c.width, SHADOW_OFFSET}, ink);
    }
  };

  drawOrEraseRing(prevSel, false);
  drawOrEraseRing(newSel, true);

  const fui::Rect a = indicatorBounds(prevSel);
  const fui::Rect b = indicatorBounds(newSel);
  const int16_t ux = std::max<int16_t>(0, static_cast<int16_t>(std::min(a.x, b.x) - 2));
  const int16_t uy = std::max<int16_t>(0, static_cast<int16_t>(std::min(a.y, b.y) - 2));
  const int16_t ur =
      std::min<int16_t>(static_cast<int16_t>(renderer.getScreenWidth()), static_cast<int16_t>(std::max(a.right(), b.right()) + 2));
  const int16_t ub = std::min<int16_t>(static_cast<int16_t>(renderer.getScreenHeight()),
                                       static_cast<int16_t>(std::max(a.bottom(), b.bottom()) + 2));
  dirtyOut = fui::Rect{ux, uy, static_cast<int16_t>(std::max(0, ur - ux)), static_cast<int16_t>(std::max(0, ub - uy))};
  return !dirtyOut.empty();
}
