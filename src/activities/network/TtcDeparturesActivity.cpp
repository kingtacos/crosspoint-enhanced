#include "TtcDeparturesActivity.h"

#include <ArduinoJson.h>
#include <HalDisplay.h>
#include <I18n.h>
#include <Preferences.h>
#include <SecureHttpClient.h>
#include <WiFi.h>

#include <algorithm>
#include <charconv>
#include <cstring>

#include "WifiCredentialStore.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/HttpDownloader.h"
#include "network/WifiPowerSaveGuard.h"
#include "util/PluginHttp.h"

namespace {
constexpr unsigned long REFRESH_INTERVAL_MS = 60000;
constexpr unsigned long CONNECT_TIMEOUT_MS = 12000;
constexpr unsigned long FETCH_TIMEOUT_MS = 10000;
constexpr size_t MAX_RESPONSE_BYTES = 24 * 1024;

// NextBus emits an object for one item and an array for multiple items.
void forEachObject(JsonVariantConst value, const auto& visit) {
  if (const auto array = value.as<JsonArrayConst>()) {
    for (const auto object : array) {
      if (object.is<JsonObjectConst>()) visit(object.as<JsonObjectConst>());
    }
  } else if (value.is<JsonObjectConst>()) {
    visit(value.as<JsonObjectConst>());
  }
}

int readMinutes(JsonVariantConst value) {
  if (value.is<int>()) return value.as<int>();
  const char* text = value.as<const char*>();
  if (!text) return -1;
  const char* end = text + strlen(text);
  int minutes = -1;
  const auto result = std::from_chars(text, end, minutes);
  return result.ec == std::errc{} && result.ptr == end ? minutes : -1;
}
}  // namespace

void TtcDeparturesActivity::onEnter() {
  Activity::onEnter();
  RenderLock lock;
  WIFI_STORE.loadFromFile();
  for (auto& times : arrivals) times.fill(-1);

  Preferences prefs;
  if (prefs.begin("ttc", true)) {
    location = prefs.getString("loc", "Toronto TTC").c_str();
    const size_t savedCount = std::min<size_t>(prefs.getUChar("count"), MAX_STOPS);
    for (size_t index = 0; index < savedCount; ++index) {
      const std::string key = "s" + std::to_string(index) + "_";
      Stop stop;
      stop.route = prefs.getString((key + "r").c_str()).c_str();
      stop.tag = prefs.getString((key + "t").c_str()).c_str();
      stop.title = prefs.getString((key + "n").c_str()).c_str();
      stop.direction = prefs.getString((key + "d").c_str()).c_str();
      if (!stop.route.empty() && !stop.tag.empty()) stops[stopCount++] = std::move(stop);
    }
  }
  lock.unlock();
  requestUpdate();
}

void TtcDeparturesActivity::onExit() {
  stopWifi();
  Activity::onExit();
}

void TtcDeparturesActivity::stopWifi() {
  if (!ownsWifi) return;
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  ownsWifi = false;
}

void TtcDeparturesActivity::startRefresh() {
  std::optional<WifiCredential> credentials;
  {
    Preferences prefs;
    if (prefs.begin("ttc", true)) {
      WifiCredential saved{prefs.getString("ssid").c_str(), prefs.getString("pass").c_str()};
      if (!saved.ssid.empty()) credentials = std::move(saved);
    }
  }
  if (!credentials) credentials = WIFI_STORE.findCredential(WIFI_STORE.getLastConnectedSsid());
  if (!credentials) credentials = WIFI_STORE.getCredentialAt(0);

  firstRefresh = false;
  lastRefresh = millis();
  {
    RenderLock lock;
    status = credentials ? Status::Refreshing : Status::WifiError;
  }
  if (!credentials) {
    requestUpdate();
    return;
  }
  if (!hasArrivals) requestUpdateAndWait();
  {
    RenderLock lock;
    ownsWifi = true;
  }
  connectionStarted = millis();
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.begin(credentials->ssid.c_str(), credentials->password.c_str());
}

