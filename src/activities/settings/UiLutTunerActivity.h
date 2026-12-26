#pragma once

#include <driver/Ssd1677Driver.h>

#include <array>

#include "activities/UiListActivity.h"

class UiLutTunerActivity final : public UiListActivity {
 public:
  static constexpr int ITEM_COUNT = 11;

  UiLutTunerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);

  void onEnter() override;

 protected:
  int listCount() const override { return ITEM_COUNT; }
  const char* headerTitle() const override { return "UI Waveform Lab"; }
  bool handleCustomInput() override;
  void navigateButtons() override;
  void drawFooter() override;
  void activateIndex(int index) override;
  void buildScreen(UiScreen& screen) override;
  void afterRenderUi() override { lastRenderedListCount = -1; }

 private:
  void adjustRow(int index, int delta);
  void runGhostingTest();
  void runVcomSense();

  bool showingTestScreen_ = false;
  freeink::Ssd1677Diagnostics lastDiag_{};
  freeink::ui::ListItem rowItems_[ITEM_COUNT]{};
  std::array<char[28], ITEM_COUNT> rowValueBufs_{};
};
