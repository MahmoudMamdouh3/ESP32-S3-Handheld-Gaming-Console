// SPDX-License-Identifier: MIT OR GPL-2.0-or-later
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "ui/dirty_line_tracker.h"

namespace {

void assertViewport(int inW, int inH, int fbW, int fbH, int expX, int expY, int expW, int expH) {
  const auto vp = BmoDisplay::computeCenteredViewport(inW, inH, fbW, fbH);
  assert(vp.x == expX);
  assert(vp.y == expY);
  assert(vp.w == expW);
  assert(vp.h == expH);
}

void testLandscapeCenteredViewports() {
  struct Case {
    int inW;
    int inH;
    int fbW;
    int fbH;
    int expX;
    int expY;
    int expW;
    int expH;
  };
  static constexpr Case kCases[] = {
      {320, 224, 320, 224, 0, 8, 320, 224},   // Genesis
      {256, 224, 256, 224, 32, 8, 256, 224},  // SNES
      {224, 144, 224, 144, 48, 48, 224, 144}, // WonderSwan
      {160, 152, 160, 152, 80, 44, 160, 152}, // Neo Geo Pocket
      {160, 102, 160, 102, 80, 69, 160, 102}, // Atari Lynx
      {256, 192, 256, 192, 32, 24, 256, 192}, // ColecoVision
      {999, -5, 256, 224, 32, 8, 256, 224},   // Invalid dimensions fallback
  };
  for (const auto& c : kCases) {
    assertViewport(c.inW, c.inH, c.fbW, c.fbH, c.expX, c.expY, c.expW, c.expH);
  }
}

void testDirtyBandsRgb565AndCoalescing() {
  BmoDisplay::DirtyLineTracker tracker;
  BmoDisplay::DirtyBand bands[BmoDisplay::kMaxDirtyBands];
  std::vector<uint16_t> fb(320U * 240U, 0x1234U);

  // First frame: all 240 lines dirty as 1 contiguous band
  size_t count = tracker.planDirtyBandsRgb565(0, 0, 320, 240, fb.data(), bands, BmoDisplay::kMaxDirtyBands);
  assert(count == 1U);
  assert(bands[0].startRow == 0 && bands[0].rowCount == 240);
  assert(tracker.stats().lastFrameDirtyLines == 240U);

  // Identical second frame: 0 bands, 0 SPI bytes!
  count = tracker.planDirtyBandsRgb565(0, 0, 320, 240, fb.data(), bands, BmoDisplay::kMaxDirtyBands);
  assert(count == 0U);
  assert(tracker.stats().lastFrameDirtyLines == 0U);
  assert(tracker.stats().totalLinesSkipped == 240ULL);

  // Mutate two disjoint regions: rows 10..12 and single pixel on row 200
  fb[10U * 320U + 0U] ^= 0x0001U;
  fb[11U * 320U + 159U] ^= 0x8000U;
  fb[12U * 320U + 319U] ^= 0x0100U;
  fb[200U * 320U + 7U] ^= 0xFFFFU;

  count = tracker.planDirtyBandsRgb565(0, 0, 320, 240, fb.data(), bands, BmoDisplay::kMaxDirtyBands);
  assert(count == 2U);
  assert(bands[0].startRow == 10 && bands[0].rowCount == 3);
  assert(bands[1].startRow == 200 && bands[1].rowCount == 1);
  assert(tracker.stats().lastFrameDirtyLines == 4U);

  // Worst-case alternating dirty lines (120 disjoint bands) never overflows kMaxDirtyBands
  for (int y = 0; y < 240; y += 2) {
    fb[static_cast<size_t>(y) * 320U + 1U] ^= 0x55AAU;
  }
  count = tracker.planDirtyBandsRgb565(0, 0, 320, 240, fb.data(), bands, BmoDisplay::kMaxDirtyBands);
  assert(count == 120U);
  assert(bands[0].startRow == 0 && bands[0].rowCount == 1);
  assert(bands[119].startRow == 238 && bands[119].rowCount == 1);

  // Invalidate single band of rows -> only those rows re-emit
  tracker.invalidateRows(50, 5);
  count = tracker.planDirtyBandsRgb565(0, 0, 320, 240, fb.data(), bands, BmoDisplay::kMaxDirtyBands);
  assert(count == 1U);
  assert(bands[0].startRow == 50 && bands[0].rowCount == 5);
}

void testIndexed8AndPaletteEpochInvalidation() {
  BmoDisplay::DirtyLineTracker tracker;
  BmoDisplay::DirtyBand bands[BmoDisplay::kMaxDirtyBands];
  std::vector<uint8_t> doomFb(320U * 200U, 7U);

  // Initial DOOM frame at palette epoch 1 -> all 200 lines dirty
  size_t count = tracker.planDirtyBandsIndexed8(0, 20, 320, 200, doomFb.data(), 1U, bands, BmoDisplay::kMaxDirtyBands);
  assert(count == 1U);
  assert(bands[0].startRow == 0 && bands[0].rowCount == 200);

  // Same frame + same palette epoch -> 0 bands
  count = tracker.planDirtyBandsIndexed8(0, 20, 320, 200, doomFb.data(), 1U, bands, BmoDisplay::kMaxDirtyBands);
  assert(count == 0U);

  // Damage flash (palette epoch 2) with identical raw8 pixels -> full 200-line refresh!
  count = tracker.planDirtyBandsIndexed8(0, 20, 320, 200, doomFb.data(), 2U, bands, BmoDisplay::kMaxDirtyBands);
  assert(count == 1U);
  assert(bands[0].startRow == 0 && bands[0].rowCount == 200);

  // Switching viewport span (e.g. NES 256x240 @(32,0)) forces refresh of all lines
  std::vector<uint8_t> nesFb(256U * 240U, 7U);
  count = tracker.planDirtyBandsIndexed8(32, 0, 256, 240, nesFb.data(), 0U, bands, BmoDisplay::kMaxDirtyBands);
  assert(count == 1U);
  assert(bands[0].startRow == 0 && bands[0].rowCount == 240);
}

} // namespace

int main() {
  testLandscapeCenteredViewports();
  testDirtyBandsRgb565AndCoalescing();
  testIndexed8AndPaletteEpochInvalidation();
  std::puts("dirty_line_tracker_test: ALL PASSED");
  return 0;
}
