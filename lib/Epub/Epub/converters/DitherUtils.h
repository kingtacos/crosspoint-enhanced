#pragma once

#include <stdint.h>

// 4x4 Bayer matrix for ordered dithering
inline const uint8_t bayer4x4[4][4] = {
    {0, 8, 2, 10},
    {12, 4, 14, 6},
    {3, 11, 1, 9},
    {15, 7, 13, 5},
};

// Centered 4x4 Bayer offsets in [-40, +40] for 4-level {0, 85, 170, 255} quantization.
// Computed as ((bayer * 2 - 15) * 85) >> 5 so the distribution is zero-mean.
inline constexpr int8_t bayer4x4Offset[4][4] = {
    {-40, 2, -30, 13},
    {23, -19, 34, -8},
    {-24, 18, -35, 7},
    {39, -3, 29, -14},
};

// Exact 4-level quantizer for {0, 85, 170, 255} with true midpoints (43, 128, 213).
inline uint8_t quantize4Level(int gray) {
  if (gray <= 0) return 0;
  if (gray >= 255) return 3;
  return static_cast<uint8_t>((gray * 3 + 128) >> 8);
}

// Apply centered Bayer dithering and quantize to 4 levels (0-3).
// Stateless — safe for upscaling and OOM fallback paths.
inline uint8_t applyBayerDither4Level(uint8_t gray, int x, int y) {
  return quantize4Level(static_cast<int>(gray) + bayer4x4Offset[y & 3][x & 3]);
}
