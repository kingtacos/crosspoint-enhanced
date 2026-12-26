#ifdef FREEINK_SSD1677_CONFIG
#include "UiLutTunerActivity.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <I18n.h>
#include <TtcSsd1677Config.h>
#include <driver/Ssd1677Driver.h>

#include <cstdio>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {
enum RowIndex {
  ROW_MODE = 0,
  ROW_FR,
  ROW_FRAMES,
  ROW_KICK,
  ROW_VOLTAGE,
  ROW_VCOM,
  ROW_SENSE,
  ROW_TEST,
  ROW_CLEAN,
  ROW_RESET,
  ROW_TIMING,
};

constexpr const char* kRowLabels[UiLutTunerActivity::ITEM_COUNT] = {
    "UI Waveform",  "Frame Rate (FR)", "Drive Frames",  "Kick Frames",
    "Drive Voltage", "VCOM",           "Auto-VCOM/Temp", "Ghosting Test",
    "Clean Screen", "Reset Defaults",  "Last Glass Time",
};

constexpr uint8_t kFrPresets[] = {0x00, 0x18, 0x22, 0x33, 0x44, 0x55, 0x66, 0x88, 0xAA, 0xCC, 0xFF};
constexpr const char* kFrNames[] = {
    "0x00 (Slowest)", "0x18 (Default)", "0x22", "0x33", "0x44", "0x55",
    "0x66",           "0x88",           "0xAA", "0xCC", "0xFF (Max Hz)",
};
constexpr int kFrCount = static_cast<int>(sizeof(kFrPresets) / sizeof(kFrPresets[0]));

struct VoltagePreset {
  uint8_t vsh1;
  uint8_t vsl;
  const char* label;
};

constexpr VoltagePreset kVoltagePresets[] = {
    {0x32, 0x26, "-3 (12.0V)"},
    {0x37, 0x2A, "-2 (13.0V)"},
    {0x3C, 0x2E, "-1 (14.0V)"},
    {0x41, 0x32, "Stock (15.0V)"},
    {0x43, 0x34, "+1 (15.5V)"},
    {0x46, 0x36, "+2 (16.0V)"},
    {0x48, 0x38, "+3 (16.5V)"},
    {0x4B, 0x3A, "+4 (17.0V)"},
};
constexpr int kVoltageCount = static_cast<int>(sizeof(kVoltagePresets) / sizeof(kVoltagePresets[0]));

int findFrIndex(uint8_t fr) {
  for (int i = 0; i < kFrCount; ++i) {
    if (kFrPresets[i] == fr) return i;
  }
  return 0;
}

int findVoltageIndex(uint8_t vsh1, uint8_t vsl) {
  for (int i = 0; i < kVoltageCount; ++i) {
    if (kVoltagePresets[i].vsh1 == vsh1 && kVoltagePresets[i].vsl == vsl) return i;
  }
  return 0;
}
}  // namespace

UiLutTunerActivity::UiLutTunerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("UiLutTuner", renderer, mappedInput) {}

void UiLutTunerActivity::onEnter() {
  UiListActivity::onEnter();
  for (int i = 0; i < ITEM_COUNT; ++i) {
    rowItems_[i].label = kRowLabels[i];
    rowItems_[i].actionValue = static_cast<int16_t>(i);
    rowItems_[i].value = rowValueBufs_[i];
  }
}

bool UiLutTunerActivity::handleCustomInput() {
  if (showingTestScreen_) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back) ||
        mappedInput.wasPressed(MappedInputManager::Button::Confirm) ||
        mappedInput.wasPressed(MappedInputManager::Button::Left) ||
        mappedInput.wasPressed(MappedInputManager::Button::Right) ||
        mappedInput.wasPressed(MappedInputManager::Button::Up) ||
        mappedInput.wasPressed(MappedInputManager::Button::Down)) {
      showingTestScreen_ = false;
      mappedInput.suppressHeldReleases();
      requestUpdate();
    }
    return true;
  }
  if (mappedInput.wasPressed(MappedInputManager::Button::Left)) {
    adjustRow(nav.selected, -1);
    return true;
  }
  if (mappedInput.wasPressed(MappedInputManager::Button::Right)) {
    adjustRow(nav.selected, +1);
    return true;
  }
  return false;
}

void UiLutTunerActivity::navigateButtons() {
  if (mappedInput.wasPressed(MappedInputManager::Button::Up)) {
    moveSelectionTo(ButtonNavigator::previousIndex(nav.selected, ITEM_COUNT));
  } else if (mappedInput.wasPressed(MappedInputManager::Button::Down)) {
    moveSelectionTo(ButtonNavigator::nextIndex(nav.selected, ITEM_COUNT));
  }
}

