#pragma once

#include <Logging.h>
#include <Preferences.h>
#include <WiFi.h>

#include <cstdint>
#include <cstring>
#include <string>

/**
 * Ultra-fast Wi-Fi reconnect using cached (SSID, channel, BSSID, IPv4 lease)
 * in NVS.
 *
 * Normal `WiFi.begin(ssid, pass)` spends ~1.5-3s on a 13-channel scan plus
 * ~0.8-2s on DHCP. Restoring the cached static IP/gateway/subnet/DNS alongside
 * the AP's channel and BSSID brings reconnect time down to ~150-350ms.
 *
 * If the AP moved channels or the lease is rejected, callers call `clear()`
 * (which also resets WiFi.config back to DHCP) and retry a normal scan.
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
  const uint32_t ip = static_cast<uint32_t>(WiFi.localIP());
  const uint32_t gw = static_cast<uint32_t>(WiFi.gatewayIP());
  const uint32_t mask = static_cast<uint32_t>(WiFi.subnetMask());
  const uint32_t dns1 = static_cast<uint32_t>(WiFi.dnsIP(0));
  const uint32_t dns2 = static_cast<uint32_t>(WiFi.dnsIP(1));
  if (ssid.isEmpty() || channel < 1 || channel > 14 || !isValidBssid(bssid) || ip == 0 || gw == 0) return;

  Preferences prefs;
  if (!prefs.begin(NVS_NS, false)) return;

  const String prevSsid = prefs.getString("ssid", "");
  const int32_t prevChan = prefs.getInt("chan", 0);
  uint8_t prevBssid[6] = {};
  const size_t prevLen = prefs.getBytes("bssid", prevBssid, sizeof(prevBssid));
  if (prevSsid == ssid && prevChan == channel && prevLen == sizeof(prevBssid) &&
      std::memcmp(prevBssid, bssid, sizeof(bssid)) == 0 && prefs.getUInt("ip", 0) == ip &&
      prefs.getUInt("gw", 0) == gw && prefs.getUInt("dns1", 0) == dns1) {
    return;  // unchanged: avoid flash write
  }

  prefs.putString("ssid", ssid);
  prefs.putInt("chan", channel);
  prefs.putBytes("bssid", bssid, sizeof(bssid));
  prefs.putUInt("ip", ip);
  prefs.putUInt("gw", gw);
  prefs.putUInt("mask", mask);
  prefs.putUInt("dns1", dns1);
  prefs.putUInt("dns2", dns2);
  LOG_DBG("WIFI", "Cached fast-connect: ch=%d ip=%s", static_cast<int>(channel), WiFi.localIP().toString().c_str());
}

inline void clear() {
  // Restore DHCP before any fallback connect.
  WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
  Preferences prefs;
  if (!prefs.begin(NVS_NS, false)) return;
  prefs.clear();
}

/**
 * Starts WiFi.begin() using the cached static IP + channel + BSSID if they
 * match `ssid`. Returns true if the fast path was used.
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
    const uint32_t ip = prefs.getUInt("ip", 0);
    const uint32_t gw = prefs.getUInt("gw", 0);
    const uint32_t mask = prefs.getUInt("mask", 0);
    const uint32_t dns1 = prefs.getUInt("dns1", 0);
    const uint32_t dns2 = prefs.getUInt("dns2", 0);
    if (cachedSsid == ssid && cachedChan >= 1 && cachedChan <= 14 && len == sizeof(cachedBssid) &&
        isValidBssid(cachedBssid)) {
      if (ip != 0 && gw != 0 && mask != 0) {
        WiFi.config(IPAddress(ip), IPAddress(gw), IPAddress(mask),
                    dns1 != 0 ? IPAddress(dns1) : IPAddress(1, 1, 1, 1),
                    dns2 != 0 ? IPAddress(dns2) : IPAddress(8, 8, 8, 8));
      }
      LOG_DBG("WIFI", "Fast-connecting to %s on ch=%d (DHCP skip=%d)", ssid, static_cast<int>(cachedChan),
              ip != 0 ? 1 : 0);
      WiFi.begin(ssid, password, cachedChan, cachedBssid);
      return true;
    }
  }

  WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE, INADDR_NONE);
  WiFi.begin(ssid, password);
  return false;
}

}  // namespace wifi_fast