bool TtcDeparturesActivity::fetchArrivals(std::array<Arrivals, MAX_STOPS>& updated, bool& cancelled) {
  if (ESP.getFreeHeap() < HttpDownloader::MIN_TLS_FREE_HEAP ||
      ESP.getMaxAllocHeap() < HttpDownloader::MIN_TLS_MAX_ALLOC)
    return false;

  std::string url = "https://retro.umoiq.com/service/publicJSONFeed?command=predictionsForMultiStops&a=ttc";
  for (size_t index = 0; index < stopCount; ++index) {
    url += "&stops=" + pluginhttp::urlEncodeQuery(stops[index].route + "|" + stops[index].tag);
  }

  String response;
  {
    WifiPowerSaveGuard powerSave;
    freeink::SecureHttpClient http;
    http.setTimeout(FETCH_TIMEOUT_MS);
    http.setInsecure();
    if (!http.begin(url)) return false;

    const unsigned long started = millis();
    bool oversized = false;
    const int code = http.GET(
        [&](const uint8_t* data, size_t length) {
          if (length > MAX_RESPONSE_BYTES - response.length() ||
              !response.concat(reinterpret_cast<const char*>(data), length)) {
            oversized = true;
            return false;
          }
          return true;
        },
        [&] {
          // Use the same input pump as CrossPoint's catalog transfers.
          mappedInput.update(true);
          cancelled = mappedInput.wasReleased(MappedInputManager::Button::Back) || mappedInput.wasHomeGesture();
          return cancelled || millis() - started >= FETCH_TIMEOUT_MS;
        });
    if (code != 200 || oversized || !http.responseComplete()) return false;
  }

  JsonDocument filter;
  // This subtree can contain mixed arrays and objects. A shape-specific
  // ArduinoJson filter would discard valid single departures.
  filter["predictions"] = true;

  JsonDocument document;
  if (deserializeJson(document, response.c_str(), response.length(), DeserializationOption::Filter(filter)) ||
      document["predictions"].isNull())
    return false;

  for (auto& times : updated) times.fill(-1);
  forEachObject(document["predictions"], [&](JsonObjectConst prediction) {
    const char* route = prediction["routeTag"] | "";
    const char* tag = prediction["stopTag"] | "";
    for (size_t index = 0; index < stopCount; ++index) {
      if (stops[index].route != route || stops[index].tag != tag) continue;
      forEachObject(prediction["direction"], [&](JsonObjectConst direction) {
        forEachObject(direction["prediction"], [&](JsonObjectConst arrival) {
          int minutes = readMinutes(arrival["minutes"]);
          if (minutes < 0) return;
          for (int& slot : updated[index]) {
            if (slot < 0) {
              slot = minutes;
              break;
            }
            if (minutes < slot) std::swap(minutes, slot);
          }
        });
      });
    }
  });
  return true;
}

void TtcDeparturesActivity::loop() {
  using Button = MappedInputManager::Button;
  if (mappedInput.wasReleased(Button::Back)) {
    stopWifi();
    onGoHome(HomeMenuItem::TTC_DEPARTURES);
    return;
  }
  if (stopCount == 0) return;

  if (ownsWifi) {
    const bool connected = WiFi.status() == WL_CONNECTED;
    if (!connected && millis() - connectionStarted < CONNECT_TIMEOUT_MS) return;

    std::array<Arrivals, MAX_STOPS> updated;
    bool cancelled = false;
    const bool fetched = connected && fetchArrivals(updated, cancelled);
    stopWifi();
    if (cancelled) {
      onGoHome(HomeMenuItem::TTC_DEPARTURES);
      return;
    }
    {
      RenderLock lock;
      status = fetched ? Status::Ready : (connected ? Status::FeedError : Status::WifiError);
      if (fetched) {
        arrivals = updated;
        hasArrivals = true;
      }
    }
    requestUpdate();
    return;
  }

  if (firstRefresh || mappedInput.wasReleased(Button::Confirm) || millis() - lastRefresh >= REFRESH_INTERVAL_MS) {
    startRefresh();
    return;
  }

  const size_t pageCount = (stopCount + STOPS_PER_PAGE - 1) / STOPS_PER_PAGE;
  if (pageCount < 2) return;
  if (mappedInput.wasReleased(Button::Left) || mappedInput.wasReleased(Button::Right)) {
    {
      RenderLock lock;
      page = 1 - page;
    }
    requestUpdate();
  }
}

bool TtcDeparturesActivity::handleForcedRefresh() {
  if (!ownsWifi) requestUpdate();
  return true;
}

