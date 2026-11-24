#pragma once

#include <Logging.h>
#include <Preferences.h>
#include <WiFi.h>

#include <cstdint>
#include <cstring>
#include <string>

/**
 * Fast Wi-Fi reconnect using cached (SSID, channel, BSSID) in NVS.
 *
 * Normal `WiFi.begin(ssid, pass)` runs a full 13-channel active scan (~1.5-3s)
 * before associating. Passing the last known channel and 6-byte BSSID jumps
 * straight to the AP (~300-600ms). If the AP changed channel/BSSID, callers
 * clear the cache and retry with a normal scan.
 */
namespace wifi_fast {

inline constexpr char NVS_NS[] = "wifi_fast";

inline bool isValidBssid(const uint8_t bssid[6]) {
  for (int i = 0; i < 6; ++i) {
    if (bssid[i] != 0) return true;
  }
  return false;
}

inline void saveCurrent() {
  if (WiFi.status() != WL_CONNECTED) return;
  const String ssid = WiFi.SSID();
  const int32_t channel = WiFi.channel();
  uint8_t bssid[6] = {};
  WiFi.BSSID(bssid);
  if (ssid.isEmpty() || channel < 1 || channel > 14 || !isValidBssid(bssid)) return;

  Preferences prefs;
  if (!prefs.begin(NVS_NS, false)) return;

  const String prevSsid = prefs.getString("ssid", "");
  const int32_t prevChan = prefs.getInt("chan", 0);
  uint8_t prevBssid[6] = {};
  const size_t prevLen = prefs.getBytes("bssid", prevBssid, sizeof(prevBssid));
  if (prevSsid == ssid && prevChan == channel && prevLen == sizeof(prevBssid) &&
      std::memcmp(prevBssid, bssid, sizeof(bssid)) == 0) {
    return;  // unchanged: avoid flash write
  }

  prefs.putString("ssid", ssid);
  prefs.putInt("chan", channel);
  prefs.putBytes("bssid", bssid, sizeof(bssid));
  LOG_DBG("WIFI", "Cached fast-connect: ch=%d", static_cast<int>(channel));
}

inline void clear() {
  Preferences prefs;
  if (!prefs.begin(NVS_NS, false)) return;
  prefs.clear();
}

/**
 * Starts WiFi.begin() using the cached channel + BSSID if they match `ssid`.
 * Returns true if the fast (channel/BSSID-pinned) path was used.
 */
inline bool begin(const char* ssid, const char* password) {
  WiFi.setSleep(false);
  WiFi.setScanMethod(WIFI_FAST_SCAN);

  Preferences prefs;
  if (prefs.begin(NVS_NS, true)) {
    const String cachedSsid = prefs.getString("ssid", "");
    const int32_t cachedChan = prefs.getInt("chan", 0);
    uint8_t cachedBssid[6] = {};
    const size_t len = prefs.getBytes("bssid", cachedBssid, sizeof(cachedBssid));
    if (cachedSsid == ssid && cachedChan >= 1 && cachedChan <= 14 && len == sizeof(cachedBssid) &&
        isValidBssid(cachedBssid)) {
      LOG_DBG("WIFI", "Fast-connecting to %s on ch=%d", ssid, static_cast<int>(cachedChan));
      WiFi.begin(ssid, password, cachedChan, cachedBssid);
      return true;
    }
  }

  WiFi.begin(ssid, password);
  return false;
}

}  // namespace wifi_fast
