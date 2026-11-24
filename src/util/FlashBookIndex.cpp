#include "FlashBookIndex.h"

#include <Logging.h>
#include <esp_partition.h>

#include <cctype>
#include <cstring>

namespace {

std::vector<std::string> splitLowerTokens(const std::string& s) {
  std::vector<std::string> tokens;
  std::string cur;
  for (unsigned char c : s) {
    if (std::isalnum(c)) {
      cur.push_back(static_cast<char>(std::tolower(c)));
    } else if (!cur.empty()) {
      if (cur.size() >= 2) tokens.push_back(cur);
      cur.clear();
    }
  }
  if (cur.size() >= 2) tokens.push_back(cur);
  return tokens;
}

bool containsCaseInsensitive(const char* haystack, const std::string& needleLower) {
  if (!haystack || needleLower.empty()) return false;
  const size_t nlen = needleLower.size();
  for (const char* p = haystack; *p; ++p) {
    size_t i = 0;
    while (i < nlen && p[i] && static_cast<char>(std::tolower(static_cast<unsigned char>(p[i]))) == needleLower[i]) {
      ++i;
    }
    if (i == nlen) return true;
  }
  return false;
}

std::string bytesToHex32(const uint8_t md5[16]) {
  static constexpr char HEX_CHARS[] = "0123456789abcdef";
  std::string out(32, '0');
  for (int i = 0; i < 16; ++i) {
    out[i * 2] = HEX_CHARS[(md5[i] >> 4) & 0xF];
    out[i * 2 + 1] = HEX_CHARS[md5[i] & 0xF];
  }
  return out;
}

}  // namespace

FlashBookIndex::~FlashBookIndex() { unmount(); }

bool FlashBookIndex::mount() {
  if (mounted) return true;

  const esp_partition_t* part =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "spiffs");
  if (!part || part->size < sizeof(Header)) {
    return false;
  }

  // Peek header before mmap so we don't map an unformatted/empty partition.
  Header hdr{};
  if (esp_partition_read(part, 0, &hdr, sizeof(hdr)) != ESP_OK) return false;
  if (std::memcmp(hdr.magic, "OLIBIDX1", 8) != 0 || hdr.version != 1 || hdr.count == 0) {
    return false;
  }
  const uint64_t tableEnd = static_cast<uint64_t>(hdr.tableOffset) + static_cast<uint64_t>(hdr.count) * sizeof(Entry);
  const uint64_t strEnd = static_cast<uint64_t>(hdr.strOffset) + static_cast<uint64_t>(hdr.strSize);
  if (tableEnd > part->size || strEnd > part->size) {
    LOG_ERR("FIDX", "Corrupt flash book index header");
    return false;
  }

  const void* ptr = nullptr;
  esp_partition_mmap_handle_t handle = 0;
  const esp_err_t err = esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &ptr, &handle);
  if (err != ESP_OK || !ptr) {
    LOG_ERR("FIDX", "esp_partition_mmap failed: %d", static_cast<int>(err));
    return false;
  }

  mappedBase = static_cast<const uint8_t*>(ptr);
  mmapHandle = static_cast<uint32_t>(handle);
  count = hdr.count;
  strSize = hdr.strSize;
  entries = reinterpret_cast<const Entry*>(mappedBase + hdr.tableOffset);
  strPool = reinterpret_cast<const char*>(mappedBase + hdr.strOffset);
  mounted = true;
  LOG_INF("FIDX", "Mounted offline flash book index: %u books (0 B RAM)", static_cast<unsigned>(count));
  return true;
}

void FlashBookIndex::unmount() {
  if (!mounted) return;
  esp_partition_munmap(static_cast<esp_partition_mmap_handle_t>(mmapHandle));
  mappedBase = nullptr;
  entries = nullptr;
  strPool = nullptr;
  mmapHandle = 0;
  count = 0;
  strSize = 0;
  mounted = false;
}

const char* FlashBookIndex::strAt(const uint32_t off) const {
  if (!strPool || off >= strSize) return "";
  return strPool + off;
}

FlashBookIndex::Result FlashBookIndex::materialize(const Entry& e) const {
  Result r;
  r.title = strAt(e.titleOff);
  r.author = strAt(e.authorOff);
  if (e.year > 0) r.year = std::to_string(e.year);
  if ((e.flags & FLAG_HAS_MD5) != 0) r.md5Hex = bytesToHex32(e.md5);
  return r;
}

std::vector<FlashBookIndex::Result> FlashBookIndex::search(const std::string& query, const size_t maxResults) const {
  std::vector<Result> out;
  if (!mounted || !entries || maxResults == 0) return out;

  const auto tokens = splitLowerTokens(query);
  if (tokens.empty()) return out;

  out.reserve(maxResults);
  for (uint32_t i = 0; i < count && out.size() < maxResults; ++i) {
    const Entry& e = entries[i];
    const char* title = strAt(e.titleOff);
    const char* author = strAt(e.authorOff);
    bool allMatch = true;
    for (const auto& tok : tokens) {
      if (!containsCaseInsensitive(title, tok) && !containsCaseInsensitive(author, tok)) {
        allMatch = false;
        break;
      }
    }
    if (allMatch) {
      out.push_back(materialize(e));
    }
  }
  return out;
}

std::vector<FlashBookIndex::Result> FlashBookIndex::browseCategory(const uint8_t category,
                                                                   const size_t maxResults) const {
  std::vector<Result> out;
  if (!mounted || !entries || maxResults == 0) return out;

  out.reserve(maxResults);
  for (uint32_t i = 0; i < count && out.size() < maxResults; ++i) {
    const Entry& e = entries[i];
    if (category == CAT_ANY || e.category == category) {
      out.push_back(materialize(e));
    }
  }
  return out;
}
