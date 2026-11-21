// SPDX-License-Identifier: MIT OR GPL-2.0-or-later
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace BmoDisplay {

inline constexpr int kLandscapeWidth = 320;
inline constexpr int kLandscapeHeight = 240;
inline constexpr size_t kMaxDirtyBands = static_cast<size_t>((kLandscapeHeight + 1) / 2);

struct Viewport {
  int x;
  int y;
  int w;
  int h;
};

// Computes a centered viewport inside the active 320x240 landscape framebuffer.
inline constexpr Viewport computeCenteredViewport(int width, int height, int fallbackW, int fallbackH) {
  const int safeFallbackW = (fallbackW > 0 && fallbackW <= kLandscapeWidth) ? fallbackW : kLandscapeWidth;
  const int safeFallbackH = (fallbackH > 0 && fallbackH <= kLandscapeHeight) ? fallbackH : kLandscapeHeight;
  const int w = (width > 0 && width <= kLandscapeWidth) ? width : safeFallbackW;
  const int h = (height > 0 && height <= kLandscapeHeight) ? height : safeFallbackH;
  return {(kLandscapeWidth - w) / 2, (kLandscapeHeight - h) / 2, w, h};
}

struct DirtyBand {
  int16_t startRow;
  int16_t rowCount;
};

struct DirtyStats {
  uint32_t lastFrameTotalLines;
  uint32_t lastFrameDirtyLines;
  uint64_t totalLinesSent;
  uint64_t totalLinesSkipped;
};

// Fast 64-bit scanline hash (unaligned-safe via memcpy, dual-lane mixing for Xtensa ILP).
inline uint64_t hashScanline64(const void* data, size_t byteLen, uint64_t seed = 0ULL) {
  const uint8_t* ptr = static_cast<const uint8_t*>(data);
  uint64_t h0 = 0x9E3779B97F4A7C15ULL ^ seed ^ (static_cast<uint64_t>(byteLen) * 0xBF58476D1CE4E5B9ULL);
  uint64_t h1 = 0x94D049BB133111EBULL ^ (seed << 1U);

  size_t i = 0;
  while (i + 8U <= byteLen) {
    uint32_t w0 = 0;
    uint32_t w1 = 0;
    memcpy(&w0, ptr + i, sizeof(w0));
    memcpy(&w1, ptr + i + 4U, sizeof(w1));
    h0 = (h0 ^ w0) * 0x100000001B3ULL;
    h1 = (h1 ^ w1) * 0x100000001B3ULL;
    i += 8U;
  }
  while (i < byteLen) {
    h0 = (h0 ^ ptr[i]) * 0x100000001B3ULL;
    ++i;
  }

  uint64_t mixed = h0 ^ ((h1 << 13U) | (h1 >> 51U));
  mixed ^= mixed >> 30U;
  mixed *= 0xBF58476D1CE4E5B9ULL;
  mixed ^= mixed >> 27U;
  mixed *= 0x94D049BB133111EBULL;
  mixed ^= mixed >> 31U;
  return mixed;
}

// Retro-Go style per-scanline dirty checksum tracker with contiguous band coalescing.
class DirtyLineTracker {
public:
  DirtyLineTracker() { invalidateAll(); }

  void invalidateAll() { memset(rowSpanKey_, 0, sizeof(rowSpanKey_)); }

  void invalidateRows(int y, int h) {
    if (h <= 0) return;
    const int y0 = (y < 0) ? 0 : y;
    const int y1 = (y + h > kLandscapeHeight) ? kLandscapeHeight : (y + h);
    for (int row = y0; row < y1; ++row) {
      rowSpanKey_[row] = 0U;
    }
  }

  size_t planDirtyBandsRgb565(int x, int y, int w, int h, const uint16_t* pixels, DirtyBand* outBands,
                              size_t maxBands) {
    if (!pixels || !outBands || maxBands == 0U || w <= 0 || h <= 0) return 0U;
    if (x < 0 || y < 0 || x + w > kLandscapeWidth || y + h > kLandscapeHeight) {
      return fallbackSingleBand(h, outBands);
    }
    const uint32_t spanKey = makeSpanKey(x, w, 0U);
    const size_t rowBytes = static_cast<size_t>(w) * sizeof(uint16_t);
    const uint8_t* base = reinterpret_cast<const uint8_t*>(pixels);
    return planBandsInternal(y, h, spanKey, base, rowBytes, 0ULL, outBands, maxBands);
  }

  size_t planDirtyBandsIndexed8(int x, int y, int w, int h, const uint8_t* raw8, uint32_t paletteEpoch,
                                DirtyBand* outBands, size_t maxBands) {
    if (!raw8 || !outBands || maxBands == 0U || w <= 0 || h <= 0) return 0U;
    if (x < 0 || y < 0 || x + w > kLandscapeWidth || y + h > kLandscapeHeight) {
      return fallbackSingleBand(h, outBands);
    }
    const uint32_t spanKey = makeSpanKey(x, w, 1U);
    const uint64_t seed = 0x517CC1B727220A95ULL ^ (static_cast<uint64_t>(paletteEpoch) * 0x9E3779B97F4A7C15ULL);
    return planBandsInternal(y, h, spanKey, raw8, static_cast<size_t>(w), seed, outBands, maxBands);
  }

  const DirtyStats& stats() const { return stats_; }

  void resetStats() { stats_ = {}; }

private:
  static constexpr uint32_t makeSpanKey(int x, int w, uint32_t fmtTag) {
    return (1U << 31U) | ((fmtTag & 0x3U) << 28U) | ((static_cast<uint32_t>(x) & 0x3FFU) << 16U) |
           (static_cast<uint32_t>(w) & 0x3FFU);
  }

  size_t fallbackSingleBand(int h, DirtyBand* outBands) {
    invalidateAll();
    outBands[0] = {0, static_cast<int16_t>(h)};
    stats_.lastFrameTotalLines = static_cast<uint32_t>(h);
    stats_.lastFrameDirtyLines = static_cast<uint32_t>(h);
    stats_.totalLinesSent += static_cast<uint64_t>(h);
    return 1U;
  }

  size_t planBandsInternal(int y, int h, uint32_t spanKey, const uint8_t* rowBase, size_t rowBytes, uint64_t seed,
                           DirtyBand* outBands, size_t maxBands) {
    size_t bandCount = 0U;
    int activeStart = -1;
    uint32_t dirtyLines = 0U;

    for (int r = 0; r < h; ++r) {
      const int panelY = y + r;
      const uint64_t h64 = hashScanline64(rowBase + static_cast<size_t>(r) * rowBytes, rowBytes, seed);
      const bool dirty = (rowSpanKey_[panelY] != spanKey) || (rowHash_[panelY] != h64);
      if (dirty) {
        rowSpanKey_[panelY] = spanKey;
        rowHash_[panelY] = h64;
        ++dirtyLines;
        if (activeStart < 0) {
          activeStart = r;
        }
      } else if (activeStart >= 0) {
        if (bandCount < maxBands) {
          outBands[bandCount++] = {static_cast<int16_t>(activeStart), static_cast<int16_t>(r - activeStart)};
        } else {
          outBands[maxBands - 1U].rowCount =
              static_cast<int16_t>(r - static_cast<int>(outBands[maxBands - 1U].startRow));
        }
        activeStart = -1;
      }
    }

    if (activeStart >= 0) {
      if (bandCount < maxBands) {
        outBands[bandCount++] = {static_cast<int16_t>(activeStart), static_cast<int16_t>(h - activeStart)};
      } else {
        outBands[maxBands - 1U].rowCount = static_cast<int16_t>(h - static_cast<int>(outBands[maxBands - 1U].startRow));
      }
    }

    stats_.lastFrameTotalLines = static_cast<uint32_t>(h);
    stats_.lastFrameDirtyLines = dirtyLines;
    stats_.totalLinesSent += dirtyLines;
    stats_.totalLinesSkipped += static_cast<uint64_t>(static_cast<uint32_t>(h) - dirtyLines);
    return bandCount;
  }

  uint64_t rowHash_[kLandscapeHeight]{};
  uint32_t rowSpanKey_[kLandscapeHeight]{};
  DirtyStats stats_{};
};

} // namespace BmoDisplay
