#pragma once

#include <cstdint>

namespace freeink {

enum class UiWaveformMode : uint8_t {
  CustomSimple = 0,  // Pure transition-only LUT (L0=0, L3=0)
  VendorMetalio = 1, // Vendor kEpdLutPartial shape (drive + 1f W&B tail + 1f B sharpen)
  VendorBoox = 2,    // Vendor DEPG0397 fast shape (drive + 1f B sharpen)
  FactoryOtp = 3,    // Built-in panel OTP DU (0x1C)
};

struct UiLutParams {
  UiWaveformMode mode = UiWaveformMode::VendorMetalio;
  uint8_t frByte = 0x55;      // SSD1677 FR register byte
  uint8_t frames = 14;        // Main drive frames (1..30)
  uint8_t kickFrames = 0;     // Pre-drive opposite-polarity kick frames (0..2, CustomSimple only)
  uint8_t vsh1 = 0x48;        // Positive source rail (+16.5V, 0x32..0x4B)
  uint8_t vsl = 0x38;         // Negative source rail (-16.5V, 0x26..0x3A)
  uint8_t vcom = 0x30;        // VCOM (stock 0x30 = -1.2V, 0x14..0x50)
};

UiLutParams getTtcUiLutParams();
void setTtcUiLutParams(const UiLutParams& params);
void resetTtcUiLutParams();

}  // namespace freeink

