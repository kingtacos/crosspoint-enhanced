#include "KeyboardEntryActivity.h"

#include <BidiUtils.h>
#include <HalGPIO.h>
#include <I18n.h>

#include <algorithm>
#include <cstring>

#include "HapticFeedback.h"
#include "KeyboardLayoutSet.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {

constexpr fui::ActionId ACTION_KEY = 1;
constexpr int KEYBOARD_MIN_GAP = 6;
constexpr int KEYBOARD_PANEL_PADDING = 4;
constexpr int BUTTON_KEY_HEIGHT = 42;
constexpr int BUTTON_KEYBOARD_HINT_GAP = 4;

int keyboardGap(const ThemeMetrics& metrics) { return std::max(metrics.keyboardKeySpacing, KEYBOARD_MIN_GAP); }

int keyboardKeysHeight(const ThemeMetrics& metrics, const int rows, const bool hasTouch) {
  const int keyHeight = hasTouch ? metrics.keyboardKeyHeight : BUTTON_KEY_HEIGHT;
  return rows * keyHeight + (rows > 1 ? (rows - 1) * keyboardGap(metrics) : 0) + KEYBOARD_PANEL_PADDING * 2;
}

// ---------------------------------------------------------------------------
// URL layers. The SDK builtin layouts have no URL variant (":", "/", ".", the
// snippet panel), so these are app-defined tables over the same public
// KeyboardLayout structs. URLs are ASCII, so the letter rows are EN-arranged
// regardless of UI language.
// ---------------------------------------------------------------------------

constexpr uint8_t URL_KEY_WIDTH = 2;
constexpr uint8_t URL_WIDE_CONTROL_WIDTH = 3;

#define UK(label, output, value) \
  fui::KeyboardKey { label, output, fui::KeyKind::Normal, fui::StateNormal, value, URL_KEY_WIDTH, true, nullptr }
#define UKA(label, output, value, alt) \
  fui::KeyboardKey { label, output, fui::KeyKind::Normal, fui::StateNormal, value, URL_KEY_WIDTH, true, alt }
#define UKW(label, output, value, units) \
  fui::KeyboardKey { label, output, fui::KeyKind::Normal, fui::StateNormal, value, units *URL_KEY_WIDTH, true, nullptr }
#define UKS(label, kind, value, units) \
  fui::KeyboardKey { label, nullptr, kind, fui::StateNormal, value, units *URL_KEY_WIDTH, true, nullptr }
#define UK15(label, kind, value) \
  fui::KeyboardKey { label, nullptr, kind, fui::StateNormal, value, URL_WIDE_CONTROL_WIDTH, true, nullptr }

constexpr int16_t URL_PANEL_VALUE = -3;  // mirrors KeyboardEntryActivity::URL_PANEL_KEY

const fui::KeyboardKey URL_NUM_ROW[] = {UKA("1", "1", '1', "!"), UKA("2", "2", '2', "@"), UKA("3", "3", '3', "#"),
                                        UKA("4", "4", '4', "$"), UKA("5", "5", '5', "%"), UKA("6", "6", '6', "^"),
                                        UKA("7", "7", '7', "&"), UKA("8", "8", '8', "*"), UKA("9", "9", '9', "("),
                                        UKA("0", "0", '0', ")")};

const fui::KeyboardKey URL_ROW1[] = {UK("q", "q", 'q'), UK("w", "w", 'w'), UK("e", "e", 'e'), UK("r", "r", 'r'),
                                     UK("t", "t", 't'), UK("y", "y", 'y'), UK("u", "u", 'u'), UK("i", "i", 'i'),
                                     UK("o", "o", 'o'), UK("p", "p", 'p')};
const fui::KeyboardKey URL_ROW2[] = {UK("a", "a", 'a'), UK("s", "s", 's'), UK("d", "d", 'd'),
                                     UK("f", "f", 'f'), UK("g", "g", 'g'), UK("h", "h", 'h'),
                                     UK("j", "j", 'j'), UK("k", "k", 'k'), UK("l", "l", 'l')};
const fui::KeyboardKey URL_ROW3[] = {UK15(nullptr, fui::KeyKind::Shift, fui::QWERTY_KEY_SHIFT),
                                     UK("z", "z", 'z'),
                                     UK("x", "x", 'x'),
                                     UK("c", "c", 'c'),
                                     UK("v", "v", 'v'),
                                     UK("b", "b", 'b'),
                                     UK("n", "n", 'n'),
                                     UK("m", "m", 'm'),
                                     UK15("Del", fui::KeyKind::Delete, fui::QWERTY_KEY_BACKSPACE)};
// URLs have no spaces, so the URL bottom row spends the space slot on ":",
// "/", "." and the snippet-panel toggle instead (the legacy keyboard did the
// same with its "URL" key).
const fui::KeyboardKey URL_BOTTOM[] = {UKS("?123", fui::KeyKind::Mode, fui::QWERTY_KEY_MODE, 2),
                                       UK(":", ":", ':'),
                                       UK("/", "/", '/'),
                                       UK(".", ".", '.'),
                                       UKW("URL", nullptr, URL_PANEL_VALUE, 3),
                                       UKS("OK", fui::KeyKind::Ok, fui::QWERTY_KEY_ENTER, 2)};

const fui::KeyboardKey URL_SHIFT_ROW1[] = {UK("Q", "Q", 'Q'), UK("W", "W", 'W'), UK("E", "E", 'E'), UK("R", "R", 'R'),
                                           UK("T", "T", 'T'), UK("Y", "Y", 'Y'), UK("U", "U", 'U'), UK("I", "I", 'I'),
                                           UK("O", "O", 'O'), UK("P", "P", 'P')};
const fui::KeyboardKey URL_SHIFT_ROW2[] = {UK("A", "A", 'A'), UK("S", "S", 'S'), UK("D", "D", 'D'),
                                           UK("F", "F", 'F'), UK("G", "G", 'G'), UK("H", "H", 'H'),
                                           UK("J", "J", 'J'), UK("K", "K", 'K'), UK("L", "L", 'L')};
const fui::KeyboardKey URL_SHIFT_ROW3[] = {UK15(nullptr, fui::KeyKind::Shift, fui::QWERTY_KEY_SHIFT),
                                           UK("Z", "Z", 'Z'),
                                           UK("X", "X", 'X'),
                                           UK("C", "C", 'C'),
                                           UK("V", "V", 'V'),
                                           UK("B", "B", 'B'),
                                           UK("N", "N", 'N'),
                                           UK("M", "M", 'M'),
                                           UK15("Del", fui::KeyKind::Delete, fui::QWERTY_KEY_BACKSPACE)};

// Snippet keys: multi-character outputs, stable ids above the localized-key
// range so they never collide with layout key ids.
const fui::KeyboardKey URL_SNIP_ROW1[] = {UK("https://", "https://", 2001), UK("www.", "www.", 2002),
                                          UK(".com", ".com", 2003)};
const fui::KeyboardKey URL_SNIP_ROW2[] = {UK("http://", "http://", 2004), UK("192.168.", "192.168.", 2005),
                                          UK(".org", ".org", 2006)};
const fui::KeyboardKey URL_SNIP_ROW3[] = {UK("/opds", "/opds", 2007), UK(":8080", ":8080", 2008),
                                          UK(".net", ".net", 2009)};
const fui::KeyboardKey URL_SNIP_BOTTOM[] = {UKS("abc", fui::KeyKind::Mode, fui::QWERTY_KEY_MODE, 2),
                                            UKW("URL", nullptr, URL_PANEL_VALUE, 3),
                                            UK15("Del", fui::KeyKind::Delete, fui::QWERTY_KEY_BACKSPACE),
                                            UKS("OK", fui::KeyKind::Ok, fui::QWERTY_KEY_ENTER, 2)};

#undef UK
#undef UKA
#undef UKW
#undef UKS
#undef UK15

const fui::KeyboardRow URL_ROWS[] = {
    {URL_NUM_ROW, 10, 0}, {URL_ROW1, 10, 0}, {URL_ROW2, 9, 1}, {URL_ROW3, 9, 0}, {URL_BOTTOM, 6, 0}};
