#pragma once

#include <Memory.h>
#include <Print.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>

// Streaming Specialist Image Pipeline for E-Ink:
//   1. Exact 1D-then-1D separable fractional area-averaging (downscale / 1:1)
//      with exact per-row weight normalization, or bilinear interpolation (upscale).
//   2. Cored 5-tap unsharp mask (|diff| > 6 deadzone, 0.75x sharpen) + cleanGray
//      clamping (>= 246 -> 255, <= 12 -> 0) to eliminate paper-background speckle.
//   3. Serpentine Sierra-2-4A error diffusion with exact {0, 85, 170, 255} (2-bit)
//      or {0, 255} (1-bit) quantization and zero bleed on pure black/white.
// Total RAM: ~6.5 KB for a 480px-wide image.
struct SpecialistRowPipeline {
  using RowEmitFn = bool (*)(void* user, int dstY, const uint8_t* levels, int outW);

  static constexpr uint32_t FP_ONE = 1UL << 16;

  int srcW{0};
  int srcH{0};
  int outW{0};
  int outH{0};
  bool oneBit{false};
  bool useDithering{true};
  bool downscaleX{true};
  bool downscaleY{true};
  bool error{false};

  RowEmitFn emitFn{nullptr};
  void* emitUser{nullptr};

  uint32_t scaleX_fp{FP_ONE};
  uint32_t scaleY_fp{FP_ONE};
  uint32_t upStepX_fp{0};
  uint32_t upStepY_fp{0};

  int curOutY{0};
  uint32_t accWeight{0};
  std::unique_ptr<uint16_t[]> hRow;    // [outW], 8.8 fixed-point horizontal average
  std::unique_ptr<uint32_t[]> accRow;  // [outW], vertical area accumulator

  int upPrevSrcY{-1};
  int upNextOutY{0};
  std::unique_ptr<uint8_t[]> upPrevRow;
  std::unique_ptr<uint8_t[]> upCurrRow;
  std::unique_ptr<uint8_t[]> upOutRow;

  int ringHave{0};
  int emitY{0};
  std::unique_ptr<uint8_t[]> rowRing;    // [3 * outW]
  std::unique_ptr<int16_t[]> errCur;     // [outW + 2]
  std::unique_ptr<int16_t[]> errNext;    // [outW + 2]
  std::unique_ptr<uint8_t[]> outLevels;  // [outW]

  static inline uint8_t cleanGray(uint8_t g) {
    if (g >= 246) return 255;
    if (g <= 12) return 0;
    return g;
  }

  static inline uint8_t quantize4Level(int v) {
    if (v < 43) return 0;
    if (v < 128) return 1;
    if (v < 213) return 2;
    return 3;
  }

  static uint32_t interpolationStep(int srcSize, int outSize) {
    if (srcSize <= 1 || outSize <= 1) return 0;
    return (static_cast<uint32_t>(srcSize - 1) << 16) / static_cast<uint32_t>(outSize - 1);
  }

  static uint32_t interpolatedSourceFp(int outIndex, int outSize, int srcSize, uint32_t step) {
    if (srcSize <= 1 || outSize <= 1) return 0;
    if (outIndex >= outSize - 1) return static_cast<uint32_t>(srcSize - 1) << 16;
    return static_cast<uint32_t>(outIndex) * step;
  }

  bool init(int sW, int sH, int oW, int oH, bool isOneBit, bool dithering, RowEmitFn fn, void* user) {
    if (sW <= 0 || sH <= 0 || oW <= 0 || oH <= 0 || !fn) return false;
    srcW = sW;
    srcH = sH;
    outW = oW;
    outH = oH;
    oneBit = isOneBit;
    useDithering = dithering;
    emitFn = fn;
    emitUser = user;
    error = false;

    downscaleX = (sW >= oW);
    downscaleY = (sH >= oH);
    scaleX_fp = downscaleX ? static_cast<uint32_t>((static_cast<uint64_t>(oW) << 16) / static_cast<uint32_t>(sW))
                           : FP_ONE;
    scaleY_fp = downscaleY ? static_cast<uint32_t>((static_cast<uint64_t>(oH) << 16) / static_cast<uint32_t>(sH))
                           : FP_ONE;
    upStepX_fp = interpolationStep(sW, oW);
    upStepY_fp = interpolationStep(sH, oH);

    hRow = makeUniqueNoThrow<uint16_t[]>(oW);
    rowRing = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(3) * oW);
    errCur = makeUniqueNoThrow<int16_t[]>(oW + 2);
    errNext = makeUniqueNoThrow<int16_t[]>(oW + 2);
    outLevels = makeUniqueNoThrow<uint8_t[]>(oW);
    if (!hRow || !rowRing || !errCur || !errNext || !outLevels) return false;

