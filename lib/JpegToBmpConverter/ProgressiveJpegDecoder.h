#pragma once

#include <cstddef>
#include <cstdint>

// Streaming, strip-resumable luma-only Progressive JPEG (SOF2) decoder.
//
// Standard progressive JPEG decoders buffer the entire image's 3-channel DCT
// coefficients (~6+ MB for a 1200x1500 image), which is impossible on an
// ESP32-C3 (~320 KB total SRAM). This decoder instead:
//   1. Pre-scans markers to locate only the luma (Y) scans and skips all Cb/Cr
//      color scans completely (E-Ink is monochrome).
//   2. Buffers only ONE MCU row of Y DCT blocks (~19-39 KB), saving and resuming
//      each Y-scan's exact bitstream state across MCU rows.
//   3. Runs an integer 8x8 IDCT per MCU row and delivers 8-bit grayscale strips
//      directly to the caller's callback (e.g., SpecialistPipeline).
class ProgressiveJpegDecoder {
 public:
  using ReadFn = int32_t (*)(void* user, uint8_t* buf, int32_t len);
  using SeekFn = bool (*)(void* user, int32_t pos);
  using StripCallback = bool (*)(void* user, int y, int stripHeight, int width, const uint8_t* gray);

  struct IO {
    void* user = nullptr;
    ReadFn read = nullptr;
    SeekFn seek = nullptr;
    int32_t fileSize = 0;
  };

  // Decode a progressive JPEG file into 8-bit grayscale strips.
  // Returns true on success, false if unsupported/corrupt/OOM (caller can fall
  // back to JPEGDEC's 1/8 DC-only path).
  static bool decode(const IO& io, StripCallback cb, void* cbUser, size_t maxCoeffBytes = 48 * 1024);
};
