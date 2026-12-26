#include "JpegToFramebufferConverter.h"

#include <BufferedFile.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <JPEGDEC.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <new>

#include "DirectPixelWriter.h"
#include "DitherUtils.h"
#include "PixelCache.h"
#include <ProgressiveJpegDecoder.h>

namespace {

// Context struct passed through JPEGDEC callbacks to avoid global mutable state.
// The draw callback receives this via pDraw->pUser (set by setUserPointer()).
// The file I/O callbacks receive the HalFile* via pFile->fHandle (set by jpegOpen()).
struct JpegContext {
  GfxRenderer* renderer{nullptr};
  const RenderConfig* config{nullptr};
  int screenWidth{0};
  int screenHeight{0};

  // Visible source dimensions after JPEGDEC's built-in scaling
  int scaledSrcWidth{0};
  int scaledSrcHeight{0};
  int cropLeft{0};
  int cropTop{0};

  // Final output dimensions
  int dstWidth{0};
  int dstHeight{0};

  // Fine scale in 16.16 fixed-point (ESP32-C3 has no FPU).
  // X and Y axes use separate scale factors: the aspect ratio of the output (dstWidth/dstHeight)
  // may differ from the source (srcWidth/srcHeight) due to integer rounding of displayHeight.
  // Using a single (X-based) scale for both axes causes the wrong srcRow to be skipped
  // during nearest-neighbor downscaling, potentially losing critical image content.
  int32_t fineScaleFPX{1 << 16};  // X: src -> dst column mapping
  int32_t invScaleFPX{1 << 16};   // X: dst -> src column mapping
  int32_t fineScaleFPY{1 << 16};  // Y: src -> dst row mapping
  int32_t invScaleFPY{1 << 16};   // Y: dst -> src row mapping

  PixelCache cache;
  bool caching{false};

  // Optional streaming Specialist Pipeline (exact separable area-average +
  // cored 5-tap unsharp + serpentine Sierra-2-4A error diffusion).
  // Active for downscale / 1:1 decodes when temporary strip heap is available;
  // falls back to stateless bilinear/Bayer path on upscale or OOM.
  struct SpecialistPipeline {
    bool active{false};
    int dstW{0};
    int dstH{0};
    int bandSlots{0};
    int bandMask{0};
    int nextFinalizeY{0};
    int unsharpHave{0};  // rows buffered in 3-row ring (0..3)
    int unsharpEmitY{0}; // next dstY to sharpen & dither
    DirectPixelWriter pw;

    std::unique_ptr<uint16_t[]> bandSum;    // [bandSlots * dstW], exact 8.8 area accumulators
    std::unique_ptr<uint8_t[]> rowRing;     // [3 * dstW], rolling prev/cur/next rows for 5-tap unsharp
    std::unique_ptr<int16_t[]> errCur;      // [dstW + 2], padded Sierra-2-4A current-row error
    std::unique_ptr<int16_t[]> errNext;     // [dstW + 2], padded Sierra-2-4A next-row error

    bool init(int w, int h, int32_t fineScaleFPY, GfxRenderer& renderer) {
      if (w <= 0 || h <= 0 || w > 800) return false;
      const int needed = static_cast<int>(((static_cast<int64_t>(16) * fineScaleFPY) >> 16) + 4);
      int slots = 16;
      while (slots < needed) slots <<= 1;
      const size_t bandBytes = static_cast<size_t>(slots) * static_cast<size_t>(w) * sizeof(uint16_t);
      const size_t ringBytes = static_cast<size_t>(3) * static_cast<size_t>(w);
      const size_t errStride = static_cast<size_t>(w + 2);
      const size_t errBytes = static_cast<size_t>(2) * errStride * sizeof(int16_t);
      const size_t totalBytes = bandBytes + ringBytes + errBytes;
      if (ESP.getFreeHeap() < totalBytes + 32 * 1024 || ESP.getMaxAllocHeap() < bandBytes + 8 * 1024) {
        return false;
      }
      bandSum = makeUniqueNoThrow<uint16_t[]>(static_cast<size_t>(slots) * static_cast<size_t>(w));
      rowRing = makeUniqueNoThrow<uint8_t[]>(ringBytes);
      errCur = makeUniqueNoThrow<int16_t[]>(errStride);
      errNext = makeUniqueNoThrow<int16_t[]>(errStride);
      if (!bandSum || !rowRing || !errCur || !errNext) {
        bandSum.reset();
        rowRing.reset();
        errCur.reset();
        errNext.reset();
        return false;
      }
      std::memset(bandSum.get(), 0, bandBytes);
      std::memset(errCur.get(), 0, errStride * sizeof(int16_t));
      std::memset(errNext.get(), 0, errStride * sizeof(int16_t));
      pw.init(renderer);
      dstW = w;
      dstH = h;
      bandSlots = slots;
      bandMask = slots - 1;
      nextFinalizeY = 0;
      unsharpHave = 0;
      unsharpEmitY = 0;
      active = true;
      return true;
    }
  } specialist;

