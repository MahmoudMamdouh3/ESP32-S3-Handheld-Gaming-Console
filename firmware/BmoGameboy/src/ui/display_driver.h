// SPDX-License-Identifier: MIT OR GPL-2.0-or-later
#pragma once

#include "dirty_line_tracker.h"
#include <stddef.h>
#include <stdint.h>

namespace BmoDisplayDriver {

void initPanelHardware(uint32_t spiClockHz);
void applySpiClock(uint32_t spiClockHz);
void fillPanelBlack();
void invalidateDirtyCache();
bool isHardwareGdmaActive();
BmoDisplay::DirtyStats getDirtyStats();

void pushWindowLocked(int x, int y, int w, int h, const uint16_t* data, size_t byteCount);
void pushWindowDirtyLocked(int x, int y, int w, int h, const uint16_t* data);
void pushIndexed8DirtyLocked(int x, int y, int w, int h, const uint8_t* raw8, const uint16_t* palette,
                             uint8_t indexMask, uint32_t paletteEpoch);

void beginRawWindowLocked(int x, int y, int w, int h);
void endRawWindowLocked();
void writeRawBytes(const uint8_t* data, size_t len);

} // namespace BmoDisplayDriver
