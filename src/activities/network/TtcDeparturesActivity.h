#pragma once

#include <array>
#include <atomic>
#include <string>

#include "activities/Activity.h"

class TtcDeparturesActivity final : public Activity {
 public:
  TtcDeparturesActivity(GfxRenderer& renderer, MappedInputManager& input)
      : Activity("TtcDepartures", renderer, input) {}

  void onEnter() override;
  void onExit() override;
  void prepareForSleep() override { stopWifi(); }
  void loop() override;
  void render(RenderLock&&) override;
  bool handleForcedRefresh() override;
  bool preventAutoSleep() override { return stopCount != 0; }

 private:
  static constexpr size_t MAX_STOPS = 8;
  static constexpr size_t STOPS_PER_PAGE = 5;
  static constexpr size_t ARRIVALS_PER_STOP = 3;
  using Arrivals = std::array<int, ARRIVALS_PER_STOP>;

  struct Stop {
    std::string route;
    std::string tag;
    std::string title;
    std::string direction;
  };

  enum class Status { Ready, Refreshing, WifiError, FeedError };

  void startRefresh();
  void stopWifi();
  bool fetchArrivals(std::array<Arrivals, MAX_STOPS>& updated, bool& cancelled);

  std::array<Stop, MAX_STOPS> stops;
  std::array<Arrivals, MAX_STOPS> arrivals;
  std::string location;
  size_t stopCount = 0;
  size_t page = 0;
  Status status = Status::Ready;
  std::atomic_bool ownsWifi{false};
  bool firstRefresh = true;
  bool hasArrivals = false;
  unsigned int refreshCount = 0;
  unsigned long lastRefresh = 0;
  unsigned long connectionStarted = 0;
};