  uint32_t lastYieldMs{0};  // throttle state for yieldDuringDecode()
};

// Buffered file handle for JPEGDEC: prevents SdFat's single 512 B sector cache
// from thrashing between JPEG reads and streamed .pxc cache writes.
struct JpegFileHandle {
  HalFile file;
  std::unique_ptr<serialization::BufferedFileReader> reader;
};

static inline uint8_t cleanGray(uint8_t g) {
  // Clamp faint JPEG compression ringing on white paper backgrounds to pure
  // white (and near-black to pure black) so dithering doesn't speckle.
  if (g >= 246) return 255;
  if (g <= 12) return 0;
  return g;
}

// File I/O callbacks use pFile->fHandle to access the JpegFileHandle*,
// avoiding the need for global file state.
void* jpegOpen(const char* filename, int32_t* size) {
  // JPEGDEC releases this handle through jpegClose().
  auto* h = new (std::nothrow) JpegFileHandle();
  if (!h) {
    LOG_ERR("JPG", "OOM: JPEG file handle");
    return nullptr;
  }
  if (!Storage.openFileForRead("JPG", std::string(filename), h->file)) {
    delete h;
    return nullptr;
  }
  *size = h->file.size();
  h->reader = makeUniqueNoThrow<serialization::BufferedFileReader>(h->file, 4096);
  return h;
}

void jpegClose(void* handle) {
  auto* h = reinterpret_cast<JpegFileHandle*>(handle);
  if (h) {
    h->reader.reset();
    h->file.close();
    delete h;
  }
}

// JPEGDEC tracks file position via pFile->iPos internally (e.g. JPEGGetMoreData
// checks iPos < iSize to decide whether more data is available). The callbacks
// MUST maintain iPos to match the actual file position, otherwise progressive
// JPEGs with large headers fail during parsing.
int32_t jpegRead(JPEGFILE* pFile, uint8_t* pBuf, int32_t len) {
  auto* h = reinterpret_cast<JpegFileHandle*>(pFile->fHandle);
  if (!h || len <= 0) return 0;
  int32_t bytesRead = h->reader ? static_cast<int32_t>(h->reader->read(pBuf, static_cast<size_t>(len)))
                                : static_cast<int32_t>(h->file.read(pBuf, static_cast<size_t>(len)));
  if (bytesRead < 0) return 0;
  pFile->iPos += bytesRead;
  return bytesRead;
}

int32_t jpegSeek(JPEGFILE* pFile, int32_t pos) {
  auto* h = reinterpret_cast<JpegFileHandle*>(pFile->fHandle);
  if (!h) return -1;
  const bool ok = h->reader ? h->reader->seek(static_cast<size_t>(pos)) : h->file.seek(static_cast<size_t>(pos));
  if (!ok) return -1;
  pFile->iPos = pos;
  return pos;
}

// JPEGDEC object is ~17 KB due to internal decode buffers.
// Heap-allocate on demand so memory is only used during active decode.
constexpr size_t JPEG_DECODER_APPROX_SIZE = 20 * 1024;
constexpr size_t MIN_FREE_HEAP_FOR_JPEG = JPEG_DECODER_APPROX_SIZE + 16 * 1024;

// Choose JPEGDEC's built-in scale factor for coarse downscaling.
// Strict power-of-two thresholds guarantee we never upscale a truncated IDCT.
int chooseJpegScale(float targetScale, int& jpegScaleOption) {
  if (targetScale <= 0.125f) {
    jpegScaleOption = JPEG_SCALE_EIGHTH;
    return 8;
  }
  if (targetScale <= 0.25f) {
    jpegScaleOption = JPEG_SCALE_QUARTER;
    return 4;
  }
  if (targetScale <= 0.50f) {
    jpegScaleOption = JPEG_SCALE_HALF;
    return 2;
  }
  jpegScaleOption = 0;
  return 1;
}

// Fixed-point 16.16 arithmetic avoids software float emulation on ESP32-C3 (no FPU).
constexpr int FP_SHIFT = 16;
constexpr int32_t FP_ONE = 1 << FP_SHIFT;
constexpr int32_t FP_MASK = FP_ONE - 1;

// Emit one sharpened & serpentine Sierra-2-4A dithered row to framebuffer + cache.
static void emitSpecialistRow(JpegContext* ctx, int dstY, const uint8_t* prevRow, const uint8_t* curRow,
                              const uint8_t* nextRow) {
  auto& sp = ctx->specialist;
  const int w = sp.dstW;
  const int cfgX = ctx->config->x;
  const int cfgY = ctx->config->y;
  const int outY = cfgY + dstY;
  const bool inScreenY = (outY >= 0 && outY < ctx->screenHeight);
  const int screenW = ctx->screenWidth;
  const bool useDithering = ctx->config->useDithering;

  if (inScreenY) {
    sp.pw.beginRow(outY);
  }

  bool caching = ctx->caching;
  DirectCacheWriter cw;
  if (caching) {
    // Only flush the cache band to SD when the current band is full (not every row!).
    if (dstY >= ctx->cache.bandStart + ctx->cache.bandRows && !ctx->cache.advanceTo(dstY)) {
      caching = false;
      ctx->caching = false;
    } else {
      cw.init(ctx->cache.buffer, ctx->cache.bytesPerRow, ctx->cache.bandRows, ctx->cache.originX);
      cw.beginRow(outY, cfgY + ctx->cache.bandStart);
    }
  }

  // +1 offset gives 1-element sentinel padding on both left and right edges (zero bounds checks).
  int16_t* const errCur = sp.errCur.get() + 1;
  int16_t* const errNext = sp.errNext.get() + 1;
  const bool reverse = (dstY & 1) != 0;
  const int dir = reverse ? -1 : 1;
  const bool hasVert = (prevRow != nullptr && nextRow != nullptr);

  for (int i = 0; i < w; ++i) {
    const int x = reverse ? (w - 1 - i) : i;

    // Cored 5-tap unsharp mask (|diff| > 6 deadzone, 0.75x sharpen via pure shifts).
    int c = curRow[x];
    if (hasVert && x > 0 && x < w - 1) {
      const int blur = (4 * c + prevRow[x] + nextRow[x] + curRow[x - 1] + curRow[x + 1] + 4) >> 3;
      const int diff = c - blur;
      if (diff > 6 || diff < -6) {
        c += (diff * 3) >> 2;
        if (c < 0) c = 0;
        else if (c > 255) c = 255;
      }
    }
    const uint8_t clean = cleanGray(static_cast<uint8_t>(c));

    uint8_t q;
    if (useDithering) {
      int v = static_cast<int>(clean) + errCur[x];
      if (v < 0) v = 0;
      else if (v > 255) v = 255;
      q = quantize4Level(v);
      // Zero error bleed on pure paper white (255) and pure black (0) strokes.
      if (clean != 0 && clean != 255) {
        int qe = v - static_cast<int>(q) * 85;
        if (qe > 48) qe = 48;
        else if (qe < -48) qe = -48;
        errCur[x + dir] = static_cast<int16_t>(errCur[x + dir] + (qe >> 1));
        const int q4 = qe >> 2;
        errNext[x - dir] = static_cast<int16_t>(errNext[x - dir] + q4);
        errNext[x] = static_cast<int16_t>(errNext[x] + q4);
      }
    } else {
      q = quantize4Level(clean);
    }

    const int outX = cfgX + x;
    if (inScreenY && static_cast<unsigned>(outX) < static_cast<unsigned>(screenW)) {
      sp.pw.writePixel(outX, q);
    }
    if (caching) {
      cw.writePixel(outX, q);
    }
  }

  // Rotate error buffers for the next row.
  std::swap(sp.errCur, sp.errNext);
  std::memset(sp.errNext.get(), 0, static_cast<size_t>(w + 2) * sizeof(int16_t));
}

// Push one completed area-averaged row into the 3-row unsharp ring and emit ready rows.
static void pushSpecialistAreaRow(JpegContext* ctx, int dstY) {
  auto& sp = ctx->specialist;
  const int w = sp.dstW;
  const int slot = dstY & sp.bandMask;
  uint16_t* acc = sp.bandSum.get() + static_cast<size_t>(slot) * static_cast<size_t>(w);
  uint8_t* dstRow = sp.rowRing.get() + static_cast<size_t>(dstY % 3) * static_cast<size_t>(w);

  for (int x = 0; x < w; ++x) {
    int g = (static_cast<int>(acc[x]) + 128) >> 8;
    if (g > 255) g = 255;
    dstRow[x] = static_cast<uint8_t>(g);
    acc[x] = 0;
  }

  if (sp.unsharpHave == 0) {
    sp.unsharpHave = 1;
    // Row 0 has no previous row; emit it immediately without vertical unsharp.
    emitSpecialistRow(ctx, 0, nullptr, dstRow, nullptr);
    sp.unsharpEmitY = 1;
  } else if (sp.unsharpHave == 1) {
    sp.unsharpHave = 2;
  } else {
    // We now have rows (dstY - 2), (dstY - 1), dstY -> sharpen & emit (dstY - 1).
    const int emitY = dstY - 1;
    const uint8_t* prev = sp.rowRing.get() + static_cast<size_t>((emitY - 1) % 3) * static_cast<size_t>(w);
    const uint8_t* cur = sp.rowRing.get() + static_cast<size_t>(emitY % 3) * static_cast<size_t>(w);
    const uint8_t* next = sp.rowRing.get() + static_cast<size_t>((emitY + 1) % 3) * static_cast<size_t>(w);
    emitSpecialistRow(ctx, emitY, prev, cur, next);
    sp.unsharpEmitY = emitY + 1;
  }
}

static void flushSpecialistUpTo(JpegContext* ctx, int limitY) {
  auto& sp = ctx->specialist;
  while (sp.nextFinalizeY < limitY && sp.nextFinalizeY < sp.dstH) {
    pushSpecialistAreaRow(ctx, sp.nextFinalizeY);
    ++sp.nextFinalizeY;
  }
}

static void finishSpecialist(JpegContext* ctx) {
  auto& sp = ctx->specialist;
  if (!sp.active) return;
  flushSpecialistUpTo(ctx, sp.dstH);
  // Emit the final row (which has no nextRow) if dstH >= 2.
  if (sp.unsharpEmitY < sp.dstH) {
    const int lastY = sp.dstH - 1;
    const uint8_t* cur = sp.rowRing.get() + static_cast<size_t>(lastY % 3) * static_cast<size_t>(sp.dstW);
    emitSpecialistRow(ctx, lastY, nullptr, cur, nullptr);
    sp.unsharpEmitY = sp.dstH;
  }
}

int jpegDrawCallback(JPEGDRAW* pDraw) {
  JpegContext* ctx = reinterpret_cast<JpegContext*>(pDraw->pUser);
  if (!ctx || !ctx->config || !ctx->renderer) return 0;

  ImageToFramebufferDecoder::yieldDuringDecode(ctx->lastYieldMs);

  // In EIGHT_BIT_GRAYSCALE mode, pPixels contains 8-bit grayscale values
  // Buffer is densely packed: stride = pDraw->iWidth, valid columns = pDraw->iWidthUsed
  uint8_t* pixels = reinterpret_cast<uint8_t*>(pDraw->pPixels);
  const int stride = pDraw->iWidth;
  const int validW = pDraw->iWidthUsed;
  const int blockH = pDraw->iHeight;

  if (stride <= 0 || blockH <= 0 || validW <= 0) return 1;

  const bool useDithering = ctx->config->useDithering;
  bool caching = ctx->caching;
  const int32_t fineScaleFPX = ctx->fineScaleFPX;
  const int32_t invScaleFPX = ctx->invScaleFPX;
  const int32_t fineScaleFPY = ctx->fineScaleFPY;
  const int32_t invScaleFPY = ctx->invScaleFPY;
  GfxRenderer& renderer = *ctx->renderer;
  const int cfgX = ctx->config->x;
  const int cfgY = ctx->config->y;
  const int blockX = pDraw->x - ctx->cropLeft;
  const int blockY = pDraw->y - ctx->cropTop;

  // === Streaming Specialist Pipeline (fast 32-bit separable fractional area-average) ===
  if (ctx->specialist.active) {
    auto& sp = ctx->specialist;
    const int srcY0 = std::max(0, blockY);
    const int srcY1 = std::min(ctx->scaledSrcHeight, blockY + blockH);
    const int srcX0 = std::max(0, blockX);
    const int srcX1 = std::min(ctx->scaledSrcWidth, blockX + validW);
    if (srcY0 >= srcY1 || srcX0 >= srcX1) return 1;

    // Finalize any dstY rows whose last contributing source row is strictly above srcY0.
    const uint32_t scaleX = static_cast<uint32_t>(fineScaleFPX);
    const uint32_t scaleY = static_cast<uint32_t>(fineScaleFPY);
    uint32_t yFP = static_cast<uint32_t>(srcY0) * scaleY;
    flushSpecialistUpTo(ctx, static_cast<int>(yFP >> 16));

    const int dstW = sp.dstW;
    const int dstH = sp.dstH;
    const int scaledW = ctx->scaledSrcWidth;
    const int scaledH = ctx->scaledSrcHeight;
    const uint32_t xFPStart = static_cast<uint32_t>(srcX0) * scaleX;
    const int dxBase = static_cast<int>(xFPStart >> 16);
    const uint32_t xPosLast = (srcX1 == scaledW)
                                  ? (static_cast<uint32_t>(dstW) << 8)
                                  : ((static_cast<uint32_t>(srcX1) * scaleX) >> 8);
    const int dxMax = std::min(dstW - 1, static_cast<int>((xPosLast - 1u) >> 8));
    const int hCount = dxMax - dxBase + 1;
    if (hCount <= 0) return 1;

    // Fast path: 1D horizontal reduction into a tiny stack buffer (all JPEG MCUs have hCount <= 32).
    if (hCount <= 32) {
      uint32_t hSum[32];
      for (int sy = srcY0; sy < srcY1; ++sy) {
        const uint32_t yPos0 = yFP >> 8;
        yFP += scaleY;
        const uint32_t yPos1 = (sy + 1 == scaledH) ? (static_cast<uint32_t>(dstH) << 8) : (yFP >> 8);
        const int dy0 = static_cast<int>(yPos0 >> 8);
        int dy1 = static_cast<int>((yPos1 - 1u) >> 8);
        if (dy1 >= dstH) dy1 = dstH - 1;
        if (dy0 >= dstH || dy1 < dy0) continue;

        std::memset(hSum, 0, static_cast<size_t>(hCount) * sizeof(uint32_t));
        const uint8_t* const sRow = &pixels[(sy - blockY) * stride];
        uint32_t xFP = xFPStart;
        for (int sx = srcX0; sx < srcX1; ++sx) {
          const uint32_t xPos0 = xFP >> 8;
          xFP += scaleX;
          const uint32_t xPos1 = (sx + 1 == scaledW) ? (static_cast<uint32_t>(dstW) << 8) : (xFP >> 8);
          const int dx0 = static_cast<int>(xPos0 >> 8);
          int dx1 = static_cast<int>((xPos1 - 1u) >> 8);
          if (dx1 >= dstW) dx1 = dstW - 1;
          const uint32_t pix = sRow[sx - blockX];
          if (dx0 == dx1) {
            hSum[dx0 - dxBase] += pix * (xPos1 - xPos0);
          } else {
            const uint32_t split = static_cast<uint32_t>(dx0 + 1) << 8;
            hSum[dx0 - dxBase] += pix * (split - xPos0);
            hSum[dx1 - dxBase] += pix * (xPos1 - split);
          }
        }

        // Accumulate horizontally reduced strip into 1 (or at most 2) destination rows.
        for (int dy = dy0; dy <= dy1; ++dy) {
          const uint32_t wy = std::min(static_cast<uint32_t>(dy + 1) << 8, yPos1) -
                              std::max(static_cast<uint32_t>(dy) << 8, yPos0);
          if (wy == 0) continue;
          uint16_t* const dstAcc =
              sp.bandSum.get() + static_cast<size_t>(dy & sp.bandMask) * static_cast<size_t>(dstW) + dxBase;
          for (int i = 0; i < hCount; ++i) {
            const uint32_t hs = hSum[i];
            if (hs != 0) {
              const uint32_t sum = static_cast<uint32_t>(dstAcc[i]) + ((hs * wy + 128u) >> 8);
              dstAcc[i] = static_cast<uint16_t>(sum > 65535u ? 65535u : sum);
            }
          }
        }
      }
      return 1;
    }

    // Fallback for unusually wide decode strips (> 32 dst cols).
    for (int sy = srcY0; sy < srcY1; ++sy) {
      const uint32_t yPos0 = yFP >> 8;
      yFP += scaleY;
      const uint32_t yPos1 = (sy + 1 == scaledH) ? (static_cast<uint32_t>(dstH) << 8) : (yFP >> 8);
      const int dy0 = static_cast<int>(yPos0 >> 8);
      int dy1 = static_cast<int>((yPos1 - 1u) >> 8);
      if (dy1 >= dstH) dy1 = dstH - 1;
      if (dy0 >= dstH || dy1 < dy0) continue;
      const uint8_t* const sRow = &pixels[(sy - blockY) * stride];
      for (int dy = dy0; dy <= dy1; ++dy) {
        const uint32_t wy = std::min(static_cast<uint32_t>(dy + 1) << 8, yPos1) -
                            std::max(static_cast<uint32_t>(dy) << 8, yPos0);
        if (wy == 0) continue;
        uint16_t* const dstAcc =
            sp.bandSum.get() + static_cast<size_t>(dy & sp.bandMask) * static_cast<size_t>(dstW);
        uint32_t xFP = xFPStart;
        for (int sx = srcX0; sx < srcX1; ++sx) {
          const uint32_t xPos0 = xFP >> 8;
          xFP += scaleX;
          const uint32_t xPos1 = (sx + 1 == scaledW) ? (static_cast<uint32_t>(dstW) << 8) : (xFP >> 8);
          const int dx0 = static_cast<int>(xPos0 >> 8);
          int dx1 = static_cast<int>((xPos1 - 1u) >> 8);
          if (dx1 >= dstW) dx1 = dstW - 1;
          const uint32_t pix = sRow[sx - blockX];
          if (dx0 == dx1) {
            const uint32_t sum = static_cast<uint32_t>(dstAcc[dx0]) + ((pix * (xPos1 - xPos0) * wy + 128u) >> 8);
            dstAcc[dx0] = static_cast<uint16_t>(sum > 65535u ? 65535u : sum);
          } else {
            const uint32_t split = static_cast<uint32_t>(dx0 + 1) << 8;
            const uint32_t s0 = static_cast<uint32_t>(dstAcc[dx0]) + ((pix * (split - xPos0) * wy + 128u) >> 8);
            const uint32_t s1 = static_cast<uint32_t>(dstAcc[dx1]) + ((pix * (xPos1 - split) * wy + 128u) >> 8);
            dstAcc[dx0] = static_cast<uint16_t>(s0 > 65535u ? 65535u : s0);
            dstAcc[dx1] = static_cast<uint16_t>(s1 > 65535u ? 65535u : s1);
          }
        }
      }
    }
    return 1;
  }

  // Determine destination pixel range covered by this source block
  const int srcYEnd = blockY + blockH;
  const int srcXEnd = blockX + validW;

  int dstYStart = (int)((int64_t)blockY * fineScaleFPY >> FP_SHIFT);
  int dstYEnd = (srcYEnd >= ctx->scaledSrcHeight) ? ctx->dstHeight : (int)((int64_t)srcYEnd * fineScaleFPY >> FP_SHIFT);
  int dstXStart = (int)((int64_t)blockX * fineScaleFPX >> FP_SHIFT);
  int dstXEnd = (srcXEnd >= ctx->scaledSrcWidth) ? ctx->dstWidth : (int)((int64_t)srcXEnd * fineScaleFPX >> FP_SHIFT);

  // Pre-clamp destination ranges to screen bounds (eliminates per-pixel screen checks)
  int clampYMax = ctx->dstHeight;
  if (ctx->screenHeight - cfgY < clampYMax) clampYMax = ctx->screenHeight - cfgY;
  if (dstYStart < -cfgY) dstYStart = -cfgY;
  if (dstYEnd > clampYMax) dstYEnd = clampYMax;

  int clampXMax = ctx->dstWidth;
  if (ctx->screenWidth - cfgX < clampXMax) clampXMax = ctx->screenWidth - cfgX;
  if (dstXStart < -cfgX) dstXStart = -cfgX;
  if (dstXEnd > clampXMax) dstXEnd = clampXMax;

  if (dstYStart >= dstYEnd || dstXStart >= dstXEnd) return 1;

  // Pre-compute orientation and render-mode state once per callback invocation
  DirectPixelWriter pw;
  pw.init(renderer);

  // The cache streams to disk one MCU-row band at a time. Flushing rows below
  // this block (raster order guarantees they are final) repositions the band;
  // cacheOriginY then maps screen rows to the band-local buffer rows. If a flush
  // write fails, stop caching for the rest of this decode (and let finalize drop
  // the partial file) rather than writing past the band buffer.
  DirectCacheWriter cw;
  int cacheOriginY = 0;
  if (caching) {
    if (!ctx->cache.advanceTo(dstYStart)) {
      caching = false;
      ctx->caching = false;
    } else {
      cw.init(ctx->cache.buffer, ctx->cache.bytesPerRow, ctx->cache.bandRows, ctx->cache.originX);
      cacheOriginY = ctx->config->y + ctx->cache.bandStart;
    }
  }

  // === 1:1 fast path: no scaling math ===
  if (fineScaleFPX == FP_ONE && fineScaleFPY == FP_ONE) {
    for (int dstY = dstYStart; dstY < dstYEnd; dstY++) {
      const int outY = cfgY + dstY;
      pw.beginRow(outY);
      if (caching) cw.beginRow(outY, cacheOriginY);
      const uint8_t* row = &pixels[(dstY - blockY) * stride];
      for (int dstX = dstXStart; dstX < dstXEnd; dstX++) {
        const int outX = cfgX + dstX;
        const uint8_t gray = cleanGray(row[dstX - blockX]);
        uint8_t dithered;
        if (useDithering) {
          dithered = applyBayerDither4Level(gray, outX, outY);
        } else {
          dithered = gray / 85;
          if (dithered > 3) dithered = 3;
        }
        pw.writePixel(outX, dithered);
        if (caching) cw.writePixel(outX, dithered);
      }
    }
    return 1;
  }

  // === Bilinear interpolation (upscale: fineScale > 1.0) ===
  // Smooths block boundaries that would otherwise create visible banding
  // on progressive JPEG DC-only decode (1/8 resolution upscaled to target).
  if (fineScaleFPX > FP_ONE && fineScaleFPY > FP_ONE) {
    // Pre-compute safe X range where lx0 and lx0+1 are both in [0, validW-1].
    // Only the left/right edge pixels (typically 0-2 and 1-8 respectively) need clamping.
    int safeXStart = (int)(((int64_t)blockX * fineScaleFPX + FP_MASK) >> FP_SHIFT);
    int safeXEnd = (int)((int64_t)(blockX + validW - 1) * fineScaleFPX >> FP_SHIFT);
    if (safeXStart < dstXStart) safeXStart = dstXStart;
    if (safeXEnd > dstXEnd) safeXEnd = dstXEnd;
    if (safeXStart > safeXEnd) safeXEnd = safeXStart;

    for (int dstY = dstYStart; dstY < dstYEnd; dstY++) {
      const int outY = cfgY + dstY;
      pw.beginRow(outY);
      if (caching) cw.beginRow(outY, cacheOriginY);
      const int32_t srcFyFP = dstY * invScaleFPY;
      const int32_t fy = srcFyFP & FP_MASK;
      const int32_t fyInv = FP_ONE - fy;
      int ly0 = (srcFyFP >> FP_SHIFT) - blockY;
      int ly1 = ly0 + 1;
      if (ly0 < 0) ly0 = 0;
      if (ly0 >= blockH) ly0 = blockH - 1;
      if (ly1 >= blockH) ly1 = blockH - 1;

      const uint8_t* row0 = &pixels[ly0 * stride];
      const uint8_t* row1 = &pixels[ly1 * stride];

      // Left edge (with X boundary clamping)
      for (int dstX = dstXStart; dstX < safeXStart; dstX++) {
        const int outX = cfgX + dstX;
        const int32_t srcFxFP = dstX * invScaleFPX;
        const int32_t fx = srcFxFP & FP_MASK;
        const int32_t fxInv = FP_ONE - fx;
        int lx0 = (srcFxFP >> FP_SHIFT) - blockX;
        int lx1 = lx0 + 1;
        if (lx0 < 0) lx0 = 0;
        if (lx1 < 0) lx1 = 0;
        if (lx0 >= validW) lx0 = validW - 1;
        if (lx1 >= validW) lx1 = validW - 1;

        int top = ((int)row0[lx0] * fxInv + (int)row0[lx1] * fx) >> FP_SHIFT;
        int bot = ((int)row1[lx0] * fxInv + (int)row1[lx1] * fx) >> FP_SHIFT;
        uint8_t gray = (uint8_t)((top * fyInv + bot * fy) >> FP_SHIFT);

        uint8_t dithered;
        if (useDithering) {
          dithered = applyBayerDither4Level(gray, outX, outY);
        } else {
          dithered = gray / 85;
          if (dithered > 3) dithered = 3;
        }
        pw.writePixel(outX, dithered);
        if (caching) cw.writePixel(outX, dithered);
      }

      // Interior (no X boundary checks — lx0 and lx0+1 guaranteed in bounds)
      for (int dstX = safeXStart; dstX < safeXEnd; dstX++) {
        const int outX = cfgX + dstX;
        const int32_t srcFxFP = dstX * invScaleFPX;
        const int32_t fx = srcFxFP & FP_MASK;
        const int32_t fxInv = FP_ONE - fx;
        const int lx0 = (srcFxFP >> FP_SHIFT) - blockX;

        int top = ((int)row0[lx0] * fxInv + (int)row0[lx0 + 1] * fx) >> FP_SHIFT;
        int bot = ((int)row1[lx0] * fxInv + (int)row1[lx0 + 1] * fx) >> FP_SHIFT;
        uint8_t gray = (uint8_t)((top * fyInv + bot * fy) >> FP_SHIFT);

        uint8_t dithered;
        if (useDithering) {
          dithered = applyBayerDither4Level(gray, outX, outY);
        } else {
          dithered = gray / 85;
          if (dithered > 3) dithered = 3;
        }
        pw.writePixel(outX, dithered);
        if (caching) cw.writePixel(outX, dithered);
      }

      // Right edge (with X boundary clamping)
      for (int dstX = safeXEnd; dstX < dstXEnd; dstX++) {
        const int outX = cfgX + dstX;
        const int32_t srcFxFP = dstX * invScaleFPX;
        const int32_t fx = srcFxFP & FP_MASK;
        const int32_t fxInv = FP_ONE - fx;
        int lx0 = (srcFxFP >> FP_SHIFT) - blockX;
        int lx1 = lx0 + 1;
        if (lx0 >= validW) lx0 = validW - 1;
        if (lx1 >= validW) lx1 = validW - 1;

        int top = ((int)row0[lx0] * fxInv + (int)row0[lx1] * fx) >> FP_SHIFT;
        int bot = ((int)row1[lx0] * fxInv + (int)row1[lx1] * fx) >> FP_SHIFT;
        uint8_t gray = (uint8_t)((top * fyInv + bot * fy) >> FP_SHIFT);

        uint8_t dithered;
        if (useDithering) {
          dithered = applyBayerDither4Level(gray, outX, outY);
        } else {
          dithered = gray / 85;
          if (dithered > 3) dithered = 3;
        }
        pw.writePixel(outX, dithered);
        if (caching) cw.writePixel(outX, dithered);
      }
    }
    return 1;
  }

  // === Downscale (fineScale < 1.0) ===
  // When fineScale > 0.5 (invScale < 2.0, the common case after JPEGDEC's 1/2,
  // 1/4, or 1/8 coarse DCT scale), use true fractional bilinear interpolation
  // with high-contrast dark-stroke preservation instead of an overlapping integer
  // box average. This keeps thin line art, floor-plan walls, and small diagram
  // text sharp without smearing them into gray mush, while leaving smooth photos
  // untouched.
  if (invScaleFPX < (2 * FP_ONE) && invScaleFPY < (2 * FP_ONE)) {
    for (int dstY = dstYStart; dstY < dstYEnd; dstY++) {
      const int outY = cfgY + dstY;
      pw.beginRow(outY);
      if (caching) cw.beginRow(outY, cacheOriginY);
      const int32_t srcFyFP = dstY * invScaleFPY;
      const int32_t fy = srcFyFP & FP_MASK;
      const int32_t fyInv = FP_ONE - fy;
      int ly0 = (srcFyFP >> FP_SHIFT) - blockY;
      int ly1 = ly0 + 1;
      if (ly0 < 0) ly0 = 0;
      if (ly0 >= blockH) ly0 = blockH - 1;
      if (ly1 < 0) ly1 = 0;
      if (ly1 >= blockH) ly1 = blockH - 1;
      const uint8_t* const row0 = &pixels[ly0 * stride];
      const uint8_t* const row1 = &pixels[ly1 * stride];

      for (int dstX = dstXStart; dstX < dstXEnd; dstX++) {
        const int outX = cfgX + dstX;
        const int32_t srcFxFP = dstX * invScaleFPX;
        const int32_t fx = srcFxFP & FP_MASK;
        const int32_t fxInv = FP_ONE - fx;
        int lx0 = (srcFxFP >> FP_SHIFT) - blockX;
        int lx1 = lx0 + 1;
        if (lx0 < 0) lx0 = 0;
        if (lx0 >= validW) lx0 = validW - 1;
        if (lx1 < 0) lx1 = 0;
        if (lx1 >= validW) lx1 = validW - 1;

        const uint8_t p00 = row0[lx0];
        const uint8_t p01 = row0[lx1];
        const uint8_t p10 = row1[lx0];
        const uint8_t p11 = row1[lx1];
        const int top = (static_cast<int>(p00) * fxInv + static_cast<int>(p01) * fx) >> FP_SHIFT;
        const int bot = (static_cast<int>(p10) * fxInv + static_cast<int>(p11) * fx) >> FP_SHIFT;
        uint8_t gray = static_cast<uint8_t>((top * fyInv + bot * fy) >> FP_SHIFT);

        // Preserve thin dark line-art / diagram text on light backgrounds without affecting photos.
        const uint8_t mn = std::min(std::min(p00, p01), std::min(p10, p11));
        const uint8_t mx = std::max(std::max(p00, p01), std::max(p10, p11));
        if (mx - mn > 120 && mn < 80) {
          gray = static_cast<uint8_t>((static_cast<int>(gray) + static_cast<int>(mn)) >> 1);
        }
        gray = cleanGray(gray);

        uint8_t dithered;
        if (useDithering) {
          dithered = applyBayerDither4Level(gray, outX, outY);
        } else {
          dithered = gray / 85;
          if (dithered > 3) dithered = 3;
        }
        pw.writePixel(outX, dithered);
        if (caching) cw.writePixel(outX, dithered);
      }
    }
    return 1;
  }

  // Non-overlapping box-filter downscale for steeper ratios (invScale >= 2.0).
  for (int dstY = dstYStart; dstY < dstYEnd; dstY++) {
    const int outY = cfgY + dstY;
    pw.beginRow(outY);
    if (caching) cw.beginRow(outY, cacheOriginY);
    int ly0 = ((dstY * invScaleFPY) >> FP_SHIFT) - blockY;
    int ly1 = (((dstY + 1) * invScaleFPY) >> FP_SHIFT) - blockY;
    if (ly0 < 0) ly0 = 0;
    if (ly0 >= blockH) ly0 = blockH - 1;
    if (ly1 <= ly0) ly1 = ly0 + 1;
    if (ly1 > blockH) ly1 = blockH;
    const int boxH = ly1 - ly0;
    const uint8_t* const row0 = &pixels[ly0 * stride];
    const uint8_t* const row1 = (boxH >= 2) ? &pixels[(ly0 + 1) * stride] : row0;

    for (int dstX = dstXStart; dstX < dstXEnd; dstX++) {
      const int outX = cfgX + dstX;
      int lx0 = ((dstX * invScaleFPX) >> FP_SHIFT) - blockX;
      int lx1 = (((dstX + 1) * invScaleFPX) >> FP_SHIFT) - blockX;
      if (lx0 < 0) lx0 = 0;
      if (lx0 >= validW) lx0 = validW - 1;
      if (lx1 <= lx0) lx1 = lx0 + 1;
      if (lx1 > validW) lx1 = validW;
      const int boxW = lx1 - lx0;

      uint8_t gray;
      if (boxH == 2 && boxW == 2) {
        gray = static_cast<uint8_t>((row0[lx0] + row0[lx0 + 1] + row1[lx0] + row1[lx0 + 1] + 2) >> 2);
      } else if (boxH == 1 && boxW == 1) {
        gray = row0[lx0];
      } else if (boxH == 1 && boxW == 2) {
        gray = static_cast<uint8_t>((row0[lx0] + row0[lx0 + 1] + 1) >> 1);
      } else if (boxH == 2 && boxW == 1) {
        gray = static_cast<uint8_t>((row0[lx0] + row1[lx0] + 1) >> 1);
      } else {
        uint32_t sum = 0;
        for (int sy = ly0; sy < ly1; sy++) {
          const uint8_t* r = &pixels[sy * stride];
          for (int sx = lx0; sx < lx1; sx++) {
            sum += r[sx];
          }
        }
        const uint32_t cnt = static_cast<uint32_t>(boxH * boxW);
        gray = static_cast<uint8_t>((sum + (cnt >> 1)) / cnt);
      }
      gray = cleanGray(gray);

      uint8_t dithered;
      if (useDithering) {
        dithered = applyBayerDither4Level(gray, outX, outY);
      } else {
        dithered = gray / 85;
        if (dithered > 3) dithered = 3;
      }
      pw.writePixel(outX, dithered);
      if (caching) cw.writePixel(outX, dithered);
    }
  }

  return 1;
}

struct ProgHalSource {
  HalFile file;
  const uint8_t* ramData{nullptr};
  int32_t ramSize{0};
  int32_t ramPos{0};
};

int32_t progRead(void* user, uint8_t* buf, int32_t len) {
  auto* src = static_cast<ProgHalSource*>(user);
  if (src->ramData) {
    int32_t avail = src->ramSize - src->ramPos;
    if (len > avail) len = avail;
    if (len <= 0) return 0;
    std::memcpy(buf, src->ramData + src->ramPos, static_cast<size_t>(len));
    src->ramPos += len;
    return len;
  }
  const int got = src->file.read(buf, static_cast<size_t>(len));
  return got > 0 ? static_cast<int32_t>(got) : 0;
}

bool progSeek(void* user, int32_t pos) {
  auto* src = static_cast<ProgHalSource*>(user);
  if (src->ramData) {
    if (pos < 0 || pos > src->ramSize) return false;
    src->ramPos = pos;
    return true;
  }
  return src->file.seek(static_cast<size_t>(pos));
}

bool progressiveStripCb(void* user, int y, int stripH, int w, const uint8_t* gray) {
  JPEGDRAW draw{};
  draw.pUser = user;
  draw.x = 0;
  draw.y = y;
  draw.iWidth = w;
  draw.iWidthUsed = w;
  draw.iHeight = stripH;
  draw.pPixels = reinterpret_cast<uint16_t*>(const_cast<uint8_t*>(gray));
  return jpegDrawCallback(&draw) != 0;
}

}  // namespace