    std::memset(errCur.get(), 0, static_cast<size_t>(oW + 2) * sizeof(int16_t));
    std::memset(errNext.get(), 0, static_cast<size_t>(oW + 2) * sizeof(int16_t));

    if (downscaleY) {
      accRow = makeUniqueNoThrow<uint32_t[]>(oW);
      if (!accRow) return false;
      std::memset(accRow.get(), 0, static_cast<size_t>(oW) * sizeof(uint32_t));
    } else {
      upPrevRow = makeUniqueNoThrow<uint8_t[]>(oW);
      upCurrRow = makeUniqueNoThrow<uint8_t[]>(oW);
      upOutRow = makeUniqueNoThrow<uint8_t[]>(oW);
      if (!upPrevRow || !upCurrRow || !upOutRow) return false;
    }

    curOutY = 0;
    accWeight = 0;
    upPrevSrcY = -1;
    upNextOutY = 0;
    ringHave = 0;
    emitY = 0;
    return true;
  }

  void emitDitheredRow(int dstY, const uint8_t* prevRow, const uint8_t* curRow, const uint8_t* nextRow) {
    if (error) return;
    int16_t* const eCur = errCur.get() + 1;
    int16_t* const eNext = errNext.get() + 1;
    const bool reverse = (dstY & 1) != 0;
    const int dir = reverse ? -1 : 1;
    const bool hasVert = (prevRow != nullptr && nextRow != nullptr);

    for (int i = 0; i < outW; ++i) {
      const int x = reverse ? (outW - 1 - i) : i;

      int c = curRow[x];
      if (hasVert && x > 0 && x < outW - 1) {
        const int blur = (4 * c + prevRow[x] + nextRow[x] + curRow[x - 1] + curRow[x + 1] + 4) >> 3;
        const int diff = c - blur;
        if (diff > 6 || diff < -6) {
          c += (diff * 3) >> 2;
          if (c < 0) c = 0;
          else if (c > 255) c = 255;
        }
      }
      const uint8_t clean = cleanGray(static_cast<uint8_t>(c));

      if (!useDithering) {
        outLevels[x] = oneBit ? static_cast<uint8_t>(clean >= 128 ? 1 : 0) : quantize4Level(clean);
        continue;
      }

      int v = static_cast<int>(clean) + eCur[x];
      if (v < 0) v = 0;
      else if (v > 255) v = 255;

      if (oneBit) {
        const uint8_t bit = (v >= 128) ? 1 : 0;
        if (clean != 0 && clean != 255) {
          int qe = v - (bit ? 255 : 0);
          if (qe > 64) qe = 64;
          else if (qe < -64) qe = -64;
          eCur[x + dir] = static_cast<int16_t>(eCur[x + dir] + (qe >> 1));
          const int q4 = qe >> 2;
          eNext[x - dir] = static_cast<int16_t>(eNext[x - dir] + q4);
          eNext[x] = static_cast<int16_t>(eNext[x] + q4);
        }
        outLevels[x] = bit;
      } else {
        const uint8_t q = quantize4Level(v);
        if (clean != 0 && clean != 255) {
          int qe = v - static_cast<int>(q) * 85;
          if (qe > 48) qe = 48;
          else if (qe < -48) qe = -48;
          eCur[x + dir] = static_cast<int16_t>(eCur[x + dir] + (qe >> 1));
          const int q4 = qe >> 2;
          eNext[x - dir] = static_cast<int16_t>(eNext[x - dir] + q4);
          eNext[x] = static_cast<int16_t>(eNext[x] + q4);
        }
        outLevels[x] = q;
      }
    }

    if (useDithering) {
      std::swap(errCur, errNext);
      std::memset(errNext.get(), 0, static_cast<size_t>(outW + 2) * sizeof(int16_t));
    }

    if (!emitFn(emitUser, dstY, outLevels.get(), outW)) {
      error = true;
    }
  }

  void pushResizedRow(const uint8_t* row, int dstY) {
    if (error || dstY < 0 || dstY >= outH) return;
    uint8_t* dst = rowRing.get() + static_cast<size_t>(dstY % 3) * outW;
    std::memcpy(dst, row, outW);

    if (ringHave == 0) {
      ringHave = 1;
      emitDitheredRow(0, nullptr, dst, nullptr);
      emitY = 1;
    } else if (ringHave == 1) {
      ringHave = 2;
    } else {
      const int y = dstY - 1;
      const uint8_t* prev = rowRing.get() + static_cast<size_t>((y - 1) % 3) * outW;
      const uint8_t* cur = rowRing.get() + static_cast<size_t>(y % 3) * outW;
      const uint8_t* next = rowRing.get() + static_cast<size_t>((y + 1) % 3) * outW;
      emitDitheredRow(y, prev, cur, next);
      emitY = y + 1;
    }
  }

  void resampleHorizontal(const uint8_t* srcRow) {
    if (srcW == outW) {
      for (int x = 0; x < outW; ++x) hRow[x] = static_cast<uint16_t>(srcRow[x]) << 8;
      return;
    }
    if (downscaleX) {
      std::memset(hRow.get(), 0, static_cast<size_t>(outW) * sizeof(uint16_t));
      uint32_t xFP = 0;
      for (int sx = 0; sx < srcW; ++sx) {
        const uint32_t xPos0 = xFP >> 8;
        xFP += scaleX_fp;
        const uint32_t xPos1 = (sx + 1 == srcW) ? (static_cast<uint32_t>(outW) << 8) : (xFP >> 8);
        const int dx0 = static_cast<int>(xPos0 >> 8);
        int dx1 = static_cast<int>((xPos1 - 1u) >> 8);
        if (dx1 >= outW) dx1 = outW - 1;
        const uint32_t pix = srcRow[sx];
        if (dx0 == dx1) {
          hRow[dx0] = static_cast<uint16_t>(hRow[dx0] + pix * (xPos1 - xPos0));
        } else {
          const uint32_t split = static_cast<uint32_t>(dx0 + 1) << 8;
          hRow[dx0] = static_cast<uint16_t>(hRow[dx0] + pix * (split - xPos0));
          hRow[dx1] = static_cast<uint16_t>(hRow[dx1] + pix * (xPos1 - split));
        }
      }
    } else {
      for (int ox = 0; ox < outW; ++ox) {
        const uint32_t srcX_fp = interpolatedSourceFp(ox, outW, srcW, upStepX_fp);
        const int x0 = static_cast<int>(srcX_fp >> 16);
        const int x1 = (x0 + 1 < srcW) ? (x0 + 1) : x0;
        const uint32_t fx = srcX_fp & (FP_ONE - 1);
        const uint32_t val = (srcRow[x0] * (FP_ONE - fx) + srcRow[x1] * fx) >> 8;
        hRow[ox] = static_cast<uint16_t>(val > 65535u ? 65535u : val);
      }
    }
  }

  void finalizeAccRow() {
    if (error || curOutY >= outH) return;
    uint8_t* dst = rowRing.get() + static_cast<size_t>(curOutY % 3) * outW;
    if (accWeight == 256u || accWeight == 0u) {
      for (int x = 0; x < outW; ++x) {
        uint32_t g = (accRow[x] + 32768u) >> 16;
        if (g > 255u) g = 255u;
        dst[x] = static_cast<uint8_t>(g);
        accRow[x] = 0;
      }
    } else {
      const uint32_t denom = accWeight << 8;
      const uint32_t half = denom >> 1;
      for (int x = 0; x < outW; ++x) {
        uint32_t g = (accRow[x] + half) / denom;
        if (g > 255u) g = 255u;
        dst[x] = static_cast<uint8_t>(g);
        accRow[x] = 0;
      }
    }
    accWeight = 0;

    if (ringHave == 0) {
      ringHave = 1;
      emitDitheredRow(0, nullptr, dst, nullptr);
      emitY = 1;
    } else if (ringHave == 1) {
      ringHave = 2;
    } else {
      const int y = curOutY - 1;
      const uint8_t* prev = rowRing.get() + static_cast<size_t>((y - 1) % 3) * outW;
      const uint8_t* cur = rowRing.get() + static_cast<size_t>(y % 3) * outW;
      const uint8_t* next = rowRing.get() + static_cast<size_t>((y + 1) % 3) * outW;
      emitDitheredRow(y, prev, cur, next);
      emitY = y + 1;
    }
    ++curOutY;
  }

  void pushSourceRow(const uint8_t* srcRow, int sy) {
    if (error || sy < 0 || sy >= srcH) return;

    if (srcW == outW && srcH == outH) {
      pushResizedRow(srcRow, sy);
      return;
    }

    resampleHorizontal(srcRow);

    if (downscaleY) {
      const uint32_t yPos0 = (static_cast<uint32_t>(sy) * scaleY_fp) >> 8;
      const uint32_t yPos1 = (sy + 1 == srcH)
                                 ? (static_cast<uint32_t>(outH) << 8)
                                 : ((static_cast<uint32_t>(sy + 1) * scaleY_fp) >> 8);
      const int dy0 = static_cast<int>(yPos0 >> 8);
      int dy1 = static_cast<int>((yPos1 - 1u) >> 8);
      if (dy1 >= outH) dy1 = outH - 1;
      if (dy0 >= outH || dy1 < dy0) return;

      if (dy0 == dy1) {
        const uint32_t wy = yPos1 - yPos0;
        for (int x = 0; x < outW; ++x) accRow[x] += static_cast<uint32_t>(hRow[x]) * wy;
        accWeight += wy;
        if (yPos1 >= (static_cast<uint32_t>(dy0 + 1) << 8)) {
          finalizeAccRow();
        }
      } else {
        const uint32_t split = static_cast<uint32_t>(dy0 + 1) << 8;
        const uint32_t wy0 = split - yPos0;
        const uint32_t wy1 = yPos1 - split;
        for (int x = 0; x < outW; ++x) accRow[x] += static_cast<uint32_t>(hRow[x]) * wy0;
        accWeight += wy0;
        finalizeAccRow();
        for (int x = 0; x < outW; ++x) accRow[x] = static_cast<uint32_t>(hRow[x]) * wy1;
        accWeight = wy1;
        if (yPos1 >= (static_cast<uint32_t>(dy1 + 1) << 8)) {
          finalizeAccRow();
        }
      }
    } else {
      for (int x = 0; x < outW; ++x) {
        uint32_t g = (static_cast<uint32_t>(hRow[x]) + 128u) >> 8;
        upCurrRow[x] = static_cast<uint8_t>(g > 255u ? 255u : g);
      }
      if (upPrevSrcY < 0) {
        std::swap(upPrevRow, upCurrRow);
        upPrevSrcY = sy;
        if (srcH <= 1) {
          while (upNextOutY < outH) pushResizedRow(upPrevRow.get(), upNextOutY++);
        }
        return;
      }
      while (upNextOutY < outH) {
        const uint32_t srcY_fp = interpolatedSourceFp(upNextOutY, outH, srcH, upStepY_fp);
        const int y0 = static_cast<int>(srcY_fp >> 16);
        const int y1 = (y0 + 1 < srcH) ? (y0 + 1) : y0;
        if (y1 > sy) break;
        const uint8_t* r0 = (y0 == sy) ? upCurrRow.get() : upPrevRow.get();
        const uint8_t* r1 = (y1 == sy) ? upCurrRow.get() : upPrevRow.get();
        const uint32_t fy = srcY_fp & (FP_ONE - 1);
        const uint32_t invFy = FP_ONE - fy;
        for (int x = 0; x < outW; ++x) {
          upOutRow[x] = static_cast<uint8_t>((r0[x] * invFy + r1[x] * fy) >> 16);
        }
        pushResizedRow(upOutRow.get(), upNextOutY++);
      }
      std::swap(upPrevRow, upCurrRow);
      upPrevSrcY = sy;
    }
  }

  void finish() {
    if (error) return;
    if (!downscaleY) {
      if (upPrevSrcY < 0) {
        error = true;
        return;
      }
      while (upNextOutY < outH) pushResizedRow(upPrevRow.get(), upNextOutY++);
    } else {
      while (curOutY < outH) finalizeAccRow();
    }
    if (emitY < outH) {
      const int lastY = outH - 1;
      const uint8_t* cur = rowRing.get() + static_cast<size_t>(lastY % 3) * outW;
      emitDitheredRow(lastY, nullptr, cur, nullptr);
      emitY = outH;
    }
  }
};