void UiLutTunerActivity::drawFooter() {
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), "-", "+");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void UiLutTunerActivity::activateIndex(const int index) {
  nav.selected = index;
  app.clearTapFlash();
  adjustRow(index, +1);
}

void UiLutTunerActivity::runGhostingTest() {
  RenderLock lock(*this);
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();

  // 1. Clean pure-white baseline via HALF_REFRESH.
  renderer.clearScreen(0xFF);
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);

  // 2. Paint a high-contrast black checkerboard + solid bar using the live fast LUT.
  const int cell = 72;
  const int startX = (w - cell * 5) / 2;
  const int startY = 120;
  for (int r = 0; r < 5; ++r) {
    for (int c = 0; c < 5; ++c) {
      if ((r + c) % 2 == 0) {
        renderer.fillRect(startX + c * cell, startY + r * cell, cell, cell, true);
      }
    }
  }
  renderer.fillRect(startX, startY + cell * 5 + 32, cell * 5, 56, true);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  const unsigned long blackMs = static_cast<unsigned long>(freeink::lastSsd1677FastRefreshMs());

  // 3. Immediately erase back to pure white using the live fast LUT so any
  //    residual ghosting stands out sharply against the white field.
  renderer.clearScreen(0xFF);
  const auto p = freeink::getTtcUiLutParams();
  char info[96];
  static constexpr const char* kModeShort[] = {"LUT", "MTL", "BOX", "OTP"};
  const uint8_t mIdx = static_cast<uint8_t>(p.mode) < 4 ? static_cast<uint8_t>(p.mode) : 0;
  std::snprintf(info, sizeof(info), "%s FR=%02X F=%u K=%u V=%02X/%02X VC=%02X",
                kModeShort[mIdx], p.frByte, static_cast<unsigned>(p.frames),
                static_cast<unsigned>(p.kickFrames), p.vsh1, p.vsl, p.vcom);
  renderer.drawText(UI_12_FONT_ID, 20, 24, info, true);
  renderer.drawText(UI_12_FONT_ID, 20, h - 44, "Press any button to return", true);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  const unsigned long whiteMs = static_cast<unsigned long>(freeink::lastSsd1677FastRefreshMs());

  // Show measured timing of both W->B and B->W passes on line 2.
  char timing[64];
  std::snprintf(timing, sizeof(timing), "W->B: %lu ms   B->W: %lu ms", blackMs, whiteMs);
  renderer.drawText(UI_12_FONT_ID, 20, 56, timing, true);
  renderer.displayWindow(0, 52, w, 36);

  showingTestScreen_ = true;
}

void UiLutTunerActivity::runVcomSense() {
  {
    RenderLock lock(*this);
    renderer.waitRefreshComplete();
    lastDiag_ = freeink::readSsd1677Diagnostics(/*runAutoVcom=*/true);
    if (lastDiag_.valid && lastDiag_.sensedVcom >= 0x14 && lastDiag_.sensedVcom <= 0x50) {
      auto p = freeink::getTtcUiLutParams();
      p.vcom = lastDiag_.sensedVcom;
      freeink::setTtcUiLutParams(p);
    }
  }
  requestUpdate();
}

void UiLutTunerActivity::adjustRow(const int index, const int delta) {
  if (index == ROW_SENSE) {
    runVcomSense();
    return;
  }
  if (index == ROW_TEST) {
    runGhostingTest();
    return;
  }
  if (index == ROW_CLEAN) {
    RenderLock lock(*this);
    renderer.displayBuffer(HalDisplay::FULL_REFRESH);
    requestUpdate();
    return;
  }
  if (index == ROW_RESET) {
    {
      RenderLock lock(*this);
      renderer.waitRefreshComplete();
      freeink::resetTtcUiLutParams();
    }
    requestUpdate();
    return;
  }
  if (index == ROW_TIMING) {
    requestUpdate();
    return;
  }

  auto p = freeink::getTtcUiLutParams();
  switch (index) {
    case ROW_MODE: {
      const int next = (static_cast<int>(p.mode) + delta + 4) % 4;
      p.mode = static_cast<freeink::UiWaveformMode>(next);
      // Pre-seed sensible FR & frames when switching into a preset so it works immediately.
      if (p.mode == freeink::UiWaveformMode::VendorMetalio) {
        p.frByte = 0x55;
        p.frames = 14;
      } else if (p.mode == freeink::UiWaveformMode::VendorBoox) {
        p.frByte = 0x22;
        p.frames = 17;
      } else if (p.mode == freeink::UiWaveformMode::CustomSimple) {
        p.frByte = 0x18;
        p.frames = 4;
      }
      break;
    }
    case ROW_FR: {
      const int idx = (findFrIndex(p.frByte) + delta + kFrCount) % kFrCount;
      p.frByte = kFrPresets[idx];
      break;
    }
    case ROW_FRAMES: {
      int next = static_cast<int>(p.frames) + delta;
      if (next < 1) next = 30;
      if (next > 30) next = 1;
      p.frames = static_cast<uint8_t>(next);
      break;
    }
    case ROW_KICK: {
      int next = static_cast<int>(p.kickFrames) + delta;
      if (next < 0) next = 2;
      if (next > 2) next = 0;
      p.kickFrames = static_cast<uint8_t>(next);
      break;
    }
    case ROW_VOLTAGE: {
      const int idx = (findVoltageIndex(p.vsh1, p.vsl) + delta + kVoltageCount) % kVoltageCount;
      p.vsh1 = kVoltagePresets[idx].vsh1;
      p.vsl = kVoltagePresets[idx].vsl;
      break;
    }
    case ROW_VCOM: {
      int next = static_cast<int>(p.vcom) + delta * 2;
      if (next < 0x14) next = 0x50;
      if (next > 0x50) next = 0x14;
      p.vcom = static_cast<uint8_t>(next);
      break;
    }
    default:
      return;
  }

  {
    RenderLock lock(*this);
    renderer.waitRefreshComplete();
    freeink::setTtcUiLutParams(p);
  }
  // Full redraw so both the changed row and the "Last Glass Time" row update cleanly.
  requestUpdate();
}

void UiLutTunerActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                static_cast<int16_t>(metrics.buttonHintsHeight), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  const auto p = freeink::getTtcUiLutParams();
  static constexpr const char* kModeNames[] = {"Custom Simple", "Vendor Metalio", "Vendor BOOX", "Factory OTP"};
  const uint8_t modeIdx = static_cast<uint8_t>(p.mode) < 4 ? static_cast<uint8_t>(p.mode) : 0;
  std::snprintf(rowValueBufs_[ROW_MODE], sizeof(rowValueBufs_[ROW_MODE]), "%s", kModeNames[modeIdx]);
  std::snprintf(rowValueBufs_[ROW_FR], sizeof(rowValueBufs_[ROW_FR]), "%s", kFrNames[findFrIndex(p.frByte)]);
  std::snprintf(rowValueBufs_[ROW_FRAMES], sizeof(rowValueBufs_[ROW_FRAMES]), "%u", static_cast<unsigned>(p.frames));
  if (p.kickFrames == 0) {
    std::snprintf(rowValueBufs_[ROW_KICK], sizeof(rowValueBufs_[ROW_KICK]), "Off");
  } else {
    std::snprintf(rowValueBufs_[ROW_KICK], sizeof(rowValueBufs_[ROW_KICK]), "%u frame%s",
                  static_cast<unsigned>(p.kickFrames), p.kickFrames == 1 ? "" : "s");
  }
  std::snprintf(rowValueBufs_[ROW_VOLTAGE], sizeof(rowValueBufs_[ROW_VOLTAGE]), "%s",
                kVoltagePresets[findVoltageIndex(p.vsh1, p.vsl)].label);
  const int vcomMv = static_cast<int>(p.vcom) * 25;
  std::snprintf(rowValueBufs_[ROW_VCOM], sizeof(rowValueBufs_[ROW_VCOM]), "0x%02X (-%d.%02dV)",
                static_cast<unsigned>(p.vcom), vcomMv / 1000, (vcomMv % 1000) / 10);
  if (lastDiag_.valid) {
    std::snprintf(rowValueBufs_[ROW_SENSE], sizeof(rowValueBufs_[ROW_SENSE]), "%dC OTP:%02X S:%02X",
                  static_cast<int>(lastDiag_.tempC), static_cast<unsigned>(lastDiag_.otpVcom),
                  static_cast<unsigned>(lastDiag_.sensedVcom));
  } else {
    std::snprintf(rowValueBufs_[ROW_SENSE], sizeof(rowValueBufs_[ROW_SENSE]), "Run (~3s)");
  }
  std::snprintf(rowValueBufs_[ROW_TEST], sizeof(rowValueBufs_[ROW_TEST]), "Run Test");
  std::snprintf(rowValueBufs_[ROW_CLEAN], sizeof(rowValueBufs_[ROW_CLEAN]), "Run FULL");
  std::snprintf(rowValueBufs_[ROW_RESET], sizeof(rowValueBufs_[ROW_RESET]), "MTL 55/14f");
  std::snprintf(rowValueBufs_[ROW_TIMING], sizeof(rowValueBufs_[ROW_TIMING]), "%lu ms",
                static_cast<unsigned long>(freeink::lastSsd1677FastRefreshMs()));

  fui::ListProps props;
  props.items = rowItems_;
  props.count = ITEM_COUNT;
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  props.valueInset = 8;
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 2;
  syncListViewport(screen, props);
  screen.list(props);
}
#endif