bool JpegToFramebufferConverter::getDimensionsStatic(const std::string& imagePath, ImageDimensions& out) {
  size_t freeHeap = ESP.getFreeHeap();
  if (freeHeap < MIN_FREE_HEAP_FOR_JPEG) {
    LOG_ERR("JPG", "Not enough heap for JPEG decoder (%u free, need %u)", freeHeap, MIN_FREE_HEAP_FOR_JPEG);
    return false;
  }

  std::unique_ptr<JPEGDEC> jpeg(new (std::nothrow) JPEGDEC());
  if (!jpeg) {
    LOG_ERR("JPG", "Failed to allocate JPEG decoder for dimensions");
    return false;
  }

  int rc = jpeg->open(imagePath.c_str(), jpegOpen, jpegClose, jpegRead, jpegSeek, nullptr);
  const ScopedCleanup cleanup{[&jpeg]() { jpeg->close(); }};
  if (rc != 1) {
    LOG_ERR("JPG", "Failed to open JPEG for dimensions (err=%d): %s", jpeg->getLastError(), imagePath.c_str());
    return false;
  }

  const int width = jpeg->getWidth();
  const int height = jpeg->getHeight();
  if (!validateAndStoreDimensions(width, height, out, "JPEG")) return false;
  LOG_DBG("JPG", "Image dimensions: %dx%d", width, height);

  return true;
}

