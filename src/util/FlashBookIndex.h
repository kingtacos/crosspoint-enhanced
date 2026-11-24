#pragma once

#include <cstdint>
#include <string>
#include <vector>

/**
 * Zero-RAM, memory-mapped offline book catalog stored in the unused 3.375 MB
 * `spiffs` flash partition (0xc90000).
 *
 * Uses `esp_partition_mmap()` to map the binary index directly into the
 * ESP32-C3's 80 MHz XIP address space:
 *  - Searching thousands of books takes ~5-15 ms with 0 bytes of heap.
 *  - Books that carry a 16-byte LibGen EPUB MD5 skip `libgen/index.php`
 *    completely and jump straight to `ads.php?md5=...`.
 */
class FlashBookIndex {
 public:
  static constexpr uint8_t CAT_ANY = 0xFF;
  static constexpr uint8_t CAT_TRENDING = 0;
  static constexpr uint8_t CAT_FICTION = 1;
  static constexpr uint8_t CAT_SCIFI = 2;
  static constexpr uint8_t CAT_NONFICTION = 3;
  static constexpr uint8_t CAT_HISTORY = 4;
  static constexpr uint8_t CAT_MYSTERY = 5;

  struct Result {
    std::string title;
    std::string author;
    std::string year;
    std::string md5Hex;  // 32-char lowercase hex if known, else empty
  };

  FlashBookIndex() = default;
  ~FlashBookIndex();

  FlashBookIndex(const FlashBookIndex&) = delete;
  FlashBookIndex& operator=(const FlashBookIndex&) = delete;

  /** Mounts the `spiffs` partition via mmap if it contains a valid OLIBIDX1 image. */
  bool mount();
  void unmount();

  bool isMounted() const { return mounted; }
  uint32_t bookCount() const { return count; }

  /**
   * Instant offline search across all books in flash (matches every query token
   * case-insensitively against title + author). Returns up to `maxResults`.
   */
  std::vector<Result> search(const std::string& query, size_t maxResults = 15) const;

  /** Returns up to `maxResults` books in a given category (ranked by popularity). */
  std::vector<Result> browseCategory(uint8_t category, size_t maxResults = 15) const;

 private:
  struct __attribute__((packed)) Header {
    char magic[8];  // "OLIBIDX1"
    uint32_t version;
    uint32_t count;
    uint32_t tableOffset;
    uint32_t strOffset;
    uint32_t strSize;
    uint32_t reserved[2];
  };

  struct __attribute__((packed)) Entry {
    uint32_t titleOff;
    uint32_t authorOff;
    uint16_t year;
    uint8_t category;
    uint8_t flags;  // bit 0: hasMd5
    uint8_t md5[16];
  };

  static constexpr uint8_t FLAG_HAS_MD5 = 0x01;

  Result materialize(const Entry& e) const;
  const char* strAt(uint32_t off) const;

  bool mounted = false;
  uint32_t count = 0;
  uint32_t strSize = 0;
  const uint8_t* mappedBase = nullptr;
  const Entry* entries = nullptr;
  const char* strPool = nullptr;
  uint32_t mmapHandle = 0;
};