const fui::KeyboardRow URL_SHIFT_ROWS[] = {
    {URL_NUM_ROW, 10, 0}, {URL_SHIFT_ROW1, 10, 0}, {URL_SHIFT_ROW2, 9, 1}, {URL_SHIFT_ROW3, 9, 0}, {URL_BOTTOM, 6, 0}};
const fui::KeyboardRow URL_SNIP_ROWS[] = {
    {URL_SNIP_ROW1, 3, 0}, {URL_SNIP_ROW2, 3, 0}, {URL_SNIP_ROW3, 3, 0}, {URL_SNIP_BOTTOM, 4, 0}};

const fui::KeyboardLayout URL_LAYOUT{URL_ROWS, 5};
const fui::KeyboardLayout URL_SHIFT_LAYOUT{URL_SHIFT_ROWS, 5};
const fui::KeyboardLayout URL_SNIPPET_LAYOUT{URL_SNIP_ROWS, 4};

}  // namespace

void KeyboardEntryActivity::onEnter() {
  Activity::onEnter();
  cursorPos = text.length();
  // URL layers are EN-arranged app tables; everything else opens on the UI
  // language's layout, or on an enabled one if the user switched that off.
  layoutId = inputType == InputType::Url ? fui::KeyboardLayoutId::QwertyEn : keyboard_layouts::startingLayout();
  // The key only earns its slot in the bottom row with somewhere to go.
  const uint16_t enabledLayouts = keyboard_layouts::enabled();
  showLangKey = (enabledLayouts & (enabledLayouts - 1)) != 0;
  shifted = false;
  symbols = false;
  urlPanel = false;
  cursorMode = false;
  togglePos = false;
  passwordVisible = false;
  selRow = (inputType == InputType::Text) ? 1 : 2;
  selCol = 4;
  delPressCount = 0;
  hintVisible = false;
  hintShowTime = 0;
  backHeld = false;
  backLongHandled = false;
  firstRenderDone = false;
  lastRenderedTextHash = 0;
  lastRenderedCursorPos = 0;
  lastRenderedCursorMode = false;
  leftHeld = false;
  leftLongHandled = false;
  leftLastRepeatMs = 0;
  rightHeld = false;
  rightLongHandled = false;
  rightLastRepeatMs = 0;
  savedCursorPos = 0;
  rightStartCursorPos = 0;
  touchRouter.reset();
  touchRouter.holdMs = TOUCH_LONG_PRESS_MS;
  touchRouter.overrideHoldMs = TOUCH_DEL_LONG_PRESS_MS;
  interactionsReady = false;
  requestUpdate();
}

void KeyboardEntryActivity::onExit() { Activity::onExit(); }

const fui::KeyboardLayout& KeyboardEntryActivity::currentLayout() const {
  if (symbols) return fui::builtinKeyboardLayout(layoutId, shifted, true);
  if (inputType == InputType::Url) {
    if (urlPanel) return URL_SNIPPET_LAYOUT;
    return shifted ? URL_SHIFT_LAYOUT : URL_LAYOUT;
  }
  return fui::builtinKeyboardLayout(layoutId, shifted, false, /*numberRow=*/inputType != InputType::Text, showLangKey);
}

const fui::KeyboardKey* KeyboardEntryActivity::selectedKey() const {
  const fui::KeyboardLayout& layout = currentLayout();
  if (selRow < 0 || selRow >= layout.rowCount) return nullptr;
  const fui::KeyboardRow& row = layout.rows[selRow];
  if (selCol < 0 || selCol >= row.count) return nullptr;
  return &row.keys[selCol];
}

int KeyboardEntryActivity::selectedLogicalIndex() const {
  const fui::KeyboardLayout& layout = currentLayout();
  int index = 0;
  for (int r = 0; r < selRow && r < layout.rowCount; r++) {
    index += layout.rows[r].count;
  }
  return index + selCol;
}

void KeyboardEntryActivity::clampSelection() {
  const fui::KeyboardLayout& layout = currentLayout();
  if (layout.rowCount == 0) {
    selRow = 0;
    selCol = 0;
    return;
  }
  if (selRow < 0) selRow = 0;
  if (selRow >= layout.rowCount) selRow = layout.rowCount - 1;
  const int cols = layout.rows[selRow].count;
  if (selCol < 0) selCol = 0;
  if (selCol >= cols) selCol = cols > 0 ? cols - 1 : 0;
}

void KeyboardEntryActivity::moveSelectionRow(const int delta) {
  const fui::KeyboardLayout& layout = currentLayout();
  if (layout.rowCount == 0) return;
  const int prevRow = selRow;
  const int prevCol = selCol;
  const int oldCols = selRow < layout.rowCount ? layout.rows[selRow].count : 1;
  selRow = (selRow + delta + layout.rowCount) % layout.rowCount;
  const int newCols = layout.rows[selRow].count;

  // Smart bottom-row prediction: when moving DOWN onto the bottom action row
  // (from a letter/symbol row), pick the most likely action key (Space, OK, or
  // 123) based on what's been typed and which side of the keyboard you came from.
  if (delta > 0 && prevRow != layout.rowCount - 1 && selRow == layout.rowCount - 1 && !mappedInput.hasTouch()) {
    int16_t targetKey = 0;
    if (prevCol > 0) {  // keep col 0 mapped to far-left (123/Shift) when intentional
      const bool hasText = !text.empty();
      const bool endsWithSpace = hasText && text.back() == ' ';
      const bool hasSpace = hasText && text.find(' ') != std::string::npos;
      if (!hasText) {
        targetKey = fui::QWERTY_KEY_MODE;
      } else if (endsWithSpace) {
        // Already typed a space — avoid double-space; submit is the best next action.
        targetKey = fui::QWERTY_KEY_ENTER;
      } else if (prevCol >= oldCols - 1) {
        targetKey = fui::QWERTY_KEY_ENTER;
      } else if (hasSpace && prevCol * 2 >= oldCols) {
        // Multi-word query + right half -> OK; left/center -> Space for another word.
        targetKey = fui::QWERTY_KEY_ENTER;
      } else if (!hasSpace && prevCol * 3 >= oldCols * 2) {
        // Single-word query + right third -> OK; otherwise Space.
        targetKey = fui::QWERTY_KEY_ENTER;
      } else {
        targetKey = fui::QWERTY_KEY_SPACE;
      }
    }
    if (targetKey != 0) {
      for (int c = 0; c < newCols; c++) {
        if (layout.rows[selRow].keys[c].value == targetKey) {
          selCol = c;
          clampSelection();
          return;
        }
      }
    }
  }

  // Proportional column mapping keeps vertical travel intuitive between rows
  // of different key counts (e.g. a 10-key letter row over a 6-key bottom row).
  if (oldCols > 0 && newCols > 0 && oldCols != newCols) {
    selCol = selCol * newCols / oldCols;
  }
  clampSelection();
}

void KeyboardEntryActivity::moveSelectionCol(const int delta) {
  const fui::KeyboardLayout& layout = currentLayout();
  if (selRow < 0 || selRow >= layout.rowCount) return;
  const int cols = layout.rows[selRow].count;
  if (cols <= 0) return;
  selCol = (selCol + delta + cols) % cols;
}

bool KeyboardEntryActivity::syncSelectionToValue(const int16_t value) {
  const fui::KeyboardLayout& layout = currentLayout();
  for (int r = 0; r < layout.rowCount; r++) {
    for (int c = 0; c < layout.rows[r].count; c++) {
      if (layout.rows[r].keys[c].value == value) {
        selRow = r;
        selCol = c;
        return true;
      }
    }
  }
  return false;
}

size_t KeyboardEntryActivity::utf8Prev(const std::string& s, size_t pos) {
  if (pos == 0) return 0;
  pos--;
  while (pos > 0 && (static_cast<uint8_t>(s[pos]) & 0xC0) == 0x80) pos--;
  return pos;
}

size_t KeyboardEntryActivity::utf8Next(const std::string& s, size_t pos) {
  if (pos >= s.length()) return s.length();
  pos++;
  while (pos < s.length() && (static_cast<uint8_t>(s[pos]) & 0xC0) == 0x80) pos++;
  return pos;
}

