#include "ProgressiveJpegDecoder.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace {

constexpr int MAX_SCANS = 16;
constexpr int SCAN_BUF_SIZE = 512;

// Standard JPEG zigzag index -> natural 8x8 index
constexpr uint8_t ZIGZAG_TO_NATURAL[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

struct HuffTable {
  bool valid = false;
  uint8_t counts[17]{};     // counts[1..16]
  uint8_t symbols[256]{};
  int32_t maxCode[18]{};    // maxCode[1..16], -1 if no codes of length L
  int32_t valOffset[18]{};  // symbols[code + valOffset[L]]
  uint8_t fastSym[256]{};   // 8-bit fast lookup
  uint8_t fastLen[256]{};   // 0 if code > 8 bits

  void build(const uint8_t bits[16], const uint8_t* syms, int numSyms) {
    valid = true;
    std::memset(counts, 0, sizeof(counts));
    std::memset(fastLen, 0, sizeof(fastLen));
    std::memcpy(symbols, syms, static_cast<size_t>(numSyms));
    int code = 0;
    int idx = 0;
    for (int len = 1; len <= 16; ++len) {
      counts[len] = bits[len - 1];
      if (counts[len] == 0) {
        maxCode[len] = -1;
      } else {
        valOffset[len] = idx - code;
        for (int i = 0; i < counts[len]; ++i) {
          if (len <= 8) {
            const int fill = 1 << (8 - len);
            const int base = code << (8 - len);
            for (int f = 0; f < fill; ++f) {
              fastSym[base + f] = syms[idx];
              fastLen[base + f] = static_cast<uint8_t>(len);
            }
          }
          ++code;
          ++idx;
        }
        maxCode[len] = code - 1;
      }
      code <<= 1;
    }
  }
};

struct CompInfo {
  uint8_t id = 0;
  uint8_t hSamp = 1;
  uint8_t vSamp = 1;
  uint8_t qIdx = 0;
};

struct ScanState {
  int32_t filePos = 0;
  int32_t endPos = 0;
  uint32_t bitBuf = 0;
  int bitCount = 0;
  int eobRun = 0;
  int16_t dcPred[4]{};
  int rstTodo = 0;
  int rstInterval = 0;
  bool hitMarker = false;

  uint8_t compCount = 0;
  uint8_t compIdx[4]{};   // index into SOF comps[]
  uint8_t dcTabIdx[4]{};  // index into scan's owned huffTables
  uint8_t acTabIdx[4]{};
  uint8_t ss = 0;
  uint8_t se = 63;
  uint8_t ah = 0;
  uint8_t al = 0;

  // Snapshot of Huffman tables active when this SOS was encountered.
  // Each scan needs at most 1 table (non-interleaved AC/DC) or up to 3 DC tables (interleaved DC).
  uint8_t numTabs = 0;
  HuffTable tabs[3];

  // Small resumable read buffer so we don't re-read bytes on every bit refill.
  uint8_t buf[SCAN_BUF_SIZE]{};
  int bufPos = 0;
  int bufLen = 0;

  inline int nextRawByte(const ProgressiveJpegDecoder::IO& io) {
    if (bufPos >= bufLen) {
      if (filePos >= endPos) return -1;
      const int32_t toRead = std::min<int32_t>(SCAN_BUF_SIZE, endPos - filePos);
      if (!io.seek(io.user, filePos)) return -1;
      const int32_t got = io.read(io.user, buf, toRead);
      if (got <= 0) return -1;
      filePos += got;
      bufPos = 0;
      bufLen = static_cast<int>(got);
    }
    return buf[bufPos++];
  }

  inline void fillBits(const ProgressiveJpegDecoder::IO& io) {
    while (bitCount <= 24) {
      if (hitMarker) {
        bitBuf <<= 8;
        bitCount += 8;
        continue;
      }
      const int b = nextRawByte(io);
      if (b < 0) {
        hitMarker = true;
        bitBuf <<= 8;
        bitCount += 8;
        continue;
      }
      if (b == 0xFF) {
        int b2 = nextRawByte(io);
        while (b2 == 0xFF) b2 = nextRawByte(io);
        if (b2 == 0x00) {
          bitBuf = (bitBuf << 8) | 0xFFu;
          bitCount += 8;
        } else {
          // Restart marker or end of scan: put marker aside and pad zeros.
          hitMarker = true;
          bitBuf <<= 8;
          bitCount += 8;
        }
      } else {
        bitBuf = (bitBuf << 8) | static_cast<uint32_t>(b);
        bitCount += 8;
      }
    }
  }

  inline uint32_t getBits(const ProgressiveJpegDecoder::IO& io, int n) {
    if (n == 0) return 0;
    if (bitCount < n) fillBits(io);
    bitCount -= n;
    return (bitBuf >> bitCount) & ((1u << n) - 1u);
  }

  inline int getBit(const ProgressiveJpegDecoder::IO& io) {
    if (bitCount < 1) fillBits(io);
    --bitCount;
    return static_cast<int>((bitBuf >> bitCount) & 1u);
  }

  inline int decodeHuff(const ProgressiveJpegDecoder::IO& io, const HuffTable& ht) {
    if (bitCount < 16) fillBits(io);
    const uint8_t peek8 = static_cast<uint8_t>((bitBuf >> (bitCount - 8)) & 0xFFu);
    const uint8_t flen = ht.fastLen[peek8];
    if (flen != 0) {
      bitCount -= flen;
      return ht.fastSym[peek8];
    }
    int32_t code = static_cast<int32_t>(getBits(io, 8));
    for (int len = 9; len <= 16; ++len) {
      code = (code << 1) | getBit(io);
      if (ht.maxCode[len] >= 0 && code <= ht.maxCode[len]) {
        return ht.symbols[code + ht.valOffset[len]];
      }
    }
    return 0;
  }

  static inline int extendSign(uint32_t v, int bits) {
    if (bits == 0) return 0;
    const int vt = 1 << (bits - 1);
    return (static_cast<int>(v) < vt) ? (static_cast<int>(v) + ((-1) << bits) + 1) : static_cast<int>(v);
  }

  void handleRestart(const ProgressiveJpegDecoder::IO& io) {
    if (rstInterval <= 0) return;
    if (rstTodo > 0) {
      --rstTodo;
      return;
    }
    // Reset predictors & EOB run; resync bitstream to next RST marker if needed.
    std::memset(dcPred, 0, sizeof(dcPred));
    eobRun = 0;
    bitBuf = 0;
    bitCount = 0;
    if (!hitMarker) {
      // Advance until we consume 0xFF 0xDn
      while (true) {
        const int b = nextRawByte(io);
        if (b < 0) break;
        if (b == 0xFF) {
          int b2 = nextRawByte(io);
          while (b2 == 0xFF) b2 = nextRawByte(io);
          if (b2 >= 0xD0 && b2 <= 0xD7) break;
          if (b2 < 0) break;
        }
      }
    }
    hitMarker = false;
    rstTodo = rstInterval - 1;
  }
};

// Fast integer 8x8 IDCT (classic Loeffler/LLM 12-bit fixed-point, matches libjpeg).
static inline uint8_t clampU8(int v) {
  if (v < 0) return 0;
  if (v > 255) return 255;
  return static_cast<uint8_t>(v);
}

static void idct8x8(const int16_t* zzBlock, const uint16_t* qTableZZ, uint8_t* out, int outStride) {
  int32_t ws[64];

  // Dequantize from zigzag order into natural 8x8 layout
  for (int i = 0; i < 64; ++i) {
    ws[ZIGZAG_TO_NATURAL[i]] = static_cast<int32_t>(zzBlock[i]) * static_cast<int32_t>(qTableZZ[i]);
  }

  // Pass 1: process columns
  for (int c = 0; c < 8; ++c) {
    int32_t* p = ws + c;
    if (p[8] == 0 && p[16] == 0 && p[24] == 0 && p[32] == 0 && p[40] == 0 && p[48] == 0 && p[56] == 0) {
      const int32_t dc = p[0] << 2;
      p[0] = p[8] = p[16] = p[24] = p[32] = p[40] = p[48] = p[56] = dc;
      continue;
    }

    int32_t z2 = p[16], z3 = p[48];
    int32_t z1 = (z2 + z3) * 4433;
    int32_t tmp2 = z1 + z3 * (-15137);
    int32_t tmp3 = z1 + z2 * 6270;
    int32_t tmp0 = (p[0] + p[32]) << 13;
    int32_t tmp1 = (p[0] - p[32]) << 13;
    int32_t tmp10 = tmp0 + tmp3;
    int32_t tmp13 = tmp0 - tmp3;
    int32_t tmp11 = tmp1 + tmp2;
    int32_t tmp12 = tmp1 - tmp2;

    int32_t x0 = p[56], x1 = p[40], x2 = p[24], x3 = p[8];
    int32_t a1 = x0 + x3;
    int32_t a2 = x1 + x2;
    int32_t a3 = x0 + x2;
    int32_t a4 = x1 + x3;
    int32_t a5 = (a3 + a4) * 9633;

    x0 *= 2446;
    x1 *= 16819;
    x2 *= 25172;
    x3 *= 12299;
    a1 *= -7373;
    a2 *= -20995;
    a3 = a3 * (-16069) + a5;
    a4 = a4 * (-3196) + a5;

    x0 += a1 + a3;
    x1 += a2 + a4;
    x2 += a2 + a3;
    x3 += a1 + a4;

    p[0]  = (tmp10 + x3 + 1024) >> 11;
    p[56] = (tmp10 - x3 + 1024) >> 11;
    p[8]  = (tmp11 + x2 + 1024) >> 11;
    p[48] = (tmp11 - x2 + 1024) >> 11;
    p[16] = (tmp12 + x1 + 1024) >> 11;
    p[40] = (tmp12 - x1 + 1024) >> 11;
    p[24] = (tmp13 + x0 + 1024) >> 11;
    p[32] = (tmp13 - x0 + 1024) >> 11;
  }

  // Pass 2: process rows -> uint8_t grayscale [0..255]
  for (int r = 0; r < 8; ++r) {
    const int32_t* p = ws + r * 8;
    uint8_t* dst = out + r * outStride;
    if (p[1] == 0 && p[2] == 0 && p[3] == 0 && p[4] == 0 && p[5] == 0 && p[6] == 0 && p[7] == 0) {
      const uint8_t dc = clampU8(((p[0] + 16) >> 5) + 128);
      std::memset(dst, dc, 8);
      continue;
    }

    int32_t z2 = p[2], z3 = p[6];
    int32_t z1 = (z2 + z3) * 4433;
    int32_t tmp2 = z1 + z3 * (-15137);
    int32_t tmp3 = z1 + z2 * 6270;
    int32_t tmp0 = (p[0] + p[4]) << 13;
    int32_t tmp1 = (p[0] - p[4]) << 13;
    int32_t tmp10 = tmp0 + tmp3;
    int32_t tmp13 = tmp0 - tmp3;
    int32_t tmp11 = tmp1 + tmp2;
    int32_t tmp12 = tmp1 - tmp2;

    int32_t x0 = p[7], x1 = p[5], x2 = p[3], x3 = p[1];
    int32_t a1 = x0 + x3;
    int32_t a2 = x1 + x2;
    int32_t a3 = x0 + x2;
    int32_t a4 = x1 + x3;
    int32_t a5 = (a3 + a4) * 9633;

    x0 *= 2446;
    x1 *= 16819;
    x2 *= 25172;
    x3 *= 12299;
    a1 *= -7373;
    a2 *= -20995;
    a3 = a3 * (-16069) + a5;
    a4 = a4 * (-3196) + a5;

    x0 += a1 + a3;
    x1 += a2 + a4;
    x2 += a2 + a3;
    x3 += a1 + a4;

    dst[0] = clampU8(((tmp10 + x3 + 131072) >> 18) + 128);
    dst[7] = clampU8(((tmp10 - x3 + 131072) >> 18) + 128);
    dst[1] = clampU8(((tmp11 + x2 + 131072) >> 18) + 128);
    dst[6] = clampU8(((tmp11 - x2 + 131072) >> 18) + 128);
    dst[2] = clampU8(((tmp12 + x1 + 131072) >> 18) + 128);
    dst[5] = clampU8(((tmp12 - x1 + 131072) >> 18) + 128);
    dst[3] = clampU8(((tmp13 + x0 + 131072) >> 18) + 128);
    dst[4] = clampU8(((tmp13 - x0 + 131072) >> 18) + 128);
  }
}

// Decode one block of an AC first scan (Ah == 0, Ss >= 1)
static void decodeAcFirst(ScanState& sc, const ProgressiveJpegDecoder::IO& io, int16_t* block, const HuffTable& ht) {
  if (sc.eobRun > 0) {
    --sc.eobRun;
    return;
  }
  const int p1 = 1 << sc.al;
  int k = sc.ss;
  while (k <= sc.se) {
    const int sym = sc.decodeHuff(io, ht);
    const int r = sym >> 4;
    const int s = sym & 0x0F;
    if (s == 0) {
      if (r == 15) {
        k += 16;
      } else {
        sc.eobRun = (1 << r) + static_cast<int>(sc.getBits(io, r)) - 1;
        break;
      }
    } else {
      k += r;
      if (k > sc.se) break;
      const int v = ScanState::extendSign(sc.getBits(io, s), s);
      block[k] = static_cast<int16_t>(v * p1);
      ++k;
    }
  }
}

// Decode one block of an AC refinement scan (Ah > 0, Ss >= 1) per ITU-T T.81 Annex G.1.2.3
static void decodeAcRefine(ScanState& sc, const ProgressiveJpegDecoder::IO& io, int16_t* block, const HuffTable& ht) {
  const int p1 = 1 << sc.al;
  const int m1 = -p1;
  int k = sc.ss;

  if (sc.eobRun == 0) {
    while (k <= sc.se) {
      const int sym = sc.decodeHuff(io, ht);
      int r = sym >> 4;
      const int s = sym & 0x0F;
      int newVal = 0;
      if (s != 0) {
        if (s != 1) return;  // invalid AC refine symbol
        newVal = sc.getBit(io) ? p1 : m1;
      } else if (r != 15) {
        sc.eobRun = (1 << r) + static_cast<int>(sc.getBits(io, r));
        break;
      }
      // Advance over r zero coefficients, refining any non-zero coefficients passed along the way.
      while (k <= sc.se) {
        if (block[k] != 0) {
          if (sc.getBit(io)) {
            if ((block[k] & p1) == 0) {
              block[k] = static_cast<int16_t>(block[k] + (block[k] > 0 ? p1 : m1));
            }
          }
        } else {
          if (r == 0) break;
          --r;
        }
        ++k;
      }
      if (s != 0 && k <= sc.se) {
        block[k] = static_cast<int16_t>(newVal);
      }
      ++k;
    }
  }

  if (sc.eobRun > 0) {
    while (k <= sc.se) {
      if (block[k] != 0) {
        if (sc.getBit(io)) {
          if ((block[k] & p1) == 0) {
            block[k] = static_cast<int16_t>(block[k] + (block[k] > 0 ? p1 : m1));
          }
        }
      }
      ++k;
    }
    --sc.eobRun;
  }
}

// Buffered sequential reader for the fast marker pre-scan pass
struct MarkerScanner {
  const ProgressiveJpegDecoder::IO& io;
  uint8_t buf[1024]{};
  int32_t filePos = 0;
  int bufPos = 0;
  int bufLen = 0;

  explicit MarkerScanner(const ProgressiveJpegDecoder::IO& ioIn) : io(ioIn) {}

  int32_t tell() const { return filePos - (bufLen - bufPos); }

  bool seek(int32_t pos) {
    if (pos < 0 || pos > io.fileSize) return false;
    filePos = pos;
    bufPos = 0;
    bufLen = 0;
    return io.seek(io.user, pos);
  }

  int readByte() {
    if (bufPos >= bufLen) {
      if (filePos >= io.fileSize) return -1;
      const int32_t toRead = std::min<int32_t>(sizeof(buf), io.fileSize - filePos);
      if (!io.seek(io.user, filePos)) return -1;
      const int32_t got = io.read(io.user, buf, toRead);
      if (got <= 0) return -1;
      filePos += got;
      bufPos = 0;
      bufLen = static_cast<int>(got);
    }
    return buf[bufPos++];
  }

  bool readExact(uint8_t* dst, int len) {
    for (int i = 0; i < len; ++i) {
      const int b = readByte();
      if (b < 0) return false;
      dst[i] = static_cast<uint8_t>(b);
    }
    return true;
  }

  int readU16() {
    const int hi = readByte();
    const int lo = readByte();
    if (hi < 0 || lo < 0) return -1;
    return (hi << 8) | lo;
  }

  // Skip entropy-coded scan bytes until the next non-RST marker, leaving
  // stream positioned AT the 0xFF of that marker. Returns offset of that 0xFF.
  int32_t skipEntropy() {
    while (true) {
      const int b = readByte();
      if (b < 0) return tell();
      if (b == 0xFF) {
        const int32_t markerStart = tell() - 1;
        int b2 = readByte();
        while (b2 == 0xFF) b2 = readByte();
        if (b2 < 0) return tell();
        if (b2 == 0x00 || (b2 >= 0xD0 && b2 <= 0xD7)) {
          continue;  // stuffed 0xFF or RSTn inside scan
        }
        // Step back so next marker read sees 0xFF b2
        seek(markerStart);
        return markerStart;
      }
    }
  }
};

struct ParseWorkspace {
  MarkerScanner ms;
  uint16_t qTables[4][64]{};
  bool qValid[4]{};
  HuffTable dcTabs[4];
  HuffTable acTabs[4];
  uint8_t syms[256]{};

  explicit ParseWorkspace(const ProgressiveJpegDecoder::IO& ioIn) : ms(ioIn) {}
};

}  // namespace

