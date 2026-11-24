#include "GameBoyActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstring>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

#define ENABLE_SOUND 0
#define ENABLE_LCD 1
#include "../../../lib/PeanutGB/peanut_gb.h"

namespace {
constexpr uint32_t EINK_REFRESH_INTERVAL_MS = 220;
constexpr uint32_t HOLD_START_SELECT_MS = 380;
constexpr int FRAMES_PER_TICK = 4;

// 2x2 Bayer threshold matrix for crisp 4-shade Game Boy dithering on 1-bit e-ink.
// GB shades: 0 = white, 1 = light gray, 2 = dark gray, 3 = black.
inline bool gbShadeToBlack(const uint8_t shade, const int x, const int y) {
  static constexpr uint8_t BAYER[4] = {0, 2, 3, 1};
  const uint8_t t = BAYER[((y & 1) << 1) | (x & 1)];
  if (shade >= 3) return true;
  if (shade == 2) return t < 3;  // 75% black
  if (shade == 1) return t < 1;  // 25% black
  return false;
}
}  // namespace

GameBoyActivity::GameBoyActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string romPath)
    : Activity("GameBoy", renderer, mappedInput), romPath(std::move(romPath)) {
  const size_t dot = this->romPath.rfind('.');
  savePath = (dot != std::string::npos ? this->romPath.substr(0, dot) : this->romPath) + ".sav";
}

GameBoyActivity::~GameBoyActivity() { releaseResources(); }

void GameBoyActivity::releaseResources() {
  flushSaveFile();
  if (romFile.isOpen()) romFile.close();
  gb.reset();
  romCacheData.reset();
  cartRam.reset();
  lcdBuf.reset();
  cartRamSize = 0;
  running = false;
}

uint8_t GameBoyActivity::romReadCb(gb_s* g, const uint_fast32_t addr) {
  return static_cast<GameBoyActivity*>(g->direct.priv)->readRomByte(addr);
}

uint8_t GameBoyActivity::cartRamReadCb(gb_s* g, const uint_fast32_t addr) {
  return static_cast<GameBoyActivity*>(g->direct.priv)->readCartRam(addr);
}

void GameBoyActivity::cartRamWriteCb(gb_s* g, const uint_fast32_t addr, const uint8_t val) {
  static_cast<GameBoyActivity*>(g->direct.priv)->writeCartRam(addr, val);
}

void GameBoyActivity::lcdDrawLineCb(gb_s* g, const uint8_t* pixels, const uint_fast8_t line) {
  static_cast<GameBoyActivity*>(g->direct.priv)->drawLcdLine(pixels, line);
}

uint8_t GameBoyActivity::readRomByte(const uint_fast32_t addr) {
  if (addr >= romSize) return 0xFF;
  const uint32_t chunkIdx = static_cast<uint32_t>(addr >> CACHE_CHUNK_SHIFT);
  const uint32_t offset = static_cast<uint32_t>(addr & (CACHE_CHUNK_SIZE - 1));

  // Check LRU cache slots
  int victim = 0;
  uint32_t oldest = 0xFFFFFFFFu;
  for (int i = 0; i < CACHE_SLOTS; ++i) {
    if (cacheSlots[i].chunkIdx == chunkIdx) {
      cacheSlots[i].lru = ++cacheTick;
      return romCacheData[static_cast<size_t>(i) * CACHE_CHUNK_SIZE + offset];
    }
    // Keep chunk 0 (ROM bank 0 start) pinned in slot 0 after first load
    if (i > 0 && cacheSlots[i].lru < oldest) {
      oldest = cacheSlots[i].lru;
      victim = i;
    }
  }
  if (chunkIdx == 0) victim = 0;

  uint8_t* dst = romCacheData.get() + static_cast<size_t>(victim) * CACHE_CHUNK_SIZE;
  const uint32_t fileOff = chunkIdx << CACHE_CHUNK_SHIFT;
  const uint32_t toRead = std::min<uint32_t>(CACHE_CHUNK_SIZE, romSize - fileOff);
  romFile.seek(fileOff);
  const int got = romFile.read(dst, toRead);
  if (got < static_cast<int>(CACHE_CHUNK_SIZE)) {
    std::memset(dst + std::max(0, got), 0xFF, CACHE_CHUNK_SIZE - std::max(0, got));
  }
  cacheSlots[victim].chunkIdx = chunkIdx;
  cacheSlots[victim].lru = ++cacheTick;
  return dst[offset];
}

uint8_t GameBoyActivity::readCartRam(const uint_fast32_t addr) const {
  if (!cartRam || addr >= cartRamSize) return 0xFF;
  return cartRam[addr];
}

void GameBoyActivity::writeCartRam(const uint_fast32_t addr, const uint8_t val) {
  if (!cartRam || addr >= cartRamSize) return;
  if (cartRam[addr] != val) {
    cartRam[addr] = val;
    cartRamDirty = true;
  }
}

