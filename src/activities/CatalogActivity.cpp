#include "CatalogActivity.h"

#include <Arduino.h>
#include <FontCacheManager.h>
#include <FreeInkUIIcon.h>
#include <Logging.h>
#include <Memory.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_wifi.h>

#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/CatalogScreens.h"
#include "components/icons/search32.h"
#include "network/WifiFastConnect.h"

void CatalogActivity::onEnter() {
  UiListActivity::onEnter();
  app.on(ACTION_SEARCH, &CatalogActivity::onSearchEvent, this);
  app.on(ACTION_CANCEL, &CatalogActivity::onCancelEvent, this);
}

bool CatalogActivity::teardownWifiWithoutReboot() {
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);
    esp_wifi_deinit();
    delay(20);
  }
  const uint32_t freeHeap = ESP.getFreeHeap();
  const uint32_t maxBlock = ESP.getMaxAllocHeap();
  LOG_INF("CAT", "Post-WiFi heap: free=%u max=%u", static_cast<unsigned>(freeHeap), static_cast<unsigned>(maxBlock));
  return freeHeap >= 110000 && maxBlock >= 55000;
}

void CatalogActivity::onExit() {
  Activity::onExit();
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    if (!teardownWifiWithoutReboot()) {
      silentRestart();
    }
  }
}

bool CatalogActivity::wifiConnected() {
  return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0);
}

bool CatalogActivity::startSavedWifiAsync() {
  if (wifiConnected()) return true;
  WIFI_STORE.loadFromFile();
  std::optional<WifiCredential> creds = WIFI_STORE.findCredential(WIFI_STORE.getLastConnectedSsid());
  if (!creds) creds = WIFI_STORE.getCredentialAt(0);
  if (!creds) {
    Preferences prefs;
    if (prefs.begin("ttc", true)) {
      WifiCredential saved{prefs.getString("ssid").c_str(), prefs.getString("pass").c_str()};
      if (!saved.ssid.empty()) creds = std::move(saved);
    }
  }
  if (!creds || creds->ssid.empty()) return false;

  if (WiFi.getMode() != WIFI_STA) {
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
  }
  if (WiFi.status() != WL_CONNECTED) {
    wifi_fast::begin(creds->ssid.c_str(), creds->password.c_str());
  }
  return true;
}

bool CatalogActivity::waitForSavedWifi(const unsigned long timeoutMs) {
  if (wifiConnected()) {
    wifi_fast::saveCurrent();
    return true;
  }
  if (!startSavedWifiAsync()) return false;
  const unsigned long start = millis();
  bool retriedFullScan = false;
  while (millis() - start < timeoutMs) {
    if (wifiConnected()) {
      wifi_fast::saveCurrent();
      return true;
    }
    const wl_status_t st = WiFi.status();
    const bool fastTimedOut = !retriedFullScan && (millis() - start >= 2500);
    if (st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL || fastTimedOut) {
      if (!retriedFullScan) {
        // Cached channel/BSSID may be stale (AP moved channels): clear and fall
        // back to a normal scan with the saved credentials.
        retriedFullScan = true;
        wifi_fast::clear();
        WiFi.disconnect(false);
        startSavedWifiAsync();
        continue;
      }
      return false;
    }
    mappedInput.update(true);
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) || mappedInput.wasHomeGesture()) {
      return false;
    }
    delay(25);
  }
  if (wifiConnected()) {
    wifi_fast::saveCurrent();
    return true;
  }
  return false;
}

void CatalogActivity::fail(const StrId message) {
  state = State::ERROR;
  errorMessage = I18N.get(message);
  requestUpdate();
}

void CatalogActivity::beginLoading() {
  state = State::LOADING;
  statusMessage = tr(STR_LOADING);
  requestUpdate(true);
}

void CatalogActivity::checkAndConnectWifi() {
  if (wifiConnected()) {
    startBrowse();
    return;
  }
  if (startSavedWifiAsync()) {
    state = State::LOADING;
    statusMessage = tr(STR_CONNECTING);
    requestUpdate(true);
    if (waitForSavedWifi(7000)) {
      startBrowse();
      return;
    }
  }
  launchWifiSelection();
}