void KeyboardEntryActivity::insertUtf8(const char* out) {
  if (!out || !*out) return;
  const size_t n = strlen(out);
  if (maxLength != 0 && text.length() + n > maxLength) return;
  if (cursorPos > text.length()) cursorPos = text.length();
  text.insert(cursorPos, out, n);
  cursorPos += n;
}

bool KeyboardEntryActivity::backspaceUtf8() {
  if (text.empty() || cursorPos == 0) return false;
  const size_t prev = utf8Prev(text, cursorPos);
  text.erase(prev, cursorPos - prev);
  cursorPos = prev;
  return true;
}

bool KeyboardEntryActivity::activateValue(const int16_t value, const bool longPress) {
  switch (value) {
    case fui::QWERTY_KEY_SHIFT:
      delPressCount = 0;
      hintVisible = false;
      // Letters: case toggle. Symbols: pages between "?123" and "#+=".
      shifted = !shifted;
      clampSelection();
      return true;
    case fui::QWERTY_KEY_MODE:
      delPressCount = 0;
      hintVisible = false;
      if (urlPanel) {
        urlPanel = false;
      } else {
        symbols = !symbols;
        shifted = false;
      }
      clampSelection();
      return true;
    case fui::QWERTY_KEY_LANG: {
      delPressCount = 0;
      hintVisible = false;
      const fui::KeyboardLayoutId nextId = keyboard_layouts::next(layoutId);
      // The non-Latin tables draw the key even with one layout enabled; a
      // full-screen e-ink repaint for an unchanged keyboard costs a second.
      if (nextId == layoutId) return false;
      layoutId = nextId;
      // Shift is per-layer: carrying it across would strand the new layout in
      // upper case. Row widths differ between scripts (Cyrillic runs 12/11/11
      // against Latin's 10/9/9), so the selection has to be re-clamped.
      shifted = false;
      clampSelection();
      return true;
    }
    case URL_PANEL_KEY:
      delPressCount = 0;
      hintVisible = false;
      urlPanel = !urlPanel;
      symbols = false;
      shifted = false;
      clampSelection();
      return true;
    case fui::QWERTY_KEY_ENTER:
      onComplete(text);
      return false;
    case fui::QWERTY_KEY_BACKSPACE:
      if (longPress) {
        text.clear();
        cursorPos = 0;
        return true;
      }
      delPressCount++;
      if (delPressCount >= 2) {
        hintVisible = true;
        hintShowTime = millis();
      }
      backspaceUtf8();
      return true;
    default: {
      delPressCount = 0;
      hintVisible = false;
      const fui::KeyboardLayout& layer = currentLayout();
      // keyboardAltOutputFor covers explicit alts and the letter case-flip.
      const char* out = longPress ? fui::keyboardAltOutputFor(layer, value) : nullptr;
      if (!out) out = fui::keyboardOutputFor(layer, value);
      if (!out) return false;
      insertUtf8(out);
      if (shifted && !symbols) {
        shifted = false;  // shift auto-releases after one character
        clampSelection();
      }
      // 3-tier "Magnetic Cursor" (word-prefix dictionary -> suffix-to-Space + 95 trigrams ->
      // center-biased bigram fallback) for non-touch D-pad typing on QWERTY.
      if (!mappedInput.hasTouch() && !symbols && inputType == InputType::Text && out[0] != '\0' && out[1] == '\0') {
        auto toLow = [](char c) -> char { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; };
        const char c1 = toLow(out[0]);
        char pred = 0;

        if (c1 == ' ') {
          // Top-center of QWERTY ('t' is #1 English word starter and <=3 taps from s/a/c/h/r/d/b/m/p/w)
          pred = 't';
        } else if (c1 >= 'a' && c1 <= 'z') {
          // Extract current lowercase word prefix ending at cursorPos (up to 16 chars)
          char word[17];
          size_t wlen = 0;
          size_t start = cursorPos;
          while (start > 0 && wlen < 16) {
            const char ch = toLow(text[start - 1]);
            if (ch < 'a' || ch > 'z') break;
            start--;
            wlen++;
          }
          for (size_t i = 0; i < wlen; i++) {
            word[i] = toLow(text[start + i]);
          }
          word[wlen] = '\0';

          // Tier 1: Frequency-ordered English + book/author prefix dictionary (flash-only .rodata)
          if (wlen >= 2) {
            static constexpr const char* const DICT[] = {
                // Top English & title words
                "the", "and", "of", "to", "in", "for", "with", "from", "that", "this", "into", "over", "under",
                "about", "after", "before", "between", "through", "without", "never", "always", "every", "other",
                "where", "when", "what", "which", "while", "there", "their", "they", "them", "then", "than",
                "have", "been", "were", "will", "would", "could", "should", "just", "like", "more", "most",
                "some", "only", "also", "very", "well", "back", "even", "still", "here", "down", "away", "again",
                "once", "upon", "book", "books", "story", "stories", "novel", "world", "house", "night", "light",
                "dark", "blood", "shadow", "king", "queen", "lord", "rings", "ring", "dune", "harry", "potter",
                "chronicles", "empire", "kingdom", "throne", "dragon", "magic", "sword", "fire", "wind", "star",
                "stars", "moon", "time", "life", "death", "love", "heart", "secret", "mystery", "history", "guide",
                "complete", "collected", "poems", "essays", "first", "last", "great", "little", "black", "white",
                "green", "blue", "gold", "silver", "iron", "glass", "stone", "bone", "city", "garden", "forest",
                "mountain", "river", "island", "tower", "castle", "palace", "bridge", "road", "path", "door",
                "window", "mirror", "dream", "song", "name", "game", "peace", "science", "philosophy", "psychology",
                "atomic", "habits", "sapiens", "thinking", "power", "woman", "girl", "child", "children", "people",
                "human", "mind", "body", "soul", "earth", "space", "galaxy", "universe", "future", "past",
                "american", "english", "modern", "ancient", "good", "small", "long", "short", "high", "deep",
                "wild", "lost", "found", "dead", "alive", "broken", "silent", "hidden", "forgotten", "invisible",
                "infinite", "eternal", "final", "origin", "return", "rise", "fall", "beyond", "three", "four",
                "five", "seven", "hundred", "thousand", "million",
                // Popular authors & series keywords
                "stephen", "brandon", "sanderson", "tolkien", "agatha", "christie", "george", "martin", "frank",
                "herbert", "isaac", "asimov", "neil", "gaiman", "terry", "pratchett", "ursula", "octavia",
                "patrick", "rothfuss", "robin", "hobb", "abercrombie", "pierce", "brown", "rebecca", "sarah",
                "james", "john", "david", "michael", "robert", "william", "richard", "charles", "thomas", "jane",
                "austen", "mary", "shelley", "bram", "stoker", "herman", "melville", "fyodor", "dostoevsky",
                "tolstoy", "franz", "kafka", "albert", "camus", "oscar", "wilde", "mark", "twain", "ernest",
                "hemingway", "scott", "fitzgerald", "gatsby", "harper", "virginia", "woolf", "charlotte", "emily",
                "bronte", "arthur", "conan", "doyle", "sherlock", "holmes", "jules", "verne", "bradbury", "philip",
                "kurt", "vonnegut", "douglas", "adams", "cormac", "mccarthy", "haruki", "murakami", "donna",
                "tartt", "gillian", "flynn", "andy", "weir", "blake", "crouch", "martha", "wells", "becky",
                "chambers", "susanna", "clarke", "madeline", "miller", "taylor", "jenkins", "reid", "henry",
                "colleen", "hoover", "kristin", "hannah", "delia", "owens", "paulo", "coelho", "khaled",
                "hosseini", "kazuo", "ishiguro", "gabriel", "garcia", "marquez", "borges", "mistborn", "stormlight",
                "hobbit", "foundation", "ender", "hyperion", "witcher", "wheel", "narnia", "odyssey", "iliad",
                "frankenstein", "dracula", "pride", "prejudice", "mockingbird", "catcher", "alchemist", "project",
                "hail", "martian",
            };
            bool exactMatch = false;
            for (const char* w : DICT) {
              if (std::strncmp(w, word, wlen) == 0) {
                if (w[wlen] == '\0') {
                  exactMatch = true;
                  // Immediate Space for complete common stop words & 4+ letter matches
                  if (wlen >= 3 || (wlen == 2 && (std::strcmp(word, "of") == 0 || std::strcmp(word, "to") == 0 ||
                                                  std::strcmp(word, "in") == 0 || std::strcmp(word, "by") == 0))) {
                    pred = ' ';
                    break;
                  }
                } else {
                  pred = w[wlen];
                  break;
                }
              }
            }
            if (pred == 0 && exactMatch) pred = ' ';
          }

          // Tier 2a: Strong English word-ending suffixes (wlen >= 3) -> snap to SPACE
          if (pred == 0 && wlen >= 3) {
            const char* tail3 = word + wlen - 3;
            static constexpr const char* const END_SUFFIX3[] = {
                "ing", "ion", "ent", "ant", "est", "ful", "ous", "ive", "ble", "ery", "ory", "ary",
                "ity", "ism", "ist", "ize", "ate", "ure", "age", "ess", "ish", "ood", "ook", "own",
                "ght", "tch", "dge", "nce", "nse", "rse", "ver", "ter", "der", "ner", "per", "ber",
                "ker", "mer", "ser", "ler", "ger", "her", "man", "men", "son", "ton", "day", "way",
            };
            for (const char* suf : END_SUFFIX3) {
              if (tail3[0] == suf[0] && tail3[1] == suf[1] && tail3[2] == suf[2]) {
                pred = ' ';
                break;
              }
            }
          }

          // Tier 2b: High-confidence English trigrams (c0, c1 -> pred)
          if (pred == 0 && wlen >= 2) {
            const char c0 = word[wlen - 2];
            struct Trigram {
              char a;
              char b;
              char next;
            };
            static constexpr Trigram TRIGRAMS[] = {
                {'t', 'h', 'e'}, {'h', 'e', 'r'}, {'i', 'n', 'g'}, {'e', 'r', 'e'}, {'a', 'n', 'd'}, {'r', 'e', 'a'},
                {'o', 'n', 'e'}, {'a', 't', 'e'}, {'e', 'n', 't'}, {'t', 'i', 'o'}, {'e', 's', 't'}, {'o', 'r', 'e'},
                {'t', 'e', 'r'}, {'a', 'l', 'l'}, {'a', 'r', 'e'}, {'s', 't', 'a'}, {'s', 'e', 'r'}, {'h', 'a', 'v'},
                {'o', 'u', 'r'}, {'i', 'o', 'n'}, {'l', 'e', 'a'}, {'v', 'e', 'r'}, {'c', 'o', 'm'}, {'m', 'e', 'n'},
                {'d', 'e', 'r'}, {'h', 'i', 's'}, {'r', 'i', 'n'}, {'r', 'o', 'm'}, {'i', 'c', 'a'}, {'n', 'e', 'w'},
                {'e', 'a', 'r'}, {'r', 'a', 'n'}, {'l', 'i', 'g'}, {'c', 'h', 'a'}, {'m', 'a', 'n'}, {'s', 'i', 'o'},
                {'o', 'm', 'e'}, {'u', 'r', 'e'}, {'c', 'a', 'n'}, {'e', 'l', 'l'}, {'t', 'a', 'l'}, {'l', 'a', 'n'},
                {'d', 'i', 's'}, {'f', 'o', 'r'}, {'h', 'o', 'u'}, {'p', 'e', 'r'}, {'e', 'c', 't'}, {'p', 'r', 'o'},
                {'n', 'o', 't'}, {'u', 's', 'e'}, {'a', 'c', 't'}, {'o', 't', 'h'}, {'i', 'l', 'l'}, {'t', 'r', 'a'},
                {'n', 'c', 'e'}, {'s', 'o', 'n'}, {'u', 'n', 'd'}, {'l', 'o', 'r'}, {'w', 'a', 's'}, {'i', 'e', 's'},
                {'e', 'e', 'n'}, {'o', 'o', 'k'}, {'s', 'h', 'e'}, {'w', 'h', 'a'}, {'q', 'u', 'e'}, {'b', 'r', 'o'},
                {'c', 'r', 'o'}, {'d', 'r', 'a'}, {'f', 'l', 'o'}, {'f', 'r', 'o'}, {'g', 'l', 'a'}, {'g', 'r', 'e'},
                {'p', 'l', 'a'}, {'s', 'c', 'i'}, {'s', 'k', 'y'}, {'s', 'l', 'e'}, {'s', 'm', 'a'}, {'s', 'n', 'o'},
                {'s', 'p', 'a'}, {'s', 'w', 'o'}, {'t', 'w', 'i'}, {'w', 'r', 'i'}, {'k', 'n', 'i'}, {'p', 'h', 'i'},
                {'g', 'h', 't'}, {'c', 'k', ' '}, {'n', 'd', ' '}, {'n', 'g', ' '}, {'n', 't', ' '}, {'e', 'd', ' '},
                {'l', 'y', ' '}, {'l', 'l', ' '}, {'s', 's', ' '}, {'c', 'e', ' '}, {'g', 'e', ' '}, {'r', 's', ' '},
            };
            for (const auto& tg : TRIGRAMS) {
              if (tg.a == c0 && tg.b == c1) {
                pred = tg.next;
                break;
              }
            }
          }

          // Tier 3: Center-biased English bigram fallback (avoids flinging to far edges on weak guesses)
          if (pred == 0) {
            static constexpr char BIGRAM_NEXT[26] = {
                // a    b    c    d    e    f    g    h    i    j    k    l    m
                'n', 'r', 'h', 'e', 'r', 'o', 'h', 'e', 'n', 'u', 'i', 'i', 'a',
                // n    o    p    q    r    s    t    u    v    w    x    y    z
                'g', 'n', 'r', 'u', 'e', 't', 'h', 'r', 'e', 'h', 't', 'o', 'e',
            };
            pred = BIGRAM_NEXT[c1 - 'a'];
          }
        }
        if (pred != 0) {
          syncSelectionToValue(static_cast<int16_t>(pred));
        }
      }
      return true;
    }
  }
}