bool JpegToFramebufferConverter::decodeToFramebuffer(const std::string& imagePath, GfxRenderer& renderer,
                                                     const RenderConfig& config) {
  bool cacheWritten;
  return decodeToFramebuffer(imagePath, renderer, config, cacheWritten);
}

bool JpegToFramebufferConverter::decodeToFramebuffer(const std::string& imagePath, GfxRenderer& renderer,
                                                     const RenderConfig& config, bool& cacheWritten) {
  cacheWritten = false;
  LOG_DBG("JPG", "Decoding JPEG: %s", imagePath.c_str());

  size_t freeHeap = ESP.getFreeHeap();
  if (freeHeap < MIN_FREE_HEAP_FOR_JPEG) {
    LOG_ERR("JPG", "Not enough heap for JPEG decoder (%u free, need %u)", freeHeap, MIN_FREE_HEAP_FOR_JPEG);
    return false;
  }

  std::unique_ptr<JPEGDEC> jpeg(new (std::nothrow) JPEGDEC());
  if (!jpeg) {
    LOG_ERR("JPG", "Failed to allocate JPEG decoder");
    return false;
  }

  JpegContext ctx;
  ctx.renderer = &renderer;
  ctx.config = &config;
  ctx.screenWidth = renderer.getScreenWidth();
  ctx.screenHeight = renderer.getScreenHeight();

  // Fast path: load <= 80 KB JPEGs completely into RAM so JPEGDEC never touches
  // the SD card while .pxc rows stream out (eliminates SdFat 1-sector thrashing).
  constexpr size_t MAX_RAM_JPEG_BYTES = 80 * 1024;
  std::unique_ptr<uint8_t[]> ramJpeg;
  size_t ramJpegSize = 0;
  {
    HalFile probe;
    if (Storage.openFileForRead("JPG", imagePath, probe)) {
      const size_t fsz = probe.size();
      if (fsz > 0 && fsz <= MAX_RAM_JPEG_BYTES && ESP.getFreeHeap() >= fsz + 64 * 1024 &&
          ESP.getMaxAllocHeap() >= fsz + 16 * 1024) {
        auto buf = makeUniqueNoThrow<uint8_t[]>(fsz);
        if (buf && probe.read(buf.get(), fsz) == static_cast<int>(fsz)) {
          ramJpeg = std::move(buf);
          ramJpegSize = fsz;
        }
      }
      probe.close();
    }
  }

  int rc = ramJpeg ? jpeg->openRAM(ramJpeg.get(), static_cast<int>(ramJpegSize), jpegDrawCallback)
                   : jpeg->open(imagePath.c_str(), jpegOpen, jpegClose, jpegRead, jpegSeek, jpegDrawCallback);
  const ScopedCleanup cleanup{[&jpeg]() {
    if (jpeg) jpeg->close();
  }};
  if (rc != 1) {
    LOG_ERR("JPG", "Failed to open JPEG (err=%d): %s", jpeg->getLastError(), imagePath.c_str());
    return false;
  }

  ImageDimensions sourceDimensions;
  if (!validateAndStoreDimensions(jpeg->getWidth(), jpeg->getHeight(), sourceDimensions, "JPEG")) return false;
  const int srcWidth = sourceDimensions.width;
  const int srcHeight = sourceDimensions.height;
  const float cropX = std::clamp(config.sourceCropX, 0.0f, 0.99f);
  const float cropY = std::clamp(config.sourceCropY, 0.0f, 0.99f);
  const int visibleWidth = srcWidth - 2 * static_cast<int>(srcWidth * cropX / 2);
  const int visibleHeight = srcHeight - 2 * static_cast<int>(srcHeight * cropY / 2);

  bool isProgressive = jpeg->getJPEGType() == JPEG_MODE_PROGRESSIVE;
  if (isProgressive) {
    LOG_INF("JPG", "Progressive JPEG detected - decoding DC coefficients only (lower quality)");
  }

  // Calculate overall target scale
  float targetScale;
  int destWidth, destHeight;

  if (config.useExactDimensions && config.maxWidth > 0 && config.maxHeight > 0) {
    destWidth = config.maxWidth;
    destHeight = config.maxHeight;
    targetScale = (float)destWidth / visibleWidth;
  } else {
    float scaleX =
        (config.maxWidth > 0 && visibleWidth > config.maxWidth) ? (float)config.maxWidth / visibleWidth : 1.0f;
    float scaleY =
        (config.maxHeight > 0 && visibleHeight > config.maxHeight) ? (float)config.maxHeight / visibleHeight : 1.0f;
    targetScale = (scaleX < scaleY) ? scaleX : scaleY;
    if (targetScale > 1.0f) targetScale = 1.0f;

    destWidth = (int)(visibleWidth * targetScale);
    destHeight = (int)(visibleHeight * targetScale);
  }

  // Choose JPEGDEC built-in scaling for coarse downscaling.
  // Progressive JPEGs: JPEGDEC forces JPEG_SCALE_EIGHTH internally (DC-only
  // decode produces 1/8 resolution). We must match this to avoid the if/else
  // priority chain in DecodeJPEG selecting a different scale.
  int jpegScaleOption;
  int jpegScaleDenom;
  if (isProgressive) {
    jpegScaleOption = JPEG_SCALE_EIGHTH;
    jpegScaleDenom = 8;
  } else {
    jpegScaleDenom = chooseJpegScale(targetScale, jpegScaleOption);
  }

  if (destWidth <= 0 || destHeight <= 0) {
    LOG_ERR("JPG", "Degenerate output dimensions %dx%d for %s, skipping render", destWidth, destHeight,
            imagePath.c_str());
    return false;
  }

  // Full-resolution streaming decode for Progressive (SOF2) JPEGs:
  // Reclaim JPEGDEC's ~20 KB heap first, decode only Y luma scans one MCU row
  // at a time, and feed strips directly into the Specialist Pipeline.
  if (isProgressive) {
    jpeg->close();
    jpeg.reset();

    ctx.cropLeft = static_cast<int>(srcWidth * cropX / 2);
    ctx.cropTop = static_cast<int>(srcHeight * cropY / 2);
    ctx.scaledSrcWidth = srcWidth - 2 * ctx.cropLeft;
    ctx.scaledSrcHeight = srcHeight - 2 * ctx.cropTop;
    ctx.dstWidth = destWidth;
    ctx.dstHeight = destHeight;
    ctx.fineScaleFPX = (int32_t)((int64_t)destWidth * FP_ONE / ctx.scaledSrcWidth);
    ctx.invScaleFPX = (int32_t)((int64_t)ctx.scaledSrcWidth * FP_ONE / destWidth);
    ctx.fineScaleFPY = (int32_t)((int64_t)destHeight * FP_ONE / ctx.scaledSrcHeight);
    ctx.invScaleFPY = (int32_t)((int64_t)ctx.scaledSrcHeight * FP_ONE / destHeight);

    ctx.caching = !config.cachePath.empty();
    if (ctx.caching) {
      const int maxBlockDstRows = (int)(((int64_t)16 * ctx.fineScaleFPY) >> FP_SHIFT) + 2;
      if (!ctx.cache.begin(config.cachePath, destWidth, destHeight, config.x, config.y, maxBlockDstRows)) {
        ctx.caching = false;
      }
    }
    if (ctx.fineScaleFPX <= FP_ONE && ctx.fineScaleFPY <= FP_ONE) {
      ctx.specialist.init(destWidth, destHeight, ctx.fineScaleFPY, renderer);
    }

    ProgHalSource src;
    bool srcReady = false;
    int32_t fileSize = 0;
    if (ramJpeg) {
      src.ramData = ramJpeg.get();
      src.ramSize = static_cast<int32_t>(ramJpegSize);
      fileSize = src.ramSize;
      srcReady = true;
    } else if (Storage.openFileForRead("JPG", imagePath, src.file)) {
      fileSize = static_cast<int32_t>(src.file.size());
      srcReady = true;
    }

    bool progOk = false;
    if (srcReady) {
      ProgressiveJpegDecoder::IO io{&src, progRead, progSeek, fileSize};
      ctx.lastYieldMs = millis();
      progOk = ProgressiveJpegDecoder::decode(io, progressiveStripCb, &ctx, 48 * 1024);
      if (src.file.isOpen()) src.file.close();
    }

    if (progOk) {
      finishSpecialist(&ctx);
      if (ctx.caching) cacheWritten = ctx.cache.finalize();
      return true;
    }

    // Fallback to JPEGDEC 1/8 DC-only path if progressive decode failed or OOM'd.
    if (ctx.caching) {
      ctx.cache.abort();
      ctx.caching = false;
    }
    ctx.specialist = {};
    jpeg.reset(new (std::nothrow) JPEGDEC());
    if (!jpeg) return false;
    rc = ramJpeg ? jpeg->openRAM(ramJpeg.get(), static_cast<int>(ramJpegSize), jpegDrawCallback)
                 : jpeg->open(imagePath.c_str(), jpegOpen, jpegClose, jpegRead, jpegSeek, jpegDrawCallback);
    if (rc != 1) return false;
  }

  ctx.scaledSrcWidth = (srcWidth + jpegScaleDenom - 1) / jpegScaleDenom;
  ctx.scaledSrcHeight = (srcHeight + jpegScaleDenom - 1) / jpegScaleDenom;
  ctx.cropLeft = static_cast<int>(ctx.scaledSrcWidth * cropX / 2);
  ctx.cropTop = static_cast<int>(ctx.scaledSrcHeight * cropY / 2);
  ctx.scaledSrcWidth -= 2 * ctx.cropLeft;
  ctx.scaledSrcHeight -= 2 * ctx.cropTop;
  ctx.dstWidth = destWidth;
  ctx.dstHeight = destHeight;
  ctx.fineScaleFPX = (int32_t)((int64_t)destWidth * FP_ONE / ctx.scaledSrcWidth);
  ctx.invScaleFPX = (int32_t)((int64_t)ctx.scaledSrcWidth * FP_ONE / destWidth);
  ctx.fineScaleFPY = (int32_t)((int64_t)destHeight * FP_ONE / ctx.scaledSrcHeight);
  ctx.invScaleFPY = (int32_t)((int64_t)ctx.scaledSrcHeight * FP_ONE / destHeight);

  LOG_DBG("JPG", "JPEG %dx%d -> %dx%d (scale %.2f, jpegScale 1/%d, fineScale %.2f)%s", srcWidth, srcHeight, destWidth,
          destHeight, targetScale, jpegScaleDenom, (float)destWidth / ctx.scaledSrcWidth,
          isProgressive ? " [progressive]" : "");

  // Set pixel type to 8-bit grayscale (must be after open())
  jpeg->setPixelType(EIGHT_BIT_GRAYSCALE);
  jpeg->setUserPointer(&ctx);

  // Start streaming the pixel cache to disk. The band only needs to hold the
  // tallest single decode block: a JPEGDEC MCU cell is at most 16 scaled-source
  // rows tall, which our fine scale maps to this many output rows.
  ctx.caching = !config.cachePath.empty();
  if (ctx.caching) {
    const int maxBlockDstRows = (int)(((int64_t)16 * ctx.fineScaleFPY) >> FP_SHIFT) + 2;
    if (!ctx.cache.begin(config.cachePath, destWidth, destHeight, config.x, config.y, maxBlockDstRows)) {
      LOG_ERR("JPG", "Failed to start cache stream, continuing without caching");
      ctx.caching = false;
    }
  }

  // Initialize streaming Specialist Pipeline for downscale / 1:1 decodes (falls back
  // gracefully to stateless path on upscale or tight heap).
  if (ctx.fineScaleFPX <= FP_ONE && ctx.fineScaleFPY <= FP_ONE) {
    ctx.specialist.init(destWidth, destHeight, ctx.fineScaleFPY, renderer);
  }

  unsigned long decodeStart = millis();
  ctx.lastYieldMs = decodeStart;
  rc = jpeg->decode(0, 0, jpegScaleOption);
  if (rc == 1) {
    finishSpecialist(&ctx);
  }
  unsigned long decodeTime = millis() - decodeStart;

  if (rc != 1) {
    LOG_ERR("JPG", "Decode failed (rc=%d, lastError=%d)", rc, jpeg->getLastError());
    if (ctx.caching) ctx.cache.abort();
    return false;
  }

  LOG_DBG("JPG", "JPEG decoding complete - render time: %lu ms", decodeTime);

  // Finalize the streamed cache file. Note: a flush failure mid-decode clears
  // ctx.caching (the partial file is dropped), so re-read the flag here.
  if (ctx.caching) {
    cacheWritten = ctx.cache.finalize();
  }

  return true;
}

bool JpegToFramebufferConverter::supportsFormat(const std::string& extension) {
  return FsHelpers::hasJpgExtension(extension);
}