// Sink adapter that writes 1-bit or 2-bit BMP header + packed rows from SpecialistRowPipeline.
struct SpecialistBmpSink {
  Print* bmpOut{nullptr};
  int outW{0};
  int outH{0};
  int bytesPerRow{0};
  bool oneBit{false};
  bool topDown{true};
  bool headerWritten{false};
  uint8_t rowsSinceYield{0};
  std::unique_ptr<uint8_t[]> bmpRow;

  static bool writeLE(Print& out, uint32_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) {
      if (out.write(static_cast<uint8_t>(value >> (8 * i))) != 1) return false;
    }
    return true;
  }

  bool writeHeader() {
    const uint32_t bpp = oneBit ? 1u : 2u;
    const uint32_t colors = 1u << bpp;
    const uint32_t headerSize = 54u + colors * 4u;
    const uint32_t imageSize = static_cast<uint32_t>(bytesPerRow) * static_cast<uint32_t>(outH);
    if (bmpOut->write('B') != 1 || bmpOut->write('M') != 1 || !writeLE(*bmpOut, headerSize + imageSize, 4) ||
        !writeLE(*bmpOut, 0, 4) || !writeLE(*bmpOut, headerSize, 4) || !writeLE(*bmpOut, 40, 4) ||
        !writeLE(*bmpOut, static_cast<uint32_t>(outW), 4) ||
        !writeLE(*bmpOut, static_cast<uint32_t>(topDown ? -outH : outH), 4) || !writeLE(*bmpOut, 1, 2) ||
        !writeLE(*bmpOut, bpp, 2) || !writeLE(*bmpOut, 0, 4) || !writeLE(*bmpOut, imageSize, 4) ||
        !writeLE(*bmpOut, 2835, 4) || !writeLE(*bmpOut, 2835, 4) || !writeLE(*bmpOut, colors, 4) ||
        !writeLE(*bmpOut, colors, 4)) {
      return false;
    }
    for (uint32_t i = 0; i < colors; ++i) {
      const uint32_t gray = i * (oneBit ? 255u : 85u);
      if (!writeLE(*bmpOut, gray | (gray << 8) | (gray << 16), 4)) return false;
    }
    return true;
  }

  bool init(Print* out, int w, int h, bool isOneBit, bool isTopDown = true) {
    if (!out || w <= 0 || h <= 0) return false;
    bmpOut = out;
    outW = w;
    outH = h;
    oneBit = isOneBit;
    topDown = isTopDown;
    headerWritten = false;
    rowsSinceYield = 0;
    bytesPerRow = oneBit ? ((w + 31) / 32 * 4) : ((w * 2 + 31) / 32 * 4);
    bmpRow = makeUniqueNoThrow<uint8_t[]>(bytesPerRow);
    return bmpRow != nullptr;
  }

  static bool emitCallback(void* user, int /*dstY*/, const uint8_t* levels, int w) {
    auto* s = reinterpret_cast<SpecialistBmpSink*>(user);
    if (!s || !s->bmpOut) return false;
    if (!s->headerWritten) {
      if (!s->writeHeader()) return false;
      s->headerWritten = true;
    }
    std::memset(s->bmpRow.get(), 0, s->bytesPerRow);
    if (s->oneBit) {
      for (int x = 0; x < w; ++x) {
        if (levels[x]) s->bmpRow[x >> 3] |= static_cast<uint8_t>(1u << (7 - (x & 7)));
      }
    } else {
      for (int x = 0; x < w; ++x) {
        s->bmpRow[(x * 2) >> 3] |= static_cast<uint8_t>(levels[x] << (6 - ((x * 2) & 7)));
      }
    }
    if (s->bmpOut->write(s->bmpRow.get(), s->bytesPerRow) != static_cast<size_t>(s->bytesPerRow)) {
      return false;
    }
    if (++s->rowsSinceYield >= 8) {
      s->rowsSinceYield = 0;
      vTaskDelay(1);
    }
    return true;
  }
};