bool KeyboardEntryActivity::clearAllOrAltOnSelected() {
  const fui::KeyboardKey* key = selectedKey();
  if (!key) return false;
  if (key->value == fui::QWERTY_KEY_BACKSPACE) {
    text.clear();
    cursorPos = 0;
    return true;
  }
  // Explicit alts and the letter case-flip, same as touch long-press.
  const char* alt = fui::keyboardAltOutputFor(currentLayout(), key->value);
  if (alt) {
    insertUtf8(alt);
    return true;
  }
  return false;
}

std::string KeyboardEntryActivity::displayTextForCurrentState() const {
  std::string displayText = text;
  if (inputType != InputType::Password || passwordVisible) {
    return displayText;
  }

  // Keep byte offsets aligned with text, but never reveal a lone UTF-8 byte.
  const size_t revealEnd = cursorMode ? 0 : std::min(cursorPos, text.length());
  const size_t revealStart = utf8Prev(text, revealEnd);
  for (size_t i = 0; i < displayText.length(); i++) {
    if (i < revealStart || i >= revealEnd) {
      displayText[i] = '*';
    }
  }
  return displayText;
}

int KeyboardEntryActivity::measureRange(std::string& s, const int start, const int end) const {
  if (end <= start) return 0;
  // s[end] is writable even at s.length() (the terminator slot); only '\0' may
  // be written there, which is exactly what the measurement needs.
  const char saved = s[end];
  s[end] = '\0';
  const int width = renderer.getTextAdvanceX(UI_12_FONT_ID, s.c_str() + start, EpdFontFamily::REGULAR);
  s[end] = saved;
  return width;
}

bool KeyboardEntryActivity::rangeIsRtl(std::string& s, const int start, const int end) const {
  if (end <= start) return false;
  const char saved = s[end];
  s[end] = '\0';
  const bool isRtl = BidiUtils::detectParagraphLevel(s.c_str() + start, 0, end - start) != 0;
  s[end] = saved;
  return isRtl;
}

