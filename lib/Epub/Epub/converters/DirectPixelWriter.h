#pragma once

#include <BitmapHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <stdint.h>

#include <cassert>

// Direct framebuffer writer that eliminates per-pixel overhead from the image
// rendering hot path.  Pre-computes orientation transform as linear coefficients
// and caches render-mode state so the inner loop is: one multiply, one add,
// one shift, and one AND per pixel — no branches, no method calls.
//
// Caller is responsible for ensuring (outX, outY) are within screen bounds.
// ImageBlock::render() already validates this before entering the pixel loop,
// and the JPEG/PNG callbacks pre-clamp destination ranges to screen bounds.
struct DirectPixelWriter {
  uint8_t* fb;
  GfxRenderer::RenderMode mode;
  bool absolute = false;
  bool ditherBw = false;       // images on a B/W-only page: dither in BW, skip the gray planes
  uint16_t displayWidthBytes;  // Runtime framebuffer stride (X4: 100, X3: 99)
  // Active write target: for tiled grayscale, fb is the band scratch, originY is
  // the band's top physical row, and clipRows is the band height. Off-band
  // pixels are dropped. With no strip active these collapse to the full frame
  // (originY 0, clipRows panelHeight) so the clip doubles as a bounds guard.
  int originY;
  int clipRows;

  // Orientation is collapsed into a linear transform:
  //   phyX = phyXBase + x * phyXStepX + y * phyXStepY
  //   phyY = phyYBase + x * phyYStepX + y * phyYStepY
  int phyXBase, phyYBase;
  int phyXStepX, phyYStepX;  // per logical-X step
  int phyXStepY, phyYStepY;  // per logical-Y step

  // Row-precomputed: the Y-dependent portion of the physical coords
  int rowPhyXBase, rowPhyYBase;
  int rowLogicalY;

  void init(GfxRenderer& renderer) {
    fb = renderer.getWriteTarget();
    originY = renderer.getWriteOriginY();
    clipRows = renderer.getWriteRows();
    mode = renderer.getRenderMode();
    absolute = renderer.grayPlanesAreAbsolute();
    ditherBw = renderer.imagesDitheredInBw();
    displayWidthBytes = renderer.getDisplayWidthBytes();

    const int phyW = renderer.getDisplayWidth();
    const int phyH = renderer.getDisplayHeight();

    switch (renderer.getOrientation()) {
      case GfxRenderer::Portrait:
        // phyX = y, phyY = (phyH-1) - x
        phyXBase = 0;
        phyYBase = phyH - 1;
        phyXStepX = 0;
        phyYStepX = -1;
        phyXStepY = 1;
        phyYStepY = 0;
        break;
      case GfxRenderer::LandscapeClockwise:
        // phyX = (phyW-1) - x, phyY = (phyH-1) - y
        phyXBase = phyW - 1;
        phyYBase = phyH - 1;
        phyXStepX = -1;
        phyYStepX = 0;
        phyXStepY = 0;
        phyYStepY = -1;
        break;
      case GfxRenderer::PortraitInverted:
        // phyX = (phyW-1) - y, phyY = x
        phyXBase = phyW - 1;
        phyYBase = 0;
        phyXStepX = 0;
        phyYStepX = 1;
        phyXStepY = -1;
        phyYStepY = 0;
        break;
      case GfxRenderer::LandscapeCounterClockwise:
        // phyX = x, phyY = y
        phyXBase = 0;
        phyYBase = 0;
        phyXStepX = 1;
        phyYStepX = 0;
        phyXStepY = 0;
        phyYStepY = 1;
        break;
      default:
        // Fallback to LandscapeCounterClockwise (identity transform)
        phyXBase = 0;
        phyYBase = 0;
        phyXStepX = 1;
        phyYStepX = 0;
        phyXStepY = 0;
        phyYStepY = 1;
        break;
    }
  }

  // Call once per row before the column loop.
  // Pre-computes the Y-dependent portion so writePixel() only needs the X part.
  inline void beginRow(int logicalY) {
    rowLogicalY = logicalY;
    rowPhyXBase = phyXBase + logicalY * phyXStepY;
    rowPhyYBase = phyYBase + logicalY * phyYStepY;
  }

