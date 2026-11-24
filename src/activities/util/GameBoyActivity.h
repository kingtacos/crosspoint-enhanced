#pragma once

#include <HalStorage.h>

#include <cstdint>
#include <memory>
#include <string>

#include "activities/Activity.h"

struct gb_s;

/**
 * Original Game Boy (DMG) emulator powered by Peanut-GB.
 *
 * Streams .gb ROMs from SD via a 32 KB (8 x 4 KB) LRU chunk cache so even
 * 1-2 MB cartridges (e.g. Pokemon Red/Blue/Yellow) run cleanly on ESP32-C3
 * without PSRAM, with automatic .sav SRAM persistence.
 */
class GameBoyActivity final : public Activity {
 public:
  GameBoyActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string romPath);
  ~GameBoyActivity() override;

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return true; }
  bool skipLoopDelay() override { return true; }

 private:
  static constexpr int GB_W = 160;
  static constexpr int GB_H = 144;
  static constexpr int CACHE_SLOTS = 8;
  static constexpr uint32_t CACHE_CHUNK_SHIFT = 12;  // 4 KB chunks
  static constexpr uint32_t CACHE_CHUNK_SIZE = 1u << CACHE_CHUNK_SHIFT;

  struct CacheSlot {
    uint32_t chunkIdx = 0xFFFFFFFFu;
    uint32_t lru = 0;
  };

  std::string romPath;
  std::string savePath;
  std::string errorMsg;
  HalFile romFile;
  uint32_t romSize = 0;

  std::unique_ptr<gb_s> gb;
  std::unique_ptr<uint8_t[]> romCacheData;  // CACHE_SLOTS * 4 KB = 32 KB
  CacheSlot cacheSlots[CACHE_SLOTS];
  uint32_t cacheTick = 0;

  std::unique_ptr<uint8_t[]> cartRam;
  size_t cartRamSize = 0;
  bool cartRamDirty = false;

  // Packed 2bpp LCD framebuffer (160 * 144 / 4 = 5,760 bytes)
  std::unique_ptr<uint8_t[]> lcdBuf;
  bool running = false;
  bool frameDirty = false;
  bool fullScreenPainted = false;
  uint32_t lastRefreshMs = 0;
  uint32_t confirmPressMs = 0;
  uint32_t backPressMs = 0;

  uint8_t readRomByte(uint_fast32_t addr);
  uint8_t readCartRam(uint_fast32_t addr) const;
  void writeCartRam(uint_fast32_t addr, uint8_t val);
  void drawLcdLine(const uint8_t* pixels, uint_fast8_t line);
  void loadSaveFile();
  void flushSaveFile();
  void releaseResources();

  static uint8_t romReadCb(gb_s* gb, uint_fast32_t addr);
  static uint8_t cartRamReadCb(gb_s* gb, uint_fast32_t addr);
  static void cartRamWriteCb(gb_s* gb, uint_fast32_t addr, uint8_t val);
  static void errorCb(gb_s* gb, int err, uint16_t addr);
  static void lcdDrawLineCb(gb_s* gb, const uint8_t* pixels, uint_fast8_t line);
};