int KeyboardEntryActivity::lineBreakEnd(std::string& s, const int start, const int maxWidth) const {
  const int len = static_cast<int>(s.length());
  if (measureRange(s, start, len) <= maxWidth) return len;
  int lo = start + 1;
  int hi = len - 1;
  int best = start + 1;
  while (lo <= hi) {
    const int mid = lo + (hi - lo) / 2;
    if (measureRange(s, start, mid) <= maxWidth) {
      best = mid;
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }

  // The byte-index search can stop inside a character; snap back to a boundary,
  // keeping one whole character so the wrap loop always advances.
  const int firstCharEnd = static_cast<int>(utf8Next(s, static_cast<size_t>(start)));
  while (best > start && (static_cast<uint8_t>(s[best]) & 0xC0) == 0x80) best--;
  // Widths measured mid-character are unreliable, so the search can overshoot.
  while (best > firstCharEnd && measureRange(s, start, best) > maxWidth) {
    best = static_cast<int>(utf8Prev(s, static_cast<size_t>(best)));
  }
  return best < firstCharEnd ? firstCharEnd : best;
}

bool KeyboardEntryActivity::cursorPositionFromPoint(const int x, const int y, size_t& position) const {
  // Key taps are the overwhelmingly common case; they land on the keyboard,
  // never the text field, so skip the wrap/measure work entirely.
  if (y >= keyboardRect().y) return false;

  const auto& metrics = UITheme::getInstance().getMetrics();
  // Text and cursor hit-testing live in the same bezel-safe content box the
  // field underline (drawTextField) and keyboard use; deriving the margin from
  // getScreenWidth() instead offset taps from the glyphs by content.x on
  // inset panels (EEGO A4).
  const Rect content = UITheme::getContentArea(renderer);

  const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const int inputStartY = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing +
                          metrics.verticalSpacing * 4 + metrics.keyboardVerticalOffset;

  int availableWidth = content.width;
  if (gpio.deviceIsX3()) {
    availableWidth -= 2 * metrics.sideButtonHintsWidth;
  }
  const int effectiveMargin = (content.width - availableWidth * metrics.keyboardTextFieldWidthPercent / 100) / 2;
  const int textLeft = content.x + effectiveMargin;
  const int toggleGap = inputType == InputType::Password ? 4 : 0;
  const int toggleReserve = inputType == InputType::Password ? std::max(renderer.getTextWidth(UI_12_FONT_ID, "[abc]"),
                                                                        renderer.getTextWidth(UI_12_FONT_ID, "[***]")) +
                                                                   toggleGap
                                                             : 0;
  const int textAreaWidth = content.width - 2 * effectiveMargin - toggleReserve;
  const int maxLineWidth = textAreaWidth;
  const bool centerText = metrics.keyboardCenteredText;
  std::string displayText = displayTextForCurrentState();

  int lineStartIdx = 0;
  int lineY = inputStartY;
  int lastLineStartIdx = 0;
  int lastLineEndIdx = static_cast<int>(displayText.length());
  int lastLineStartX = textLeft;
  int lastLineWidth = 0;

  while (true) {
    const int lineEndIdx = lineBreakEnd(displayText, lineStartIdx, maxLineWidth);
    const int textWidth = measureRange(displayText, lineStartIdx, lineEndIdx);
    const int lineStartX = centerText ? textLeft + (maxLineWidth - textWidth) / 2 : textLeft;
    const bool isRtl = rangeIsRtl(displayText, lineStartIdx, lineEndIdx);
    lastLineStartIdx = lineStartIdx;
    lastLineEndIdx = lineEndIdx;
    lastLineStartX = lineStartX;
    lastLineWidth = textWidth;

    if (y >= lineY - metrics.verticalSpacing && y < lineY + lineHeight + metrics.verticalSpacing) {
      if (x <= lineStartX) {
        position = static_cast<size_t>(isRtl ? lineEndIdx : lineStartIdx);
        return true;
      }
      if (x >= lineStartX + textWidth) {
        position = static_cast<size_t>(isRtl ? lineStartIdx : lineEndIdx);
        return true;
      }

      int previousWidth = 0;
      for (int i = lineStartIdx; i < lineEndIdx;) {
        const int next = static_cast<int>(utf8Next(displayText, static_cast<size_t>(i)));
        const int nextWidth = measureRange(displayText, lineStartIdx, next);
        const int halfAdvance = (nextWidth - previousWidth) / 2;
        const int midpoint =
            isRtl ? lineStartX + textWidth - previousWidth - halfAdvance : lineStartX + previousWidth + halfAdvance;
        if ((isRtl && x >= midpoint) || (!isRtl && x < midpoint)) {
          position = static_cast<size_t>(i);
          return true;
        }
        previousWidth = nextWidth;
        i = next;
      }
      position = static_cast<size_t>(lineEndIdx);
      return true;
    }

    if (lineEndIdx == static_cast<int>(displayText.length())) {
      break;
    }

    lineY += lineHeight;
    lineStartIdx = lineEndIdx;
  }

  const int underlineBottom = lineY + lineHeight + metrics.verticalSpacing + 8;
  if (y >= inputStartY - metrics.verticalSpacing && y < underlineBottom && x >= textLeft &&
      x < textLeft + maxLineWidth + toggleReserve) {
    const bool isRtl = rangeIsRtl(displayText, lastLineStartIdx, lastLineEndIdx);
    const bool insideText = x < lastLineStartX + lastLineWidth;
    position = static_cast<size_t>(insideText == isRtl ? lastLineEndIdx : lastLineStartIdx);
    return true;
  }

  return false;
}

fui::Rect KeyboardEntryActivity::keyboardRect() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect content = UITheme::getContentArea(renderer);  // clear the bezel on rounded panels
  const int pageHeight = renderer.getScreenHeight();
  const int rows = currentLayout().rowCount;
  const bool hasTouch = mappedInput.hasTouch();
  const int height = keyboardKeysHeight(metrics, rows, hasTouch);
  const int hintGap = hasTouch ? metrics.verticalSpacing - metrics.keyboardVerticalOffset : BUTTON_KEYBOARD_HINT_GAP;
  const int y = pageHeight - metrics.buttonHintsHeight - height - hintGap;
  return fui::Rect{static_cast<int16_t>(content.x), static_cast<int16_t>(y), static_cast<int16_t>(content.width),
                   static_cast<int16_t>(hasTouch ? pageHeight - y : height)};
}