  // For the current row (set via beginRow), narrow [colStart, colEnd) to the
  // columns whose pixels fall inside the active strip band. writePixel() would
  // clip the rest anyway, but on a strip pass that is most of a full-page image
  // (only ~one strip-height worth of columns survive in portrait); skipping them
  // here avoids the per-pixel unpack+transform entirely. For full-frame passes
  // (clipRows == panel height) the range is unchanged. xBase is the logical X of
  // column 0; the band test mirrors writePixel(): 0 <= phyY - originY < clipRows.
  inline void bandColRange(int xBase, int width, int& colStart, int& colEnd) const {
    // init() only ever sets phyYStepX to 0, +1, or -1; the +1/-1 solve below
    // relies on that.
    assert(phyYStepX == 0 || phyYStepX == 1 || phyYStepX == -1);
    colStart = 0;
    colEnd = width;
    if (phyYStepX == 0) {
      // phyY is constant across the row: the whole row is in-band or out.
      const int sy = rowPhyYBase - originY;
      if (static_cast<unsigned>(sy) >= static_cast<unsigned>(clipRows)) colEnd = 0;
      return;
    }
    // phyY = rowPhyYBase + logicalX * phyYStepX (phyYStepX is +1 or -1).
    // Solve originY <= phyY <= originY + clipRows - 1 for logicalX.
    const int loY = originY;
    const int hiY = originY + clipRows - 1;
    int xLo, xHi;
    if (phyYStepX > 0) {
      xLo = loY - rowPhyYBase;
      xHi = hiY - rowPhyYBase;
    } else {
      xLo = rowPhyYBase - hiY;
      xHi = rowPhyYBase - loY;
    }
    const int cs = xLo - xBase;
    const int ce = xHi - xBase + 1;  // exclusive
    if (cs > colStart) colStart = cs;
    if (ce < colEnd) colEnd = ce;
    if (colStart < 0) colStart = 0;
    if (colEnd > width) colEnd = width;
    if (colStart > colEnd) colStart = colEnd;
  }

  // Write a single 2-bit dithered pixel value to the framebuffer.
  // Must be called after beginRow() for the current row.
  // No bounds checking — caller guarantees coordinates are valid.
  inline void writePixel(int logicalX, uint8_t pixelValue, bool writeWhiteInBw = false) const {
    // Determine whether to draw based on render mode
    bool draw;
    bool state;
    switch (mode) {
      case GfxRenderer::BW:
        if (ditherBw) {
          // 16x16 Void-and-Cluster Blue Noise LUT (256B flash, 0B RAM):
          // eliminates 4x4/2x2 Bayer phase-lock resonance on 1-bit B/W image pages.
          static constexpr uint8_t BLUE16[256] = {
              131, 187,   8,  78,  50,  18, 134,  89, 155, 102,  29,  95, 184,  73,  22,  86,
               25, 244, 160, 213, 115, 233, 174,  41, 208,  12, 170, 224,  52, 143, 239, 117,
               98,  63,  45,  92,  15,  67, 108, 248,  76, 127,  58,  34, 111,  16,  69, 189,
              202, 147, 228, 179, 138, 200,  32, 149,  20, 185, 236, 158, 195, 250, 132,  38,
               11,  82,  27,  56, 246,  84, 121,  96, 220,  65, 104,  43,  80,  61,  24, 211,
              166, 238, 119, 191,  36, 162, 216,   5, 141, 176,  14, 204, 145, 222, 168,  93,
               47,  71, 153,  10, 106,  60,  74, 183,  54,  88, 242, 123,  30,  51, 113,   4,
              218, 129,  34, 231, 172, 252, 135,  23, 210, 133,  39, 164, 193, 235, 178, 140,
               90, 196,  62,  85,  42,  99,  17, 112,  68, 151,  94,  75,   9,  87,  46, 206,
               19, 109, 245, 144, 205, 156, 227, 188,  31, 247,  13, 217, 136, 181, 125,  66,
              175,  53,  28,  70,  16,  57,  81,  48, 120, 103, 167,  59,  41,  97, 249,  21,
              230, 139, 186, 219, 124, 240, 165, 212, 192,   7, 146, 229, 198, 152,  33, 161,
               79,   6,  91,  44,  64,  37, 114,  26,  72,  83,  55,  29,  77, 116,  63, 223,
              169, 215, 150, 234, 177, 199, 130, 243, 157, 203, 128, 173, 241,   3, 190, 105,
               35, 101,  51,  15,  86,  22,  69,  95,  11,  45,  92,  61,  38, 142,  84,  17,
              251, 194, 126, 207, 148, 225, 182, 118, 237, 163, 214, 137, 201, 122, 226, 159,
          };
          const uint8_t blue = BLUE16[((rowLogicalY & 15) << 4) | (logicalX & 15)];
          state = (pixelValue == 0) || (pixelValue < 3 && blue < static_cast<uint8_t>((3 - pixelValue) * 85));
        } else {
          state = pixelValue < 3;
        }
        draw = writeWhiteInBw || state;
        break;
      case GfxRenderer::GRAYSCALE_MSB:
      case GfxRenderer::GRAYSCALE_LSB: {
        if (ditherBw) return;  // the text-AA pass must leave the dithered image as drawn
        const auto pixel = grayPlanePixel(pixelValue, mode == GfxRenderer::GRAYSCALE_MSB, absolute);
        draw = pixel.write;
        state = pixel.black;
        break;
      }
      default:
        return;
    }

    if (!draw) return;

    const int phyX = rowPhyXBase + logicalX * phyXStepX;
    const int phyY = rowPhyYBase + logicalX * phyYStepX;

    // Band-local row. The unsigned compare drops both off-band pixels (strip
    // mode) and any out-of-frame row (full-frame mode) in one branch.
    const int sy = phyY - originY;
    if (static_cast<unsigned>(sy) >= static_cast<unsigned>(clipRows)) return;

    const uint16_t byteIndex = static_cast<uint16_t>(sy * displayWidthBytes + (phyX >> 3));
    const uint8_t bitMask = 1 << (7 - (phyX & 7));

    if (state) {
      fb[byteIndex] &= ~bitMask;  // Clear bit (draw black)
    } else {
      fb[byteIndex] |= bitMask;  // Set bit (draw white)
    }
  }

