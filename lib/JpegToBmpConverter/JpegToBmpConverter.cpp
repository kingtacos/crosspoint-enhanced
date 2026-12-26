#include "JpegToBmpConverter.h"

#include <HalDisplay.h>
#include <HalStorage.h>
#include <JPEGDEC.h>
#include <Logging.h>
#include <Memory.h>
#include <ProgressiveJpegDecoder.h>
#include <SpecialistRowPipeline.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <memory>

namespace {

constexpr int MAX_MCU_HEIGHT = 16;
constexpr size_t JPEG_DECODER_SIZE = 20 * 1024;
constexpr size_t MIN_FREE_HEAP = JPEG_DECODER_SIZE + 28 * 1024;

static HalFile* s_jpegFile = nullptr;
static uint8_t s_jpegIoSinceYield = 0;

static void yieldDuringJpegIo() {
  if (++s_jpegIoSinceYield < 4) return;
  s_jpegIoSinceYield = 0;
  vTaskDelay(1);
}

void* bmpJpegOpen(const char* /*filename*/, int32_t* size) {
  if (!s_jpegFile || !*s_jpegFile) return nullptr;
  s_jpegIoSinceYield = 0;
  s_jpegFile->seek(0);
  *size = static_cast<int32_t>(s_jpegFile->size());
  yieldDuringJpegIo();
  return s_jpegFile;
}

void bmpJpegClose(void* /*handle*/) {}

int32_t bmpJpegRead(JPEGFILE* pFile, uint8_t* pBuf, int32_t len) {
  auto* f = reinterpret_cast<HalFile*>(pFile->fHandle);
  if (!f) return 0;
  int32_t n = f->read(pBuf, len);
  if (n < 0) n = 0;
  pFile->iPos += n;
  yieldDuringJpegIo();
  return n;
}

int32_t bmpJpegSeek(JPEGFILE* pFile, int32_t pos) {
  auto* f = reinterpret_cast<HalFile*>(pFile->fHandle);
  if (!f || !f->seek(pos)) return -1;
  pFile->iPos = pos;
  yieldDuringJpegIo();
  return pos;
}

static int chooseJpegScale(float scale, int& jpegScaleOption) {
  if (scale <= 0.125f) {
    jpegScaleOption = JPEG_SCALE_EIGHTH;
    return 8;
  }
  if (scale <= 0.25f) {
    jpegScaleOption = JPEG_SCALE_QUARTER;
    return 4;
  }
  if (scale <= 0.50f) {
    jpegScaleOption = JPEG_SCALE_HALF;
    return 2;
  }
  jpegScaleOption = 0;
  return 1;
}

struct BmpJpegDecCtx {
  SpecialistRowPipeline* pipe{nullptr};
  int srcW{0};
  int srcH{0};
  std::unique_ptr<uint8_t[]> mcuBuf;
  uint8_t blocksSinceYield{0};
  bool error{false};
};

int bmpDrawCallback(JPEGDRAW* pDraw) {
  auto* ctx = reinterpret_cast<BmpJpegDecCtx*>(pDraw->pUser);
  if (!ctx || ctx->error || !ctx->pipe || ctx->pipe->error) return 0;

  if (++ctx->blocksSinceYield >= 16) {
    ctx->blocksSinceYield = 0;
    vTaskDelay(1);
  }

  const uint8_t* pixels = reinterpret_cast<uint8_t*>(pDraw->pPixels);
  const int stride = pDraw->iWidth;
  const int validW = pDraw->iWidthUsed;
  const int blockH = pDraw->iHeight;
  const int blockX = pDraw->x;
  const int blockY = pDraw->y;

  if (blockX < 0 || blockY < 0 || blockX >= ctx->srcW || blockY >= ctx->srcH) {
    LOG_ERR("JPG", "Unexpected JPEG block origin (%d,%d) for %dx%d", blockX, blockY, ctx->srcW, ctx->srcH);
    ctx->error = true;
    return 0;
  }

  for (int r = 0; r < blockH && r < MAX_MCU_HEIGHT; ++r) {
    const int copyW = (blockX + validW <= ctx->srcW) ? validW : (ctx->srcW - blockX);
    if (copyW > 0) {
      std::memcpy(ctx->mcuBuf.get() + static_cast<size_t>(r) * ctx->srcW + blockX, pixels + r * stride, copyW);
    }
  }

  if (blockX + validW < ctx->srcW) return 1;

  const int endRow = std::min(blockY + blockH, ctx->srcH);
  for (int y = blockY; y < endRow; ++y) {
    ctx->pipe->pushSourceRow(ctx->mcuBuf.get() + static_cast<size_t>(y - blockY) * ctx->srcW, y);
    if (ctx->pipe->error) {
      ctx->error = true;
      return 0;
    }
  }
  return 1;
}

static int32_t progFileRead(void* user, uint8_t* buf, int32_t len) {
  auto* f = reinterpret_cast<HalFile*>(user);
  if (!f || len <= 0) return 0;
  int32_t n = f->read(buf, len);
  yieldDuringJpegIo();
  return n < 0 ? 0 : n;
}

static bool progFileSeek(void* user, int32_t pos) {
  auto* f = reinterpret_cast<HalFile*>(user);
  if (!f) return false;
  yieldDuringJpegIo();
  return f->seek(pos);
}

static bool progStripCallback(void* user, int y, int stripHeight, int width, const uint8_t* gray) {
  auto* pipe = reinterpret_cast<SpecialistRowPipeline*>(user);
  if (!pipe || pipe->error || width != pipe->srcW) return false;
  for (int r = 0; r < stripHeight; ++r) {
    pipe->pushSourceRow(gray + static_cast<size_t>(r) * width, y + r);
    if (pipe->error) return false;
  }
  return true;
}

}  // namespace

