#ifdef FREEINK_SSD1677_CONFIG
#include <BoardConfig.h>
#include <driver/Ssd1677Driver.h>

namespace freeink {

const Ssd1677Config& ttcSsd1677Config() {
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::XteinkX4) return ssd1677DefaultConfig();

  static const Ssd1677Config tuned = [] {
    auto config = ssd1677DefaultConfig();
    // Match the TTC board's neutral border on the SSD1677 panel.
    // X4 uses borderWaveformInit on normal B/W refreshes (seqOverrides are 0).
    config.borderWaveformInit = 0x80;
    config.borderWaveformFull = 0x80;
    config.borderWaveformFast = 0x80;
    config.borderWaveformHalf = 0x80;
    config.borderWaveformGray = 0x80;
    return config;
  }();
  return tuned;
}

}  // namespace freeink
#endif