void GameBoyActivity::drawLcdLine(const uint8_t* pixels, const uint_fast8_t line) {
  if (!lcdBuf || line >= GB_H) return;
  uint8_t* row = lcdBuf.get() + static_cast<size_t>(line) * (GB_W / 4);
  for (int x = 0; x < GB_W; x += 4) {
    const uint8_t p0 = pixels[x] & 0x03;
    const uint8_t p1 = pixels[x + 1] & 0x03;
    const uint8_t p2 = pixels[x + 2] & 0x03;
    const uint8_t p3 = pixels[x + 3] & 0x03;
    row[x >> 2] = static_cast<uint8_t>((p0 << 6) | (p1 << 4) | (p2 << 2) | p3);
  }
  if (line == GB_H - 1) {
    frameDirty = true;
  }
}

void GameBoyActivity::loadSaveFile() {
  if (!cartRam || cartRamSize == 0) return;
  HalFile f;
  if (!Storage.openFileForRead("GB", savePath.c_str(), f)) return;
  const size_t n = std::min<size_t>(cartRamSize, f.size());
  if (n > 0) f.read(cartRam.get(), n);
  f.close();
}

void GameBoyActivity::flushSaveFile() {
  if (!cartRam || cartRamSize == 0 || !cartRamDirty) return;
  HalFile f;
  if (!Storage.openFileForWrite("GB", savePath.c_str(), f)) return;
  f.write(cartRam.get(), cartRamSize);
  f.close();
  cartRamDirty = false;
}

void GameBoyActivity::onEnter() {
  Activity::onEnter();
  fullScreenPainted = false;
  frameDirty = false;
  errorMsg.clear();

  if (!Storage.openFileForRead("GB", romPath.c_str(), romFile)) {
    errorMsg = "Could not open ROM file.";
    requestUpdate();
    return;
  }
  romSize = romFile.size();
  if (romSize < 0x8000) {
    errorMsg = "Invalid Game Boy ROM (<32 KB).";
    requestUpdate();
    return;
  }

  gb = makeUniqueNoThrow<gb_s>();
  romCacheData = makeUniqueNoThrow<uint8_t[]>(CACHE_SLOTS * CACHE_CHUNK_SIZE);
  lcdBuf = makeUniqueNoThrow<uint8_t[]>((GB_W * GB_H) / 4);
  if (!gb || !romCacheData || !lcdBuf) {
    releaseResources();
    errorMsg = "Not enough RAM for Game Boy.";
    requestUpdate();
    return;
  }
  std::memset(lcdBuf.get(), 0, (GB_W * GB_H) / 4);
  for (auto& s : cacheSlots) s = {};

  auto errCb = [](gb_s*, const enum gb_error_e, const uint16_t) {};
  const enum gb_init_error_e ret = gb_init(gb.get(), romReadCb, cartRamReadCb, cartRamWriteCb, errCb, this);
  if (ret != GB_INIT_NO_ERROR) {
    releaseResources();
    errorMsg = "Unsupported ROM / MBC type.";
    requestUpdate();
    return;
  }

  size_t ramSz = 0;
  if (gb_get_save_size_s(gb.get(), &ramSz) == 0 && ramSz > 0 && ramSz <= 32768) {
    cartRam = makeUniqueNoThrow<uint8_t[]>(ramSz);
    if (cartRam) {
      cartRamSize = ramSz;
      std::memset(cartRam.get(), 0, cartRamSize);
      loadSaveFile();
    }
  }

  gb_init_lcd(gb.get(), lcdDrawLineCb);
  gb->direct.frame_skip = 1;
  running = true;
  lastRefreshMs = 0;
  requestUpdate();
}

void GameBoyActivity::onExit() {
  releaseResources();
  Activity::onExit();
}