void CatalogActivity::launchWifiSelection() {
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    LOG_ERR("CAT", "OOM: Wi-Fi selection");
    fail(StrId::STR_MEMORY_ERROR);
    return;
  }
  state = State::WIFI_SELECTION;
  requestUpdate();
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    if (result.isCancelled)
      wifiSelectionCancelled();
    else
      startBrowse();
  });
}

void CatalogActivity::wifiSelectionCancelled() { fail(StrId::STR_WIFI_CONN_FAILED); }

void CatalogActivity::launchSearch() {
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_SEARCH), searchPrefill());
  if (!keyboard) {
    LOG_ERR("CAT", "OOM: search keyboard");
    fail(StrId::STR_MEMORY_ERROR);
    return;
  }
  state = State::SEARCH_INPUT;
  requestUpdate();
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    state = State::BROWSING;
    if (!result.isCancelled)
      performSearch(std::get<KeyboardResult>(result.data).text);
    else
      requestUpdate();
  });
}

void CatalogActivity::onSearchEvent(const freeink::ui::ActionEvent&, void* user) {
  auto* self = static_cast<CatalogActivity*>(user);
  if (self->state != State::BROWSING || !self->hasSearch()) return;
  self->app.clearTapFlash();
  self->launchSearch();
}

void CatalogActivity::onCancelEvent(const freeink::ui::ActionEvent&, void* user) {
  auto* self = static_cast<CatalogActivity*>(user);
  if (self->state != State::DOWNLOADING) return;
  self->app.clearTapFlash();
  self->cancelDownload = true;
}

bool CatalogActivity::handleCustomInput() {
  if (state == State::WIFI_SELECTION || state == State::SEARCH_INPUT || state == State::DOWNLOADING) return true;
  if (state == State::ERROR) {
    // Back first: a header back tap is also a screen tap, which means Retry here.
    int x = 0, y = 0;
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      onBackButton();
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(x, y)) {
      if (wifiConnected())
        retryBrowse();
      else
        launchWifiSelection();
    }
    return true;
  }
  if (state == State::CHECK_WIFI || state == State::LOADING) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) onBackButton();
    return true;
  }
  // Previous on a searchable list's top row opens search on release. Lists
  // move on press, so latch that press instead of stepping; holding still
  // pages (navigateButtons() drops the latch when the selection moves).
  if (mappedInput.wasPressed(MappedInputManager::Button::NavPrevious)) {
    searchPending = state == State::BROWSING && hasSearch() && nav.selected == 0;
    return searchPending;
  }
  if (searchPending && mappedInput.wasReleased(MappedInputManager::Button::NavPrevious)) {
    searchPending = false;
    launchSearch();
    return true;
  }
  return false;
}

void CatalogActivity::navigateButtons() {
  const int before = nav.selected;
  UiListActivity::navigateButtons();
  if (nav.selected != before) searchPending = false;
}

void CatalogActivity::beginDownload(const std::string& title) {
  state = State::DOWNLOADING;
  statusMessage = title;
  downloadProgress = downloadTotal = 0;
  cancelDownload = goHomeAfterCancel = false;
  requestUpdate(true);
}

void CatalogActivity::onDownloadProgress(const size_t downloaded, const size_t total) {
  downloadProgress = downloaded;
  downloadTotal = total;
  const unsigned long now = millis();
  // Throttle input polling to ~12 Hz instead of every 2 KB socket chunk.
  static unsigned long lastInputPollMs = 0;
  if (now - lastInputPollMs >= 80 || downloaded >= total) {
    lastInputPollMs = now;
    // Home cancels immediately; other configured actions are deferred to the
    // next main-loop pass by the transfer input pump.
    mappedInput.update(true);
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) cancelDownload = true;
    if (mappedInput.wasHomeGesture()) cancelDownload = goHomeAfterCancel = true;
    routeTouch(mappedInput);
  }
  // When the caller has lent the 48 KB framebuffer as a zero-heap SD write
  // buffer (GfxRenderer::FrameBufferLoan), never draw or refresh mid-transfer.
  if (!renderer.hasFrameBuffer()) {
    return;
  }
  const int percent = total > 0 ? static_cast<int>(static_cast<uint64_t>(downloaded) * 100 / total) : 0;
  // Small EPUBs (< 1 MB) finish in ~1s over plain HTTP; skip intermediate
  // blocking e-ink refreshes so the display never stalls the transfer.
  if (total > 0 && total < 1024 * 1024 && percent > 0 && percent < 100) {
    return;
  }
  if (percent >= 100 || lastRenderedPercent < 0 || percent >= lastRenderedPercent + 25 ||
      now - lastProgressUpdateMs >= 5000) {
    lastRenderedPercent = percent;
    lastProgressUpdateMs = now;
    requestUpdate(true);
  }
}

