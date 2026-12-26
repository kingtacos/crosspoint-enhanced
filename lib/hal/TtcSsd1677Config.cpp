#ifdef FREEINK_SSD1677_CONFIG
#include "TtcSsd1677Config.h"

#include <BoardConfig.h>
#include <driver/Ssd1677Driver.h>

#include <algorithm>
#include <cstring>

namespace freeink {

namespace {
// Live RAM UI fast LUT (110 bytes) tuned for Xteink X4.
// Defaults to Vendor Metalio (kEpdLutPartial shape), FR=0x55, 14 main drive
// frames + 1f W&B polish + 1f B sharpen (~207 ms), ±16.5V (0x48/0x38), VCOM 0x30.
unsigned char s_uiFastLut[110] = {
    0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xA8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x54, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x03, 0x0B, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x55, 0x55, 0x55, 0x55, 0x55, 0x17, 0x48, 0xA8, 0x38, 0x30,
};

UiLutParams s_uiParams{};
Ssd1677Config s_tuned{};
bool s_tunedInitialized = false;

void ensureInitialized() {
  if (s_tunedInitialized) return;
  s_tuned = ssd1677DefaultConfig();
  // Neutral VCOM border on every refresh mode (prevents dark edge rings).
  s_tuned.borderWaveformInit = 0x80;
  s_tuned.borderWaveformFull = 0x80;
  s_tuned.borderWaveformFast = 0x80;
  s_tuned.borderWaveformHalf = 0x80;
  s_tuned.borderWaveformGray = 0x80;
  // UI/menus/lists: live tunable fast LUT.
  // Book reading:   pure factory OTP DU waveform with 0x1C fast-DU shortcut.
  s_tuned.fastSeqOverride = 0;
  s_tuned.fastLut = s_uiFastLut;
  s_tuned.readerFastLut = nullptr;
  s_tunedInitialized = true;
}

void rebuildLutLocked() {
  std::memset(s_uiFastLut, 0, sizeof(s_uiFastLut));
  const uint8_t f = s_uiParams.frames;

  if (s_uiParams.mode == UiWaveformMode::VendorMetalio) {
    // Exact lut_fast_metalio (vendor kEpdLutPartial) waveform shape:
    //   p0+p1: main B->W (10) & W->B (01) drive
    //   p2 (1f): finish transitions + 1f B->B black & 1f W->W white polish
    //   p3 (1f): 1f B->B black sharpen so text stays crisp
    const uint8_t p0 = (f > 3) ? 3 : 1;
    const uint8_t p1 = (f > p0) ? static_cast<uint8_t>(f - p0) : 0;
    s_uiFastLut[0] = 0x05;   // L0 (B->B): p2=01 (black), p3=01 (black)
    s_uiFastLut[10] = 0xA8;  // L1 (B->W): p0+p1+p2 = 10 (white)
    s_uiFastLut[20] = 0x54;  // L2 (W->B): p0+p1+p2 = 01 (black)
    s_uiFastLut[30] = 0x08;  // L3 (W->W): p2=10 (white polish)
    s_uiFastLut[50] = p0;
    s_uiFastLut[51] = p1;
    s_uiFastLut[52] = 1;
    s_uiFastLut[53] = 1;
  } else if (s_uiParams.mode == UiWaveformMode::VendorBoox) {
    // Exact lut_picco_depg_fast (BOOX stock fast) waveform shape:
    //   p0 (f): main B->W (10) & W->B (01) drive
    //   p2 (1f): 1f B->B black sharpen
    s_uiFastLut[0] = 0x04;   // L0 (B->B): p2=01 (black sharpen)
    s_uiFastLut[10] = 0x80;  // L1 (B->W): p0=10 (white)
    s_uiFastLut[20] = 0x40;  // L2 (W->B): p0=01 (black)
    s_uiFastLut[50] = f;
    s_uiFastLut[52] = 1;
  } else {
    // CustomSimple: pure transition-only drive (static L0/L3 untouched at 0 V).
    if (s_uiParams.kickFrames > 0) {
      s_uiFastLut[10] = 0x60;  // B->W: p0 black kick, p1 white
      s_uiFastLut[20] = 0x90;  // W->B: p0 white kick, p1 black
      s_uiFastLut[50] = s_uiParams.kickFrames;
      s_uiFastLut[51] = f;
    } else {
      s_uiFastLut[10] = 0x80;  // B->W: p0 white
      s_uiFastLut[20] = 0x40;  // W->B: p0 black
      s_uiFastLut[50] = f;
    }
  }

  for (int i = 100; i <= 104; ++i) {
    s_uiFastLut[i] = s_uiParams.frByte;
  }
  s_uiFastLut[105] = 0x17;  // VGH = 20V (stock X4)
  s_uiFastLut[106] = s_uiParams.vsh1;
  s_uiFastLut[107] = 0xA8;  // VSH2 = +5V (stock X4)
  s_uiFastLut[108] = s_uiParams.vsl;
  s_uiFastLut[109] = s_uiParams.vcom;
  s_tuned.fastLut = (s_uiParams.mode == UiWaveformMode::FactoryOtp) ? nullptr : s_uiFastLut;
}
}  // namespace

const Ssd1677Config& ttcSsd1677Config() {
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::XteinkX4) return ssd1677DefaultConfig();
  ensureInitialized();
  return s_tuned;
}

UiLutParams getTtcUiLutParams() {
  ensureInitialized();
  return s_uiParams;
}

void setTtcUiLutParams(const UiLutParams& params) {
  ensureInitialized();
  UiLutParams clamped = params;
  clamped.frames = std::clamp<uint8_t>(clamped.frames, 1, 30);
  clamped.kickFrames = std::clamp<uint8_t>(clamped.kickFrames, 0, 2);
  clamped.vsh1 = std::clamp<uint8_t>(clamped.vsh1, 0x32, 0x4B);  // +12.0V .. +17.0V
  clamped.vsl = std::clamp<uint8_t>(clamped.vsl, 0x26, 0x3A);    // -12.0V .. -17.0V
  clamped.vcom = std::clamp<uint8_t>(clamped.vcom, 0x14, 0x50);  // -0.5V .. -2.0V
  s_uiParams = clamped;
  rebuildLutLocked();
}

void resetTtcUiLutParams() { setTtcUiLutParams(UiLutParams{}); }

}  // namespace freeink
#endif