void GameBoyActivity::loop() {
  // Power button cleanly saves SRAM (.sav) and exits back to Browse Files.
  if (mappedInput.wasReleased(MappedInputManager::Button::Power)) {
    finish();
    return;
  }

  if (!running) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      finish();
    }
    return;
  }

  const uint32_t now = millis();
  const bool leftDown = mappedInput.isPressed(MappedInputManager::Button::Left);
  const bool rightDown = mappedInput.isPressed(MappedInputManager::Button::Right);
  const bool upDown = mappedInput.isPressed(MappedInputManager::Button::Up);
  const bool downDown = mappedInput.isPressed(MappedInputManager::Button::Down);
  const bool confirmDown = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  const bool backDown = mappedInput.isPressed(MappedInputManager::Button::Back);

  if (confirmDown) {
    if (confirmPressMs == 0) confirmPressMs = now;
  } else {
    confirmPressMs = 0;
  }
  if (backDown) {
    if (backPressMs == 0) backPressMs = now;
  } else {
    backPressMs = 0;
  }

  const bool startPressed = confirmDown && (now - confirmPressMs >= HOLD_START_SELECT_MS);
  const bool selectPressed = backDown && (now - backPressMs >= HOLD_START_SELECT_MS);

  // Peanut-GB joypad bits: 0 = pressed, 1 = released!
  gb->direct.joypad_bits.left = leftDown ? 0 : 1;
  gb->direct.joypad_bits.right = rightDown ? 0 : 1;
  gb->direct.joypad_bits.up = upDown ? 0 : 1;
  gb->direct.joypad_bits.down = downDown ? 0 : 1;
  gb->direct.joypad_bits.a = (confirmDown && !startPressed) ? 0 : 1;
  gb->direct.joypad_bits.b = (backDown && !selectPressed) ? 0 : 1;
  gb->direct.joypad_bits.start = startPressed ? 0 : 1;
  gb->direct.joypad_bits.select = selectPressed ? 0 : 1;

  for (int i = 0; i < FRAMES_PER_TICK; ++i) {
    gb_run_frame(gb.get());
  }

  if (frameDirty && (now - lastRefreshMs >= EINK_REFRESH_INTERVAL_MS)) {
    lastRefreshMs = now;
    frameDirty = false;
    requestUpdate();
  }
}

void GameBoyActivity::render(RenderLock&&) {
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();

  if (!running) {
    renderer.clearScreen();
    GUI.drawHeader(renderer, Rect{0, 12, sw, 40}, "Game Boy");
    const char* msg = errorMsg.empty() ? "Stopped" : errorMsg.c_str();
    const int mw = renderer.getTextWidth(UI_12_FONT_ID, msg);
    renderer.drawText(UI_12_FONT_ID, std::max(12, (sw - mw) / 2), sh / 2 - 12, msg, true);
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }

  // Pixel-perfect 3x integer scale: 160x144 -> 480x432 (exact X4 screen width!)
  constexpr int SCALE = 3;
  constexpr int OUT_W = GB_W * SCALE;  // 480
  constexpr int OUT_H = GB_H * SCALE;  // 432
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int headerBottom = metrics.topPadding + metrics.headerHeight;
  const int usableH = std::max(OUT_H, sh - headerBottom - metrics.buttonHintsHeight);
  const int x0 = std::max(0, (sw - OUT_W) / 2);
  const int y0 = headerBottom + (usableH - OUT_H) / 2;

  if (!fullScreenPainted) {
    renderer.clearScreen();
    char title[24] = "Game Boy";
    if (gb) {
      char romTitle[17] = {0};
      gb_get_rom_name(gb.get(), romTitle);
      if (romTitle[0] != '\0') snprintf(title, sizeof(title), "GB: %s", romTitle);
    }
    GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, title);
    renderer.drawRect(std::max(0, x0 - 1), y0 - 1, std::min(sw, OUT_W + 2), OUT_H + 2, true);

    const char* exitHint = "Power: Save & Exit";
    const int ew = renderer.getTextWidth(SMALL_FONT_ID, exitHint);
    const int exitY = std::min(y0 + OUT_H + 14, sh - metrics.buttonHintsHeight - 24);
    renderer.drawText(SMALL_FONT_ID, std::max(0, (sw - ew) / 2), exitY, exitHint, true);

    const auto labels = mappedInput.mapLabels("B / Sel", "A / Start", "<", ">");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    GUI.drawSideButtonHints(renderer, "^", "v");
  } else {
    renderer.fillRect(x0, y0, OUT_W, OUT_H, false);
  }

  // Blit 160x144 2bpp LCD into 480x432 with 2x2 Bayer dithering
  if (lcdBuf) {
    for (int gy = 0; gy < GB_H; ++gy) {
      const uint8_t* row = lcdBuf.get() + static_cast<size_t>(gy) * (GB_W / 4);
      const int dyBase = y0 + gy * SCALE;
      for (int gx = 0; gx < GB_W; ++gx) {
        const uint8_t shade = (row[gx >> 2] >> (6 - (gx & 3) * 2)) & 0x03;
        if (shade == 0) continue;  // white (already cleared)
        const int dxBase = x0 + gx * SCALE;
        if (shade >= 3) {
          renderer.fillRect(dxBase, dyBase, SCALE, SCALE, true);
        } else {
          for (int sy = 0; sy < SCALE; ++sy) {
            for (int sx = 0; sx < SCALE; ++sx) {
              if (gbShadeToBlack(shade, dxBase + sx, dyBase + sy)) {
                renderer.drawPixel(dxBase + sx, dyBase + sy, true);
              }
            }
          }
        }
      }
    }
  }

  if (fullScreenPainted) {
    // Hardware partial-window update of ONLY the 480x432 Game Boy screen!
    renderer.displayWindow(0, y0, sw, OUT_H);
  } else {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    fullScreenPainted = true;
  }
}