HttpDownloader::DownloadError CatalogActivity::downloadFile(const std::string& url, const std::string& dest,
                                                            const std::string& user, const std::string& password,
                                                            const std::vector<HttpDownloader::Header>& headers,
                                                            const std::string* postBody, const char* postContentType) {
  downloadProgress = downloadTotal = 0;
  lastRenderedPercent = -1;
  lastProgressUpdateMs = 0;
  // Rebuildable SD-font caches can hold tens of KB the TLS session needs for
  // a multi-MB file; release them up front (they repopulate on demand) and
  // refuse to start below the floor. A doomed transfer otherwise dies
  // mid-stream with MEMORY_E, or abort()s on an interior allocation.
  if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseSdFontCaches();
  if (ESP.getFreeHeap() < HttpDownloader::MIN_TLS_FREE_HEAP ||
      ESP.getMaxAllocHeap() < HttpDownloader::MIN_TLS_MAX_ALLOC) {
    LOG_ERR("CAT", "Low heap for download (%u free, %u max block)", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    return HttpDownloader::HTTP_ERROR;
  }
  if (postBody) {
    return HttpDownloader::postToFile(
        url, *postBody, postContentType ? postContentType : "application/octet-stream", dest,
        [this](size_t downloaded, size_t total) { onDownloadProgress(downloaded, total); }, &cancelDownload);
  }
  return HttpDownloader::downloadToFile(
      url, dest, [this](size_t downloaded, size_t total) { onDownloadProgress(downloaded, total); }, &cancelDownload,
      user, password, headers);
}

void CatalogActivity::finishDownload(const HttpDownloader::DownloadError result) {
  if (result == HttpDownloader::ABORTED && goHomeAfterCancel) {
    onGoHome();
  } else if (result == HttpDownloader::OK || result == HttpDownloader::ABORTED) {
    downloadFinished(result == HttpDownloader::ABORTED);
  } else {
    LOG_ERR("CAT", "Download failed: %d", static_cast<int>(result));
    fail(StrId::STR_DOWNLOAD_FAILED);
  }
}

void CatalogActivity::screenHeader(UiScreen& screen, const char* title) {
  const bool search = state == State::BROWSING && hasSearch();
  catalogScreenHeader(screen, renderer, title,
                      search ? freeink::ui::bitmapFromIcon(icon_search_32) : freeink::ui::BitmapRef{},
                      search ? ACTION_SEARCH : freeink::ui::NO_ACTION);
}

bool CatalogActivity::buildStatusScreen(UiScreen& screen, const bool boldError, const bool showDownloadTotal) {
  switch (state) {
    case State::DOWNLOADING:
      catalogDownloadScreen(screen, statusMessage.c_str(), downloadProgress, showDownloadTotal ? downloadTotal : 0,
                            ACTION_CANCEL);
      break;
    case State::ERROR:
      if (mappedInput.hasTouch()) {
        catalogCenteredBlock(screen, {{tr(STR_ERROR_MSG), boldError}, {errorMessage.c_str()}, {tr(STR_TAP_TO_RETRY)}});
      } else {
        catalogCenteredBlock(screen, {{tr(STR_ERROR_MSG), boldError}, {errorMessage.c_str()}});
      }
      break;
    case State::CHECK_WIFI:
    case State::WIFI_SELECTION:
    case State::SEARCH_INPUT:
    case State::LOADING:
      screen.centeredText(statusMessage.c_str(), screen.theme().bodyText);
      break;
    default:
      return false;
  }
  return true;
}