bool JpegToBmpConverter::jpegFileToBmpStreamInternal(HalFile& jpegFile, Print& bmpOut, int targetWidth,
                                                     int targetHeight, bool oneBit, bool crop,
                                                     bool /*originalThresholds*/) {
  LOG_DBG("JPG", "Converting JPEG to %s BMP (target: %dx%d)", oneBit ? "1-bit" : "2-bit", targetWidth, targetHeight);

  if (ESP.getFreeHeap() < MIN_FREE_HEAP) {
    LOG_ERR("JPG", "Not enough heap for JPEG decoder (%u free, need %u)", ESP.getFreeHeap(), MIN_FREE_HEAP);
    return false;
  }

  s_jpegFile = &jpegFile;

  int srcWidth = 0;
  int srcHeight = 0;
  bool progressiveDecode = false;
  {
    const auto jpeg = makeUniqueNoThrow<JPEGDEC>();
    if (!jpeg) {
      LOG_ERR("JPG", "OOM: JPEG decoder");
      return false;
    }
    if (jpeg->open("", bmpJpegOpen, bmpJpegClose, bmpJpegRead, bmpJpegSeek, bmpDrawCallback) != 1) {
      LOG_ERR("JPG", "JPEG open failed (err=%d)", jpeg->getLastError());
      return false;
    }
    srcWidth = jpeg->getWidth();
    srcHeight = jpeg->getHeight();
    progressiveDecode = (jpeg->getJPEGType() == JPEG_MODE_PROGRESSIVE);
    jpeg->close();
  }

  constexpr int MAX_IMAGE_WIDTH = 2048;
  constexpr int MAX_IMAGE_HEIGHT = 3072;
  if (srcWidth <= 0 || srcHeight <= 0 || srcWidth > MAX_IMAGE_WIDTH || srcHeight > MAX_IMAGE_HEIGHT) {
    LOG_DBG("JPG", "Image too large or invalid (%dx%d)", srcWidth, srcHeight);
    return false;
  }

  int outWidth = srcWidth;
  int outHeight = srcHeight;
  float fitScale = 1.0f;
  if (targetWidth > 0 && targetHeight > 0 && (srcWidth != targetWidth || srcHeight != targetHeight)) {
    const float scaleW = static_cast<float>(targetWidth) / srcWidth;
    const float scaleH = static_cast<float>(targetHeight) / srcHeight;
    fitScale = crop ? std::max(scaleW, scaleH) : std::min(scaleW, scaleH);
    outWidth = std::max(1, static_cast<int>(srcWidth * fitScale));
    outHeight = std::max(1, static_cast<int>(srcHeight * fitScale));
  }

  // 1) Progressive JPEG (SOF2): try full-resolution streaming luma decoder first.
  if (progressiveDecode) {
    auto sink = makeUniqueNoThrow<SpecialistBmpSink>();
    auto pipe = makeUniqueNoThrow<SpecialistRowPipeline>();
    if (sink && pipe && sink->init(&bmpOut, outWidth, outHeight, oneBit) &&
        pipe->init(srcWidth, srcHeight, outWidth, outHeight, oneBit, true, SpecialistBmpSink::emitCallback,
                   sink.get())) {
      jpegFile.seek(0);
      ProgressiveJpegDecoder::IO io;
      io.user = &jpegFile;
      io.read = progFileRead;
      io.seek = progFileSeek;
      io.fileSize = static_cast<int32_t>(jpegFile.size());

      LOG_DBG("JPG", "Cover progressive full-res decode: %dx%d -> %dx%d", srcWidth, srcHeight, outWidth, outHeight);
      if (ProgressiveJpegDecoder::decode(io, progStripCallback, pipe.get())) {
        pipe->finish();
        if (!pipe->error) {
          LOG_DBG("JPG", "Successfully converted progressive JPEG to BMP (full-res)");
          return true;
        }
      }
      if (sink->headerWritten) {
        LOG_ERR("JPG", "Progressive decode failed mid-stream");
        return false;
      }
      LOG_DBG("JPG", "Full-res progressive decode unavailable, falling back to JPEGDEC 1/8");
    }
  }

  // 2) Baseline JPEG (or progressive 1/8 fallback) via JPEGDEC + SpecialistRowPipeline.
  const auto jpeg = makeUniqueNoThrow<JPEGDEC>();
  if (!jpeg) {
    LOG_ERR("JPG", "OOM: JPEG decoder");
    return false;
  }
  if (jpeg->open("", bmpJpegOpen, bmpJpegClose, bmpJpegRead, bmpJpegSeek, bmpDrawCallback) != 1) {
    LOG_ERR("JPG", "JPEG open failed (err=%d)", jpeg->getLastError());
    return false;
  }
  const ScopedCleanup cleanup{[&jpeg]() { jpeg->close(); }};

  int jpegScaleOption = 0;
  int decodeDivisor = 1;
  if (progressiveDecode) {
    decodeDivisor = 8;
  } else if (targetWidth > 0 && targetHeight > 0 && fitScale < 1.0f) {
    decodeDivisor = chooseJpegScale(fitScale, jpegScaleOption);
  }

  const int decodedSrcWidth = (srcWidth + decodeDivisor - 1) / decodeDivisor;
  const int decodedSrcHeight = (srcHeight + decodeDivisor - 1) / decodeDivisor;
  if (targetWidth <= 0 || targetHeight <= 0) {
    outWidth = decodedSrcWidth;
    outHeight = decodedSrcHeight;
  }

  auto sink = makeUniqueNoThrow<SpecialistBmpSink>();
  auto pipe = makeUniqueNoThrow<SpecialistRowPipeline>();
  if (!sink || !pipe || !sink->init(&bmpOut, outWidth, outHeight, oneBit) ||
      !pipe->init(decodedSrcWidth, decodedSrcHeight, outWidth, outHeight, oneBit, true, SpecialistBmpSink::emitCallback,
                  sink.get())) {
    LOG_ERR("JPG", "OOM: SpecialistRowPipeline (%dx%d -> %dx%d)", decodedSrcWidth, decodedSrcHeight, outWidth,
            outHeight);
    return false;
  }

  BmpJpegDecCtx ctx;
  ctx.pipe = pipe.get();
  ctx.srcW = decodedSrcWidth;
  ctx.srcH = decodedSrcHeight;
  ctx.mcuBuf = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(MAX_MCU_HEIGHT) * decodedSrcWidth);
  if (!ctx.mcuBuf) {
    LOG_ERR("JPG", "OOM: MCU buffer (%d bytes)", MAX_MCU_HEIGHT * decodedSrcWidth);
    return false;
  }
  std::memset(ctx.mcuBuf.get(), 0, static_cast<size_t>(MAX_MCU_HEIGHT) * decodedSrcWidth);

  jpeg->setPixelType(EIGHT_BIT_GRAYSCALE);
  jpeg->setUserPointer(&ctx);

  const int rc = jpeg->decode(0, 0, jpegScaleOption);
  if (rc != 1 || ctx.error || pipe->error) {
    LOG_ERR("JPG", "JPEG decode failed (rc=%d, err=%d)", rc, jpeg->getLastError());
    return false;
  }

  pipe->finish();
  if (pipe->error) {
    LOG_ERR("JPG", "BMP write error");
    return false;
  }

  LOG_DBG("JPG", "Successfully converted JPEG to BMP (%dx%d -> %dx%d)", decodedSrcWidth, decodedSrcHeight, outWidth,
          outHeight);
  return true;
}

bool JpegToBmpConverter::jpegFileToBmpStream(HalFile& jpegFile, Print& bmpOut, bool crop, bool originalThresholds) {
  const int targetWidth = display.getDisplayHeight();
  const int targetHeight = display.getDisplayWidth();
  return jpegFileToBmpStreamInternal(jpegFile, bmpOut, targetWidth, targetHeight, false, crop, originalThresholds);
}

bool JpegToBmpConverter::jpegFileToBmpStreamWithSize(HalFile& jpegFile, Print& bmpOut, int targetMaxWidth,
                                                     int targetMaxHeight) {
  return jpegFileToBmpStreamInternal(jpegFile, bmpOut, targetMaxWidth, targetMaxHeight, false);
}

bool JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(HalFile& jpegFile, Print& bmpOut, int targetMaxWidth,
                                                         int targetMaxHeight) {
  return jpegFileToBmpStreamInternal(jpegFile, bmpOut, targetMaxWidth, targetMaxHeight, true, true);
}