void KeyboardEntryActivity::loop() {
  int tx = 0;
  int ty = 0;

  size_t touchedCursorPos = 0;
  if (mappedInput.wasScreenTapped(tx, ty) && cursorPositionFromPoint(tx, ty, touchedCursorPos)) {
    haptic_feedback::touchAction();
    cursorPos = std::min(touchedCursorPos, text.length());
    // The masked text field maps taps per byte; snap back to a boundary so
    // the cursor never lands inside a multi-byte character.
    while (cursorPos > 0 && cursorPos < text.length() && (static_cast<uint8_t>(text[cursorPos]) & 0xC0) == 0x80) {
      cursorPos--;
    }
    cursorMode = false;
    togglePos = false;
    hintVisible = false;
    touchRouter.reset();
    requestUpdate();
    return;
  }

  if (!cursorMode && interactionsReady) {
    const bool pressedDown = mappedInput.wasScreenTouchDown(tx, ty);
    int tapX = 0;
    int tapY = 0;
    const bool tapped = mappedInput.wasScreenTapped(tapX, tapY);
    int hx = 0;
    int hy = 0;
    const bool inContact = mappedInput.isScreenTouchHeld(hx, hy);

    const fui::TouchHoldRouter::Result result =
        touchRouter.update(interactions, pressedDown, static_cast<int16_t>(tx), static_cast<int16_t>(ty), tapped,
                           static_cast<int16_t>(tapX), static_cast<int16_t>(tapY), inContact, millis());
    if (result.event) {
      syncSelectionToValue(result.event.value);
      if (activateValue(result.event.value, result.event.longPress)) {
        haptic_feedback::touchAction(result.event.longPress);
        requestUpdate();
      }
      return;
    }
    if (result.activeChanged) {
      requestUpdate();
    }
    if (pressedDown || tapped) {
      return;
    }
  }

  if (!cursorMode && mappedInput.wasPressed(MappedInputManager::Button::Up)) {
    upHeld = true;
    upLongHandled = false;
  }

  if (upHeld && !upLongHandled && mappedInput.isPressed(MappedInputManager::Button::Up) &&
      mappedInput.getHeldTime() > LONG_PRESS_MS) {
    cursorMode = true;
    upLongHandled = true;
    hintVisible = true;
    hintShowTime = millis();
    requestUpdate();
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    if (upHeld && !upLongHandled && !cursorMode) {
      moveSelectionRow(-1);
      requestUpdate();
    }
    upHeld = false;
    upLongHandled = false;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Down)) {
    downHeld = true;
    if (cursorMode) {
      togglePos = false;
      passwordVisible = false;
      cursorMode = false;
      hintVisible = false;
      downLongHandled = true;
      requestUpdate();
    } else {
      // Down has no long-press action outside cursorMode: fire immediately on press.
      moveSelectionRow(1);
      downLongHandled = true;
      requestUpdate();
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    downHeld = false;
    downLongHandled = false;
  }

  if (!cursorMode && mappedInput.wasPressed(MappedInputManager::Button::Left)) {
    leftHeld = true;
    leftLongHandled = false;
    leftLastRepeatMs = 0;
  }

  if (leftHeld && !cursorMode && mappedInput.isPressed(MappedInputManager::Button::Left)) {
    const unsigned long heldMs = mappedInput.getHeldTime();
    const unsigned long now = millis();
    if (!leftLongHandled && heldMs >= LR_ROW_HOLD_MS) {
      moveSelectionRow(-1);
      leftLongHandled = true;
      leftLastRepeatMs = now;
      requestUpdate();
    } else if (leftLongHandled && (now - leftLastRepeatMs) >= LR_ROW_REPEAT_MS) {
      moveSelectionRow(-1);
      leftLastRepeatMs = now;
      requestUpdate();
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    if (cursorMode) {
      if (togglePos) {
        cursorPos = savedCursorPos;
        togglePos = false;
        requestUpdate();
      } else if (cursorPos > 0) {
        cursorPos = utf8Prev(text, cursorPos);
        requestUpdate();
      }
    } else if (leftHeld && !leftLongHandled) {
      moveSelectionCol(-1);
      requestUpdate();
    }
    leftHeld = false;
    leftLongHandled = false;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Right)) {
    if (cursorMode) {
      if (inputType == InputType::Password && !togglePos) {
        rightHeld = true;
        rightLongHandled = false;
        rightStartCursorPos = cursorPos;
      }
    } else {
      rightHeld = true;
      rightLongHandled = false;
      rightLastRepeatMs = 0;
    }
  }

  if (rightHeld && mappedInput.isPressed(MappedInputManager::Button::Right)) {
    if (cursorMode) {
      if (!rightLongHandled && mappedInput.getHeldTime() > LONG_PRESS_MS && inputType == InputType::Password &&
          !togglePos) {
        savedCursorPos = rightStartCursorPos;
        togglePos = true;
        rightLongHandled = true;
        requestUpdate();
      }
    } else {
      const unsigned long heldMs = mappedInput.getHeldTime();
      const unsigned long now = millis();
      if (!rightLongHandled && heldMs >= LR_ROW_HOLD_MS) {
        moveSelectionRow(1);
        rightLongHandled = true;
        rightLastRepeatMs = now;
        requestUpdate();
      } else if (rightLongHandled && (now - rightLastRepeatMs) >= LR_ROW_REPEAT_MS) {
        moveSelectionRow(1);
        rightLastRepeatMs = now;
        requestUpdate();
      }
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    if (cursorMode) {
      if (inputType == InputType::Password) {
        rightHeld = false;
        rightLongHandled = false;
      }
      if (!togglePos && cursorPos < text.length()) {
        cursorPos = utf8Next(text, cursorPos);
        requestUpdate();
      }
      return;
    }
    if (rightHeld && !rightLongHandled) {
      moveSelectionCol(1);
      requestUpdate();
    }
    rightHeld = false;
    rightLongHandled = false;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    confirmHeld = true;
    confirmLongHandled = false;
  }

  const fui::KeyboardKey* selKey = selectedKey();
  const bool selectedDel = selKey && selKey->value == fui::QWERTY_KEY_BACKSPACE;

  if (confirmHeld && !confirmLongHandled && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() > DEL_LONG_PRESS_MS && selectedDel) {
    clearAllOrAltOnSelected();
    confirmLongHandled = true;
    requestUpdate();
  }

  if (confirmHeld && !confirmLongHandled && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() > LONG_PRESS_MS) {
    if (!selectedDel && clearAllOrAltOnSelected()) {
      requestUpdate();
      confirmLongHandled = true;
    } else if (!selectedDel && !cursorMode) {
      // Long-press Confirm on any normal letter submits immediately (no crawling to OK!).
      confirmLongHandled = true;
      onComplete(text);
      return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (confirmHeld && !confirmLongHandled && !cursorMode) {
      if (selKey && activateValue(selKey->value, false)) {
        requestUpdate();
      }
    } else if (confirmHeld && !confirmLongHandled && cursorMode && inputType == InputType::Password && togglePos) {
      passwordVisible = !passwordVisible;
      requestUpdate();
    }
    confirmHeld = false;
    confirmLongHandled = false;
  }

  // Short-press Back = Backspace when text is non-empty (Cancel when empty);
  // Long-press Back = Cancel/Exit immediately.
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    backHeld = true;
    backLongHandled = false;
  }
  if (backHeld && !backLongHandled && mappedInput.isPressed(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() > LONG_PRESS_MS) {
    backLongHandled = true;
    onCancel();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (backHeld && !backLongHandled) {
      if (backspaceUtf8()) {
        requestUpdate();
      } else {
        onCancel();
      }
    }
    backHeld = false;
    backLongHandled = false;
  }

  if (hintVisible && !cursorMode && millis() - hintShowTime > 4000) {
    hintVisible = false;
    requestUpdate();
  }
}

void KeyboardEntryActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const Rect content = UITheme::getContentArea(renderer);  // bezel-safe content bounds
  const auto& metrics = UITheme::getInstance().getMetrics();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, title.c_str());

  const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const int inputStartY = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing +
                          metrics.verticalSpacing * 4 + metrics.keyboardVerticalOffset;
  int inputHeight = 0;

  std::string displayText = displayTextForCurrentState();

  const bool isPassword = (inputType == InputType::Password);
  // Field text/cursor share the bezel-safe content box the underline and
  // keyboard use (matches cursorPositionFromPoint); content.x offsets them past
  // the bezel on inset panels (EEGO A4).
  int availableWidth = content.width;
  if (gpio.deviceIsX3()) {
    availableWidth -= 2 * metrics.sideButtonHintsWidth;
  }
  const int effectiveMargin = (content.width - availableWidth * metrics.keyboardTextFieldWidthPercent / 100) / 2;
  const int textLeft = content.x + effectiveMargin;
  const int toggleGap = isPassword ? 4 : 0;
  const int toggleReserve = isPassword ? std::max(renderer.getTextWidth(UI_12_FONT_ID, "[abc]"),
                                                  renderer.getTextWidth(UI_12_FONT_ID, "[***]")) +
                                             toggleGap
                                       : 0;
  const int textAreaWidth = content.width - 2 * effectiveMargin - toggleReserve;
  const int maxLineWidth = textAreaWidth;
  const bool centerText = metrics.keyboardCenteredText;

  // The cursor spans a whole code point: a lone byte of it renders as a replacement glyph.
  // Masking is per byte, so displayText keeps text's length and the same span applies to both.
  const size_t cursorCharBytes = (cursorPos < text.length()) ? utf8Next(text, cursorPos) - cursorPos : 0;
  char cursorChar[8] = {};         // the character under the cursor
  char displayCursorChar[8] = {};  // same span of displayText, masked for passwords
  if (cursorCharBytes > 0) {
    const size_t n = std::min(cursorCharBytes, sizeof(cursorChar) - 1);
    memcpy(cursorChar, text.data() + cursorPos, n);
    memcpy(displayCursorChar, displayText.data() + cursorPos, n);
  }

  int cursorCharWidth = 6;
  if (cursorCharBytes > 0) {
    int w = renderer.getTextWidth(UI_12_FONT_ID, cursorChar);
    if (w > cursorCharWidth) cursorCharWidth = w;
  }

  int lineStartIdx = 0;
  int textWidth = 0;
  int cursorPixelX = textLeft;
  int cursorLineY = inputStartY;
  bool cursorDrawn = false;

  while (true) {
    const int lineEndIdx = lineBreakEnd(displayText, lineStartIdx, maxLineWidth);
    const std::string lineText = displayText.substr(lineStartIdx, lineEndIdx - lineStartIdx);
    textWidth = renderer.getTextAdvanceX(UI_12_FONT_ID, lineText.c_str(), EpdFontFamily::REGULAR);
    {
      const bool isRtl = rangeIsRtl(displayText, lineStartIdx, lineEndIdx);
      const int lineStartX = centerText ? textLeft + (maxLineWidth - textWidth) / 2 : textLeft;
      const bool isLastLine = (lineEndIdx == static_cast<int>(displayText.length()));
      bool isCursorLine = false;
      if (!cursorDrawn && cursorPos >= lineStartIdx &&
          (isLastLine ? cursorPos <= lineEndIdx : cursorPos < lineEndIdx)) {
        std::string beforeCursor;
        if (isPassword && !passwordVisible && cursorMode) {
          beforeCursor = std::string(cursorPos - lineStartIdx, '*');
        } else {
          beforeCursor = displayText.substr(lineStartIdx, cursorPos - lineStartIdx);
        }
        int beforeWidth = renderer.getTextAdvanceX(UI_12_FONT_ID, beforeCursor.c_str(), EpdFontFamily::REGULAR);
        int throughCursorWidth = beforeWidth;
        int kernOffset = 0;
        if (cursorCharBytes > 0) {
          std::string beforeAndCursor = beforeCursor + displayCursorChar;
          throughCursorWidth = renderer.getTextAdvanceX(UI_12_FONT_ID, beforeAndCursor.c_str(), EpdFontFamily::REGULAR);
          int charAdvance = renderer.getTextAdvanceX(UI_12_FONT_ID, displayCursorChar, EpdFontFamily::REGULAR);
          kernOffset = throughCursorWidth - beforeWidth - charAdvance;
        }
        if (isRtl) {
          const int logicalWidth = cursorMode && cursorCharBytes > 0 ? throughCursorWidth : beforeWidth;
          cursorPixelX = lineStartX + textWidth - logicalWidth;
        } else {
          cursorPixelX = lineStartX + beforeWidth + kernOffset;
        }
        cursorLineY = inputStartY + inputHeight;
        cursorDrawn = true;
        isCursorLine = true;
      }

      if (isCursorLine && cursorMode && isPassword && !passwordVisible && !togglePos) {
        // Draw text in 3 parts to avoid block cursor overflowing onto next char.
        // displayText uses '*' for all chars; actual char may be wider than '*'.
        // Part 1: chars before cursor position
        const std::string part1 = displayText.substr(lineStartIdx, cursorPos - lineStartIdx);
        renderer.drawText(UI_12_FONT_ID, lineStartX, inputStartY + inputHeight, part1.c_str());
        // Part 2: skip cursor slot (block + actual char drawn later)
        // Part 3: chars after cursor position (skip char under cursor), starting at cursorPixelX + cursorCharWidth
        const int afterStart = static_cast<int>(cursorPos + cursorCharBytes);
        const int afterEnd = lineEndIdx;
        if (afterStart < afterEnd) {
          const std::string part3 = displayText.substr(afterStart, afterEnd - afterStart);
          renderer.drawText(UI_12_FONT_ID, cursorPixelX + cursorCharWidth, inputStartY + inputHeight, part3.c_str());
        }
      } else {
        renderer.drawText(UI_12_FONT_ID, lineStartX, inputStartY + inputHeight, lineText.c_str());
      }
      if (lineEndIdx == static_cast<int>(displayText.length())) {
        break;
      }

      inputHeight += lineHeight;
      lineStartIdx = lineEndIdx;
    }
  }

  const int fieldWidth = (inputHeight > 0) ? maxLineWidth : textWidth;
  const int lineMargin = effectiveMargin;
  GUI.drawTextField(renderer, Rect{content.x, inputStartY, content.width, inputHeight}, fieldWidth, cursorMode,
                    lineMargin, content.width - 2 * lineMargin);

  if (cursorMode && !togglePos && cursorPos <= displayText.length()) {
    static constexpr int blockPadding = 1;
    renderer.fillRect(cursorPixelX - blockPadding, cursorLineY, cursorCharWidth + blockPadding * 2, lineHeight, true);
    if (cursorCharBytes > 0) {
      renderer.drawText(UI_12_FONT_ID, cursorPixelX, cursorLineY, cursorChar, false);
    }
  } else if (cursorPos <= displayText.length()) {
    static constexpr int serifW = 3;
    const int cX = cursorPixelX;
    const int cY = cursorLineY;
    const int cBottom = cursorLineY + lineHeight - 1;
    renderer.fillRect(cX, cY, 2, lineHeight, true);
    renderer.drawLine(cX - serifW, cY, cX - 1, cY, 2, true);
    renderer.drawLine(cX + 1, cY, cX + serifW, cY, 2, true);
    renderer.drawLine(cX - serifW, cBottom, cX - 1, cBottom, 2, true);
    renderer.drawLine(cX + 1, cBottom, cX + serifW, cBottom, 2, true);
  }

  if (isPassword) {
    const char* toggleLabel = passwordVisible ? "[***]" : "[abc]";
    const int toggleWidth = renderer.getTextWidth(UI_12_FONT_ID, toggleLabel);
    const int toggleX = content.x + content.width - effectiveMargin - toggleWidth;
    const int toggleY = inputStartY + inputHeight;
    const bool toggleSelected = cursorMode && togglePos;

    if (toggleSelected) {
      renderer.fillRect(toggleX - 2, toggleY, toggleWidth + 5, lineHeight + 3, true);
      renderer.drawText(UI_12_FONT_ID, toggleX, toggleY, toggleLabel, false);
    } else {
      renderer.drawText(UI_12_FONT_ID, toggleX, toggleY, toggleLabel, true);
    }
  }

  if (hintVisible && cursorMode && !text.empty()) {
    const int hintLh = renderer.getLineHeight(SMALL_FONT_ID);
    const int underlineY = inputStartY + inputHeight + lineHeight + metrics.verticalSpacing;
    const int hintY = underlineY + 4;
    int hintLineY = hintY;
    if (inputType == InputType::Password && togglePos) {
      renderer.drawCenteredText(
          SMALL_FONT_ID, hintLineY,
          passwordVisible ? tr(STR_KB_HINT_TOGGLE_HIDE_PASSWORD) : tr(STR_KB_HINT_TOGGLE_SHOW_PASSWORD), true);
      hintLineY += hintLh;
      renderer.drawCenteredText(SMALL_FONT_ID, hintLineY, tr(STR_KB_HINT_RETURN_CURSOR), true);
    } else {
      renderer.drawCenteredText(SMALL_FONT_ID, hintLineY, tr(STR_KB_HINT_MOVE_CURSOR), true);
      hintLineY += hintLh;
      if (inputType == InputType::Password) {
        const char* passTip = passwordVisible ? tr(STR_KB_HINT_HIDE_PASSWORD) : tr(STR_KB_HINT_SHOW_PASSWORD);
        renderer.drawCenteredText(SMALL_FONT_ID, hintLineY, passTip, true);
      }
    }
  }

  const fui::Rect kbRect = keyboardRect();
  const int keysHeight = keyboardKeysHeight(metrics, currentLayout().rowCount, mappedInput.hasTouch());
  const fui::Rect keysRect{kbRect.x, static_cast<int16_t>(kbRect.y + (kbRect.height - keysHeight) / 2), kbRect.width,
                           static_cast<int16_t>(keysHeight)};

  const int tipsLh = renderer.getLineHeight(SMALL_FONT_ID);
  const int underlineBottom = inputStartY + inputHeight + lineHeight + metrics.verticalSpacing + 4;
  auto drawTip = [&](const char* tip, int y) { renderer.drawCenteredText(SMALL_FONT_ID, y, tip, true); };

  // Reserve the Clear Text row even when the entry is empty.
  const int tipCount = cursorMode ? 1 : urlPanel ? 3 : symbols ? 2 : 3 + (inputType == InputType::Url ? 1 : 0);
  const int tipsHeight = (tipCount + 1) * tipsLh;
  // Reserve cursor instructions even for an empty field; passwords need a second row.
  const int tipsTop = underlineBottom + (cursorMode ? (isPassword ? 2 : 1) * tipsLh : 0);

  if (kbRect.y - tipsTop >= tipsHeight) {
    int y = tipsTop + (kbRect.y - tipsTop - tipsHeight) / 2;
    drawTip(tr(STR_KB_TIPS), y);
    y += tipsLh;
    if (!cursorMode) {
      drawTip(tr(STR_KB_HINT_EDIT_ENTRY), y);
      y += tipsLh;
    }
    if (cursorMode) {
      drawTip(tr(STR_KB_HINT_RETURN_KEYBOARD), y);
    } else if (urlPanel) {
      drawTip(tr(STR_KB_HINT_EXIT_URL_MODE), y);
      y += tipsLh;
      if (!text.empty()) {
        drawTip(tr(STR_KB_HINT_CLEAR_TEXT), y);
      }
    } else if (symbols) {
      if (!text.empty()) {
        drawTip(tr(STR_KB_HINT_CLEAR_TEXT), y);
      }
    } else {
      const char* altCharTip;
      if (inputType == InputType::Url) {
        altCharTip = tr(STR_KB_HINT_SECONDARY_CHAR);
      } else if (shifted) {
        altCharTip = tr(STR_KB_HINT_LOWER_SECONDARY);
      } else {
        altCharTip = tr(STR_KB_HINT_UPPER_SECONDARY);
      }
      drawTip(altCharTip, y);
      y += tipsLh;
      if (inputType == InputType::Url) {
        drawTip(tr(STR_KB_HINT_URL_SNIPPETS), y);
        y += tipsLh;
      }
      if (!text.empty()) {
        drawTip(tr(STR_KB_HINT_CLEAR_TEXT), y);
      }
    }
  }

  // The FreeInkUI keyboard draws the keys and registers their hit rects into
  // `interactions`; loop() (the main task) routes touch snapshots against
  // that table via TouchHoldRouter, which reads the published generation
  // (routePublished()/publishedData()) — beginPublishCycle() here makes this
  // render build into the OTHER generation, so loop() never sees a
  // half-rebuilt table no matter when it runs relative to this.
  interactions.beginPublishCycle();
  fui::GfxRendererTarget target(renderer);
  target.setFont(fui::GfxRendererTarget::FONT_SMALL, SMALL_FONT_ID);
  target.setFont(fui::GfxRendererTarget::FONT_BODY, UI_12_FONT_ID);
  const fui::DeviceContext device = target.deviceContext();
  const fui::InputSnapshot noInput{};
  fui::Frame<56> frame(target, device, noInput, interactions);

  fui::KeyboardProps props;
  const fui::KeyboardLayout& layout = currentLayout();
  props.layout = &layout;
  props.keyAction = ACTION_KEY;  // one action id; loop() dispatches on key value
  props.okLabel = tr(STR_OK_BUTTON);
  // Match the label to the layer the mode key leads back from: the symbols
  // layer and the URL snippet panel both label it "abc" in the static tables.
  props.modeLabel =
      (symbols || (inputType == InputType::Url && urlPanel)) ? tr(STR_KEY_MODE_ABC) : tr(STR_KEY_MODE_SYMBOLS);
  props.inputMask = static_cast<uint16_t>(fui::InputTouch | fui::InputLongPress);
  props.selectedIndex = (cursorMode || mappedInput.hasTouch()) ? -1 : static_cast<int16_t>(selectedLogicalIndex());
  // The 12-column Arabic rows need the smaller font for wide isolated letters.
  props.labelText.font = layoutId == fui::KeyboardLayoutId::ArabicAr && !symbols ? fui::GfxRendererTarget::FONT_SMALL
                                                                                 : fui::GfxRendererTarget::FONT_BODY;
  props.altText.font = fui::GfxRendererTarget::FONT_SMALL;
  props.gap = props.rowGap = static_cast<int16_t>(keyboardGap(metrics));
  if (urlPanel) props.uniformKeyWidth = false;  // Shortcut rows stretch independently.
  if (!mappedInput.hasTouch()) props.background = fui::Paint::none();
  frame.target().fill(kbRect, props.background);
  const int bottomEdge =
      mappedInput.hasTouch() ? renderer.getScreenHeight() : renderer.getScreenHeight() - metrics.buttonHintsHeight;
  props.bottomHitOverflow = static_cast<int16_t>(std::max(0, bottomEdge - keysRect.bottom()));
  fui::keyboard(frame, keysRect, props);
  interactions.publish();
  interactionsReady = true;

  const auto labels = mappedInput.mapLabels(text.empty() ? tr(STR_BACK) : "Del", "Type/Hold:OK", tr(STR_DIR_LEFT),
                                            tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  GUI.drawSideButtonHints(renderer, ">", "<");

  fui::Rect curSelKeyRect{};
  if (!cursorMode && !mappedInput.hasTouch()) {
    if (const auto* k = selectedKey()) {
      const size_t n = interactions.publishedCount();
      const auto* data = interactions.publishedData();
      for (size_t i = 0; i < n; ++i) {
        if (data[i].action == ACTION_KEY && data[i].value == k->value) {
          curSelKeyRect = data[i].rect;
          break;
        }
      }
    }
  }

  const size_t textHash = std::hash<std::string>{}(text);
  const bool sameLayer = shifted == lastRenderedShifted && symbols == lastRenderedSymbols &&
                         urlPanel == lastRenderedUrlPanel && layoutId == lastRenderedLayoutId;
  const bool sameKeyRect = curSelKeyRect.x == lastSelectedKeyRect.x && curSelKeyRect.y == lastSelectedKeyRect.y &&
                           curSelKeyRect.width == lastSelectedKeyRect.width &&
                           curSelKeyRect.height == lastSelectedKeyRect.height;
  const bool kbOnlyMove = firstRenderDone && !hintVisible && !cursorMode && !lastRenderedCursorMode && sameLayer &&
                          textHash == lastRenderedTextHash && cursorPos == lastRenderedCursorPos;
  const bool textOnlyChange = firstRenderDone && !hintVisible && sameLayer && cursorMode == lastRenderedCursorMode &&
                              text.empty() == lastRenderedTextEmpty && sameKeyRect &&
                              (textHash != lastRenderedTextHash || cursorPos != lastRenderedCursorPos);
  if (kbOnlyMove) {
    if (!lastSelectedKeyRect.empty() && !curSelKeyRect.empty()) {
      const int ux = std::max(0, std::min<int>(lastSelectedKeyRect.x, curSelKeyRect.x) - 4);
      const int uy = std::max(0, std::min<int>(lastSelectedKeyRect.y, curSelKeyRect.y) - 4);
      const int ur =
          std::min(renderer.getScreenWidth(), std::max<int>(lastSelectedKeyRect.right(), curSelKeyRect.right()) + 4);
      const int ub =
          std::min(renderer.getScreenHeight(), std::max<int>(lastSelectedKeyRect.bottom(), curSelKeyRect.bottom()) + 4);
      renderer.displayWindowAsync(ux, uy, std::max(0, ur - ux), std::max(0, ub - uy));
    } else {
      renderer.displayWindowAsync(0, kbRect.y, renderer.getScreenWidth(),
                                  std::max(0, renderer.getScreenHeight() - kbRect.y));
    }
  } else if (textOnlyChange) {
    const int inputWinH = std::min(renderer.getScreenHeight(), underlineBottom + 4);
    renderer.displayWindowAsync(0, 0, renderer.getScreenWidth(), std::max(0, inputWinH));
  } else {
    renderer.displayBufferAsyncSynced();
  }
  firstRenderDone = true;
  lastRenderedTextHash = textHash;
  lastRenderedCursorPos = cursorPos;
  lastRenderedCursorMode = cursorMode;
  lastRenderedTextEmpty = text.empty();
  lastRenderedShifted = shifted;
  lastRenderedSymbols = symbols;
  lastRenderedUrlPanel = urlPanel;
  lastRenderedLayoutId = layoutId;
  lastSelectedKeyRect = curSelKeyRect;
}

void KeyboardEntryActivity::onComplete(std::string text) {
  setResult(KeyboardResult{std::move(text)});
  finish();
}

void KeyboardEntryActivity::onCancel() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}