  // Fast row blit for packed 2bpp .pxc rows (4 pixels/byte, MSB first).
  // In Portrait/PortraitInverted mode (phyXStepX == 0), phyX and bitMask are
  // constant for the entire row and fb advances by a fixed stride per column,
  // eliminating per-pixel mode switches, multiplies, and bounds checks (~6-10x faster).
  inline void writeRowPacked2bpp(int xBase, const uint8_t* rowBuffer, int colStart, int colEnd) const {
    if (colStart >= colEnd) return;
    if (phyXStepX == 0 && !ditherBw) {
      if (mode == GfxRenderer::BW || mode == GfxRenderer::GRAYSCALE_MSB || mode == GfxRenderer::GRAYSCALE_LSB) {
        // Action LUT indexed by 2-bit pixel value: 0 = skip, 1 = clear (black), 2 = set (white).
        uint8_t act[4] = {0, 0, 0, 0};
        if (mode == GfxRenderer::BW) {
          act[0] = 1;
          act[1] = 1;
          act[2] = 1;
        } else {
          const bool msb = (mode == GfxRenderer::GRAYSCALE_MSB);
          for (uint8_t pv = 0; pv < 4; ++pv) {
            const auto p = grayPlanePixel(pv, msb, absolute);
            if (p.write) act[pv] = p.black ? 1 : 2;
          }
        }
        const int phyX = rowPhyXBase;
        const uint8_t bitMask = static_cast<uint8_t>(1u << (7 - (phyX & 7)));
        const uint8_t invMask = static_cast<uint8_t>(~bitMask);
        const int startSy = rowPhyYBase + (xBase + colStart) * phyYStepX - originY;
        const int stride = phyYStepX * static_cast<int>(displayWidthBytes);
        uint8_t* dst = fb + static_cast<ptrdiff_t>(startSy) * displayWidthBytes + (phyX >> 3);
        for (int col = colStart; col < colEnd; ++col, dst += stride) {
          const uint8_t pv = (rowBuffer[col >> 2] >> (6 - (col & 3) * 2)) & 0x03;
          const uint8_t a = act[pv];
          if (a == 1) {
            *dst &= invMask;
          } else if (a == 2) {
            *dst |= bitMask;
          }
        }
        return;
      }
    }
    for (int col = colStart; col < colEnd; ++col) {
      const uint8_t pv = (rowBuffer[col >> 2] >> (6 - (col & 3) * 2)) & 0x03;
      writePixel(xBase + col, pv);
    }
  }
};

// Direct cache writer that eliminates per-pixel overhead from PixelCache::setPixel().
// Pre-computes row pointer so the inner loop is just byte index + bit manipulation.
//
// The cache buffer is a small streaming band (e.g. 16 rows), not the full image,
// so a band-relative row/column that lands outside it would corrupt adjacent
// heap. This writer therefore bounds-checks every access: beginRow() invalidates
// the row when it falls outside the band, and writePixel() drops out-of-range
// columns. This path only runs during the single decode that populates the
// cache, never on the screen render hot path, so the checks are cheap.
struct DirectCacheWriter {
  uint8_t* buffer;
  int bytesPerRow;
  int bandRows;
  int originX;
  uint8_t* rowPtr;  // Pre-computed for current row; nullptr if row is out of band

  void init(uint8_t* cacheBuffer, int cacheBytesPerRow, int cacheBandRows, int cacheOriginX) {
    buffer = cacheBuffer;
    bytesPerRow = cacheBytesPerRow;
    bandRows = cacheBandRows;
    originX = cacheOriginX;
    rowPtr = nullptr;
  }

  // Call once per row before the column loop. Drops rows outside the band.
  inline void beginRow(int screenY, int cacheOriginY) {
    const int localRow = screenY - cacheOriginY;
    rowPtr = (static_cast<unsigned>(localRow) < static_cast<unsigned>(bandRows))
                 ? buffer + (size_t)localRow * bytesPerRow
                 : nullptr;
  }

  // Write a 2-bit pixel value. Drops the write if the row is out of band or the
  // column is out of range.
  inline void writePixel(int screenX, uint8_t value) const {
    if (!rowPtr) return;
    const int localX = screenX - originX;
    const int byteIdx = localX >> 2;  // localX / 4
    if (static_cast<unsigned>(byteIdx) >= static_cast<unsigned>(bytesPerRow)) return;
    const int bitShift = 6 - (localX & 3) * 2;  // MSB first: pixel 0 at bits 6-7
    rowPtr[byteIdx] = (rowPtr[byteIdx] & ~(0x03 << bitShift)) | ((value & 0x03) << bitShift);
  }
};