void TtcDeparturesActivity::render(RenderLock&&) {
  if (ownsWifi) return;

  const Rect content = UITheme::getInstance().getContentArea(renderer);
  constexpr int MARGIN = 20;
  constexpr int HEADER_HEIGHT = 92;
  constexpr int CONTROL_HEIGHT = 41;
  constexpr int ROUTE_WIDTH = 66;
  constexpr int ROUTE_HEIGHT = 39;
  constexpr auto BOLD = EpdFontFamily::BOLD;
  const int left = content.x + MARGIN;
  const int right = content.x + content.width - MARGIN;
  const int screenHeight = renderer.getScreenHeight();
  const int controlsTop = screenHeight - CONTROL_HEIGHT;
  const int countdownWidth = (right - left) / 3;
  const int countdownLeft = right - countdownWidth;
  const int countdownCenter = countdownLeft + countdownWidth / 2;
  const int pageCount = static_cast<int>((stopCount + STOPS_PER_PAGE - 1) / STOPS_PER_PAGE);

  const char* message = nullptr;
  switch (status) {
    case Status::Ready:
      if (stopCount == 0) message = tr(STR_TTC_NO_STOPS);
      break;
    case Status::Refreshing:
      message = tr(STR_TTC_REFRESHING);
      break;
    case Status::WifiError:
      message = tr(STR_TTC_NO_WIFI);
      break;
    case Status::FeedError:
      message = tr(STR_TTC_UNAVAILABLE);
      break;
  }

  renderer.clearScreen();
  renderer.fillRect(0, 0, renderer.getScreenWidth(), HEADER_HEIGHT);
  const auto heading = renderer.truncatedText(NOTOSANS_18_FONT_ID, tr(STR_TTC_DEPARTURES), right - left, BOLD);
  renderer.drawText(NOTOSANS_18_FONT_ID, left, 8, heading.c_str(), false, BOLD);
  const std::string pageLabel = pageCount > 1 ? std::to_string(page + 1) + " / " + std::to_string(pageCount) : "";
  const int pageWidth = renderer.getTextWidth(UI_10_FONT_ID, pageLabel.c_str());
  const int subtitleWidth = right - left - (pageWidth > 0 ? pageWidth + 20 : 0);
  const auto subtitle = renderer.truncatedText(UI_10_FONT_ID, location.c_str(), subtitleWidth);
  renderer.drawText(UI_10_FONT_ID, left, 59, subtitle.c_str(), false);
  renderer.drawText(UI_10_FONT_ID, right - pageWidth, 59, pageLabel.c_str(), false);

  if (hasArrivals) {
    const size_t first = page * STOPS_PER_PAGE;
    const int boardBottom = controlsTop - (message ? 34 : 0);
    const int rowHeight = (boardBottom - HEADER_HEIGHT) / static_cast<int>(STOPS_PER_PAGE);
    const int titleWidth = countdownLeft - left - 12;
    const int titleLineHeight = renderer.getLineHeight(UI_10_FONT_ID);
    int rowTop = HEADER_HEIGHT;
    for (size_t index = first; index < std::min(stopCount, first + STOPS_PER_PAGE); ++index) {
      if (index != first) renderer.drawLine(left, rowTop, right, rowTop);
      const Stop& stop = stops[index];
      const auto route = renderer.truncatedText(NOTOSANS_14_FONT_ID, stop.route.c_str(), ROUTE_WIDTH - 8, BOLD);
      const int routeX = left + (ROUTE_WIDTH - renderer.getTextWidth(NOTOSANS_14_FONT_ID, route.c_str(), BOLD)) / 2;
      const int routeY = rowTop + 12;
      renderer.fillRoundedRect(left, routeY, ROUTE_WIDTH, ROUTE_HEIGHT, 7, Color::Black);
      renderer.drawText(NOTOSANS_14_FONT_ID, routeX, routeY + 4, route.c_str(), false, BOLD);
      const auto direction =
          renderer.truncatedText(UI_10_FONT_ID, stop.direction.c_str(), titleWidth - ROUTE_WIDTH - 12, BOLD);
      renderer.drawText(UI_10_FONT_ID, left + ROUTE_WIDTH + 12, routeY + 9, direction.c_str(), true, BOLD);

      const auto lines = renderer.wrappedText(UI_10_FONT_ID, stop.title.c_str(), titleWidth, 2);
      int lineY = routeY + ROUTE_HEIGHT + 6;
      for (const auto& line : lines) {
        renderer.drawText(UI_10_FONT_ID, left, lineY, line.c_str());
        lineY += titleLineHeight;
      }

      const auto& times = arrivals[index];
      if (times[0] < 0) {
        const auto empty = renderer.wrappedText(UI_10_FONT_ID, tr(STR_TTC_NO_DEPARTURES), countdownWidth, 2);
        int emptyY = rowTop + (rowHeight - static_cast<int>(empty.size()) * titleLineHeight) / 2;
        for (const auto& line : empty) {
          const int x = countdownCenter - renderer.getTextWidth(UI_10_FONT_ID, line.c_str()) / 2;
          renderer.drawText(UI_10_FONT_ID, x, emptyY, line.c_str());
          emptyY += titleLineHeight;
        }
      } else {
        const auto soonest = times[0] == 0 ? std::string(tr(STR_TTC_DUE)) : std::to_string(times[0]);
        const int numberFont = times[0] == 0 ? NOTOSANS_14_FONT_ID : NOTOSANS_18_FONT_ID;
        const auto next = renderer.truncatedText(numberFont, soonest.c_str(), countdownWidth, BOLD);
        const int nextX = countdownCenter - renderer.getTextWidth(numberFont, next.c_str(), BOLD) / 2;
        renderer.drawText(numberFont, nextX, rowTop + 9, next.c_str(), true, BOLD);
        if (times[0] != 0) {
          const char* unit = tr(STR_TTC_MINUTES);
          const int unitX = countdownCenter - renderer.getTextWidth(UI_10_FONT_ID, unit) / 2;
          renderer.drawText(UI_10_FONT_ID, unitX, rowTop + 48, unit);
        }

        std::string later;
        for (size_t i = 1; i < times.size() && times[i] >= 0; ++i) {
          if (!later.empty()) later += " · ";
          later += times[i] == 0 ? std::string(tr(STR_TTC_DUE)) : std::to_string(times[i]);
        }
        if (!later.empty() && (times[1] > 0 || times[2] > 0)) later += " " + std::string(tr(STR_TTC_MINUTES));
        const auto following = renderer.truncatedText(UI_10_FONT_ID, later.c_str(), countdownWidth);
        const int followingX = countdownCenter - renderer.getTextWidth(UI_10_FONT_ID, following.c_str()) / 2;
        renderer.drawText(UI_10_FONT_ID, followingX, rowTop + 82, following.c_str());
      }
      rowTop += rowHeight;
    }
  }

  if (message) {
    const int messageY = hasArrivals ? controlsTop - 30 : (HEADER_HEIGHT + controlsTop) / 2;
    const auto visibleMessage = renderer.truncatedText(UI_10_FONT_ID, message, right - left);
    renderer.drawCenteredText(UI_10_FONT_ID, messageY, visibleMessage.c_str());
  }

  renderer.drawLine(0, controlsTop, renderer.getScreenWidth() - 1, controlsTop);
  const bool paged = hasArrivals && pageCount > 1;
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), stopCount ? tr(STR_TTC_REFRESH) : "",
                                            paged ? tr(STR_DIR_LEFT) : "", paged ? tr(STR_DIR_RIGHT) : "");
  const std::array<const char*, 4> controlNames = {labels.btn1, labels.btn2, labels.btn3, labels.btn4};
  const int controlWidth = (right - left) / static_cast<int>(controlNames.size());
  for (size_t i = 0; i < controlNames.size(); ++i) {
    const auto label = renderer.truncatedText(UI_10_FONT_ID, controlNames[i], controlWidth - 10);
    const int x = left + static_cast<int>(i) * controlWidth +
                  (controlWidth - renderer.getTextWidth(UI_10_FONT_ID, label.c_str())) / 2;
    renderer.drawText(UI_10_FONT_ID, x, controlsTop + 10, label.c_str());
  }

  constexpr unsigned int CLEAN_REFRESH_INTERVAL = 20;
  const bool clean = refreshCount++ % CLEAN_REFRESH_INTERVAL == 0;
  renderer.displayBuffer(clean ? HalDisplay::FULL_REFRESH : HalDisplay::FAST_REFRESH);
}
