#include "BmpToBmpConverter.h"

#include <Arduino.h>
#include <Bitmap.h>
#include <GifImageLayout.h>
#include <HalDisplay.h>
#include <Logging.h>
#include <Memory.h>
#include <Print.h>
#include <SpecialistRowPipeline.h>

#include <cstring>

bool BmpToBmpConverter::bmpFileToBmpStream(HalFile& bmpFile, Print& bmpOut, const bool crop,
                                           const bool /*originalThresholds*/) {
  Bitmap src(bmpFile);
  const BmpReaderError err = src.parseHeaders();
  if (err != BmpReaderError::Ok) {
    LOG_ERR("BMP", "Invalid source BMP: %s", Bitmap::errorToString(err));
    return false;
  }

  // Display dimensions swapped for portrait, as for book covers.
  GifCommon::ImageLayout layout;
  if (!GifCommon::calculateLayout(src.getWidth(), src.getHeight(), display.getDisplayHeight(),
                                  display.getDisplayWidth(), crop, layout)) {
    LOG_ERR("BMP", "Invalid BMP layout %dx%d", src.getWidth(), src.getHeight());
    return false;
  }
  const int srcW = layout.sourceWidth;
  const int srcH = layout.sourceHeight;
  const int dstW = layout.width;
  const int dstH = layout.height;
  const bool oneBit = src.is1Bit();
  const bool topDown = src.isTopDown();

  auto raw = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(src.getRowBytes()));
  auto gray = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(src.getWidth()));
  auto sink = makeUniqueNoThrow<SpecialistBmpSink>();
  auto pipe = makeUniqueNoThrow<SpecialistRowPipeline>();
  if (!raw || !gray || !sink || !pipe || !sink->init(&bmpOut, dstW, dstH, oneBit, topDown) ||
      !pipe->init(srcW, srcH, dstW, dstH, oneBit, true, SpecialistBmpSink::emitCallback, sink.get())) {
    LOG_ERR("BMP", "OOM: BMP specialist conversion (%dx%d -> %dx%d)", srcW, srcH, dstW, dstH);
    return false;
  }

  // Stream rows in source file order so SD reads stay sequential (topDown or bottomUp).
  for (int i = 0; i < srcH; ++i) {
    const int srcY = topDown ? i : (srcH - 1 - i);
    if (src.readRowGray(layout.sourceY + srcY, gray.get(), raw.get()) != BmpReaderError::Ok) {
      LOG_ERR("BMP", "Failed to read source row %d", srcY);
      return false;
    }
    pipe->pushSourceRow(gray.get() + layout.sourceX, i);
    if (pipe->error) {
      LOG_ERR("BMP", "Short BMP row write");
      return false;
    }
    if ((i & 63) == 63) vTaskDelay(1);
  }

  pipe->finish();
  return !pipe->error;
}