bool ProgressiveJpegDecoder::decode(const IO& io, StripCallback cb, void* cbUser, size_t maxCoeffBytes) {
  if (!io.read || !io.seek || !cb || io.fileSize < 16) return false;

  // Keep all ~9 KB of marker/Huffman parse tables on the heap (freed before
  // allocating coeffBuf) so ESP32-C3 FreeRTOS task stacks stay under 300 bytes.
  std::unique_ptr<ParseWorkspace> ws(new (std::nothrow) ParseWorkspace(io));
  if (!ws) return false;
  MarkerScanner& ms = ws->ms;
  if (!ms.seek(0)) return false;
  if (ms.readByte() != 0xFF || ms.readByte() != 0xD8) return false;  // SOI

  int width = 0, height = 0;
  int numComps = 0;
  CompInfo comps[4];
  int maxH = 1, maxV = 1;
  int rstInterval = 0;
  bool foundSof2 = false;

  std::vector<std::unique_ptr<ScanState>> yScans;

  // === Pass 1: Fast marker pre-scan (locate SOF2, DQT, DHT, DRI, and Y-channel SOS scans) ===
  while (true) {
    int b = ms.readByte();
    if (b < 0) break;
    if (b != 0xFF) continue;
    while (b == 0xFF) b = ms.readByte();
    if (b < 0 || b == 0xD9) break;  // EOI
    if (b == 0x01 || (b >= 0xD0 && b <= 0xD7)) continue;

    const int segLen = ms.readU16();
    if (segLen < 2) return false;
    const int32_t segEnd = ms.tell() + segLen - 2;

    if (b == 0xDB) {
      // DQT
      while (ms.tell() < segEnd) {
        const int pq = ms.readByte();
        if (pq < 0) return false;
        const int prec = pq >> 4;
        const int id = pq & 0x0F;
        if (id >= 4) return false;
        for (int k = 0; k < 64; ++k) {
          const int v = (prec == 0) ? ms.readByte() : ms.readU16();
          if (v < 0) return false;
          ws->qTables[id][k] = static_cast<uint16_t>(v);
        }
        ws->qValid[id] = true;
      }
    } else if (b == 0xC4) {
      // DHT
      while (ms.tell() < segEnd) {
        const int tcTh = ms.readByte();
        if (tcTh < 0) return false;
        const int tc = tcTh >> 4;
        const int th = tcTh & 0x0F;
        if (tc > 1 || th >= 4) return false;
        uint8_t bits[16];
        if (!ms.readExact(bits, 16)) return false;
        int total = 0;
        for (int k = 0; k < 16; ++k) total += bits[k];
        if (total > 256) return false;
        if (total > 0 && !ms.readExact(ws->syms, total)) return false;
        if (tc == 0) {
          ws->dcTabs[th].build(bits, ws->syms, total);
        } else {
          ws->acTabs[th].build(bits, ws->syms, total);
        }
      }
    } else if (b == 0xDD) {
      // DRI
      const int ri = ms.readU16();
      if (ri < 0) return false;
      rstInterval = ri;
    } else if (b == 0xC2) {
      // SOF2 (Progressive DCT)
      const int prec = ms.readByte();
      height = ms.readU16();
      width = ms.readU16();
      numComps = ms.readByte();
      if (prec != 8 || width <= 0 || height <= 0 || width > 4096 || height > 4096 || numComps < 1 || numComps > 4) {
        return false;
      }
      maxH = 1;
      maxV = 1;
      for (int c = 0; c < numComps; ++c) {
        const int cid = ms.readByte();
        const int hv = ms.readByte();
        const int tq = ms.readByte();
        if (cid < 0 || hv < 0 || tq < 0 || tq >= 4) return false;
        comps[c].id = static_cast<uint8_t>(cid);
        comps[c].hSamp = static_cast<uint8_t>(hv >> 4);
        comps[c].vSamp = static_cast<uint8_t>(hv & 0x0F);
        comps[c].qIdx = static_cast<uint8_t>(tq);
        if (comps[c].hSamp == 0 || comps[c].vSamp == 0 || comps[c].hSamp > 4 || comps[c].vSamp > 4) return false;
        if (comps[c].hSamp > maxH) maxH = comps[c].hSamp;
        if (comps[c].vSamp > maxV) maxV = comps[c].vSamp;
      }
      foundSof2 = true;
    } else if (b == 0xDA) {
      // SOS
      if (!foundSof2) return false;
      const int ns = ms.readByte();
      if (ns < 1 || ns > 4) return false;
      uint8_t cIdx[4]{}, td[4]{}, ta[4]{};
      bool hasY = false;
      for (int s = 0; s < ns; ++s) {
        const int cs = ms.readByte();
        const int tda = ms.readByte();
        if (cs < 0 || tda < 0) return false;
        int found = -1;
        for (int c = 0; c < numComps; ++c) {
          if (comps[c].id == cs) {
            found = c;
            break;
          }
        }
        if (found < 0) return false;
        cIdx[s] = static_cast<uint8_t>(found);
        td[s] = static_cast<uint8_t>(tda >> 4);
        ta[s] = static_cast<uint8_t>(tda & 0x0F);
        if (found == 0) hasY = true;
      }
      const int ss = ms.readByte();
      const int se = ms.readByte();
      const int ahal = ms.readByte();
      if (ss < 0 || se < 0 || ahal < 0 || ss > se || se >= 64) return false;
      const int32_t dataStart = ms.tell();
      const int32_t dataEnd = ms.skipEntropy();

      // Keep ONLY scans that touch component 0 (Y luma); skip all Cb/Cr-only scans!
      if (hasY && yScans.size() < MAX_SCANS) {
        std::unique_ptr<ScanState> sc(new (std::nothrow) ScanState());
        if (!sc) return false;
        sc->filePos = dataStart;
        sc->endPos = dataEnd;
        sc->compCount = static_cast<uint8_t>(ns);
        sc->ss = static_cast<uint8_t>(ss);
        sc->se = static_cast<uint8_t>(se);
        sc->ah = static_cast<uint8_t>(ahal >> 4);
        sc->al = static_cast<uint8_t>(ahal & 0x0F);
        sc->rstInterval = rstInterval;
        sc->rstTodo = (rstInterval > 0) ? (rstInterval - 1) : 0;

        // Snapshot needed Huffman tables into sc->tabs[]
        int8_t dcMap[4] = {-1, -1, -1, -1};
        int8_t acMap[4] = {-1, -1, -1, -1};
        for (int s = 0; s < ns; ++s) {
          sc->compIdx[s] = cIdx[s];
          if (ss == 0 && sc->ah == 0) {
            const uint8_t t = td[s];
            if (t >= 4 || !ws->dcTabs[t].valid) return false;
            if (dcMap[t] < 0) {
              if (sc->numTabs >= 3) return false;
              dcMap[t] = static_cast<int8_t>(sc->numTabs);
              sc->tabs[sc->numTabs++] = ws->dcTabs[t];
            }
            sc->dcTabIdx[s] = static_cast<uint8_t>(dcMap[t]);
          } else if (ss > 0) {
            const uint8_t t = ta[s];
            if (t >= 4 || !ws->acTabs[t].valid) return false;
            if (acMap[t] < 0) {
              if (sc->numTabs >= 3) return false;
              acMap[t] = static_cast<int8_t>(sc->numTabs);
              sc->tabs[sc->numTabs++] = ws->acTabs[t];
            }
            sc->acTabIdx[s] = static_cast<uint8_t>(acMap[t]);
          }
        }
        yScans.push_back(std::move(sc));
      }
      continue;
    }

    if (!ms.seek(segEnd)) break;
  }

  if (!foundSof2 || yScans.empty() || !ws->qValid[comps[0].qIdx]) return false;

  // Copy only the 128-byte Y quantization table and free the ~9 KB ParseWorkspace
  // BEFORE allocating coeffBuf & grayStrip.
  uint16_t qY[64];
  std::memcpy(qY, ws->qTables[comps[0].qIdx], sizeof(qY));
  ws.reset();

  const int hY = comps[0].hSamp;
  const int vY = comps[0].vSamp;
  const int mcuW = maxH * 8;
  const int mcuH = maxV * 8;
  const int mcuCols = (width + mcuW - 1) / mcuW;
  const int mcuRows = (height + mcuH - 1) / mcuH;
  const int yBlocksX = (width + 7) / 8;
  const int yBlocksY = (height + 7) / 8;

  // One MCU row holds vY rows of (mcuCols * hY) Y-blocks.
  const int rowBlocksX = mcuCols * hY;
  const int blocksPerMcuRow = rowBlocksX * vY;
  const size_t coeffBytes = static_cast<size_t>(blocksPerMcuRow) * 64u * sizeof(int16_t);
  if (coeffBytes > maxCoeffBytes) return false;

  std::unique_ptr<int16_t[]> coeffBuf(new (std::nothrow) int16_t[static_cast<size_t>(blocksPerMcuRow) * 64u]);
  const int stripH = vY * 8;
  const int stripW = rowBlocksX * 8;
  std::unique_ptr<uint8_t[]> grayStrip(new (std::nothrow) uint8_t[static_cast<size_t>(stripW) * static_cast<size_t>(stripH)]);
  if (!coeffBuf || !grayStrip) return false;

  // === Pass 2: Strip-by-strip resumable decode of all Y scans ===
  for (int mr = 0; mr < mcuRows; ++mr) {
    std::memset(coeffBuf.get(), 0, coeffBytes);

    for (auto& scPtr : yScans) {
      ScanState& sc = *scPtr;
      if (sc.compCount > 1) {
        // Interleaved scan (always DC: Ss == 0, Se == 0)
        for (int mc = 0; mc < mcuCols; ++mc) {
          for (int s = 0; s < sc.compCount; ++s) {
            const int c = sc.compIdx[s];
            const int ch = comps[c].hSamp;
            const int cv = comps[c].vSamp;
            for (int bv = 0; bv < cv; ++bv) {
              for (int bh = 0; bh < ch; ++bh) {
                if (sc.ah == 0) {
                  const int sym = sc.decodeHuff(io, sc.tabs[sc.dcTabIdx[s]]);
                  const int diff = ScanState::extendSign(sc.getBits(io, sym & 0x0F), sym & 0x0F);
                  sc.dcPred[c] = static_cast<int16_t>(sc.dcPred[c] + diff);
                  if (c == 0) {
                    const int bx = mc * hY + bh;
                    const int bIdx = bv * rowBlocksX + bx;
                    coeffBuf[static_cast<size_t>(bIdx) * 64u] = static_cast<int16_t>(sc.dcPred[0] << sc.al);
                  }
                } else {
                  const int bit = sc.getBit(io);
                  if (c == 0 && bit) {
                    const int bx = mc * hY + bh;
                    const int bIdx = bv * rowBlocksX + bx;
                    coeffBuf[static_cast<size_t>(bIdx) * 64u] |= static_cast<int16_t>(1 << sc.al);
                  }
                }
              }
            }
          }
          sc.handleRestart(io);
        }
      } else {
        // Non-interleaved Y-only scan: raster order over actual Y blocks [yBlocksY x yBlocksX]
        const int byStart = mr * vY;
        const int byEnd = std::min(yBlocksY, byStart + vY);
        for (int by = byStart; by < byEnd; ++by) {
          const int bv = by - byStart;
          for (int bx = 0; bx < yBlocksX; ++bx) {
            int16_t* blk = coeffBuf.get() + static_cast<size_t>(bv * rowBlocksX + bx) * 64u;
            if (sc.ss == 0) {
              if (sc.ah == 0) {
                const int sym = sc.decodeHuff(io, sc.tabs[sc.dcTabIdx[0]]);
                const int diff = ScanState::extendSign(sc.getBits(io, sym & 0x0F), sym & 0x0F);
                sc.dcPred[0] = static_cast<int16_t>(sc.dcPred[0] + diff);
                blk[0] = static_cast<int16_t>(sc.dcPred[0] << sc.al);
              } else {
                if (sc.getBit(io)) blk[0] |= static_cast<int16_t>(1 << sc.al);
              }
            } else {
              if (sc.ah == 0) {
                decodeAcFirst(sc, io, blk, sc.tabs[sc.acTabIdx[0]]);
              } else {
                decodeAcRefine(sc, io, blk, sc.tabs[sc.acTabIdx[0]]);
              }
            }
            sc.handleRestart(io);
          }
        }
      }
    }

    // Run 8x8 integer IDCT on all Y-blocks in this MCU row
    const int yBase = mr * stripH;
    const int validH = std::min(stripH, height - yBase);
    const int validBv = (validH + 7) / 8;
    for (int bv = 0; bv < validBv; ++bv) {
      for (int bx = 0; bx < yBlocksX; ++bx) {
        const int16_t* blk = coeffBuf.get() + static_cast<size_t>(bv * rowBlocksX + bx) * 64u;
        uint8_t* dst = grayStrip.get() + static_cast<size_t>(bv * 8) * static_cast<size_t>(stripW) + bx * 8;
        idct8x8(blk, qY, dst, stripW);
      }
    }

    // Pack valid width rows tightly if stripW != width, then deliver strip to caller
    if (stripW != width) {
      for (int r = 1; r < validH; ++r) {
        std::memmove(grayStrip.get() + static_cast<size_t>(r) * static_cast<size_t>(width),
                     grayStrip.get() + static_cast<size_t>(r) * static_cast<size_t>(stripW),
                     static_cast<size_t>(width));
      }
    }
    if (!cb(cbUser, yBase, validH, width, grayStrip.get())) {
      return false;
    }
  }

  return true;
}
