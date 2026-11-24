#ifdef FREEINK_SSD1677_CONFIG
#include <BoardConfig.h>
#include <driver/Ssd1677Driver.h>

namespace freeink {

const Ssd1677Config& ttcSsd1677Config() {
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::XteinkX4) return ssd1677DefaultConfig();

  static const Ssd1677Config tuned = [] {
    auto config = ssd1677DefaultConfig();
    // Neutral VCOM border on every refresh mode (prevents dark edge rings).
    config.borderWaveformInit = 0x80;
    config.borderWaveformFull = 0x80;
    config.borderWaveformFast = 0x80;
    config.borderWaveformHalf = 0x80;
    config.borderWaveformGray = 0x80;
    // Use the panel's factory-calibrated OTP DU waveform (zero noise, zero flicker,
    // zero ghosting) with the 0x1C fast-DU shortcut (~85 ms faster per refresh than
    // stock 0xFC by skipping redundant temperature reload & power cycling).
    config.fastSeqOverride = 0;
    config.fastLut = nullptr;
    config.readerFastLut = nullptr;
    return config;
  }();
  return tuned;
}

}  // namespace freeink
#endif
