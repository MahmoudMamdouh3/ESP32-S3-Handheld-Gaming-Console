// SPDX-License-Identifier: MIT OR GPL-2.0-or-later
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O3,unroll-loops")
#endif

#include "display_driver.h"

#include "dirty_line_tracker.h"
#include "display_internal.h"
#include "display_pipeline.h"
#include "../hal/config.h"
#include "../hal/spi_arbiter.h"
#include <SPI.h>
#include <atomic>
#include <esp_heap_caps.h>
#include <string.h>

#if defined(ESP_PLATFORM)
#include <esp_memory_utils.h>
#endif

#if defined(ESP_PLATFORM) && defined(CONFIG_IDF_TARGET_ESP32S3)
#define BMO_USE_SPI2_GDMA 1
#include <esp_private/gdma.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/gdma_types.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#include <hal/spi_ll.h>
#pragma GCC diagnostic pop
#include <soc/gdma_channel.h>
#include <soc/lldesc.h>
#include <soc/spi_struct.h>
#else
#define BMO_USE_SPI2_GDMA 0
#endif

namespace BmoDisplayInternal {

Adafruit_ST7789 tft = Adafruit_ST7789(&SPI, TFT_CS, TFT_DC, TFT_RST); // NOLINT(bugprone-throwing-static-initialization)

} // namespace BmoDisplayInternal

namespace BmoDisplayDriver {

namespace {

constexpr uint8_t MADCTL_MY = 0x80;
constexpr uint8_t MADCTL_MV = 0x20;
constexpr uint8_t MADCTL_BGR = 0x08;
// Dual ping-pong internal DMA strips (2 x 5,120 B = 10,240 B total internal DRAM).
// CPU prepares strip N+1 while hardware GDMA clocks strip N over SPI2.
constexpr int kDmaStripRows = 8;
constexpr size_t kDmaStripBytes = 320U * static_cast<size_t>(kDmaStripRows) * sizeof(uint16_t);
constexpr size_t kDmaMinBytes = 65U;

uint8_t* s_dmaBuf[2] = {nullptr, nullptr};
BmoDisplay::DirtyLineTracker s_dirtyTracker;
std::atomic<bool> s_dirtyInvalidatePending{true};

#if BMO_USE_SPI2_GDMA
constexpr size_t kDescPerBuf = (kDmaStripBytes + LLDESC_MAX_NUM_PER_DESC - 1U) / LLDESC_MAX_NUM_PER_DESC;
gdma_channel_handle_t s_dmaTxChan = nullptr;
lldesc_t* s_dmaDesc[2] = {nullptr, nullptr};
std::atomic<TaskHandle_t> s_dmaWaiter{nullptr};
bool s_gdmaReady = false;

bool IRAM_ATTR onDmaTxEof(gdma_channel_handle_t chan, gdma_event_data_t* eventData, void* userData) {
  (void)chan;
  (void)eventData;
  (void)userData;
  BaseType_t woken = pdFALSE;
  TaskHandle_t waiter = s_dmaWaiter.exchange(nullptr, std::memory_order_acq_rel);
  if (waiter) {
    vTaskNotifyGiveFromISR(waiter, &woken);
  }
  return woken == pdTRUE;
}

void initSpi2Gdma() {
  if (s_gdmaReady) return;
  for (int i = 0; i < 2; ++i) {
    if (!s_dmaBuf[i]) {
      s_dmaBuf[i] = static_cast<uint8_t*>(heap_caps_malloc(kDmaStripBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    }
    if (!s_dmaDesc[i]) {
      s_dmaDesc[i] = static_cast<lldesc_t*>(
          heap_caps_malloc(kDescPerBuf * sizeof(lldesc_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    }
  }
  if (!s_dmaBuf[0] || !s_dmaBuf[1] || !s_dmaDesc[0] || !s_dmaDesc[1]) return;

  gdma_channel_alloc_config_t allocCfg = {};
  allocCfg.direction = GDMA_CHANNEL_DIRECTION_TX;
  if (gdma_new_ahb_channel(&allocCfg, &s_dmaTxChan) != ESP_OK || !s_dmaTxChan) return;

  const gdma_trigger_t spi2Trigger = {GDMA_TRIG_PERIPH_SPI, SOC_GDMA_TRIG_PERIPH_SPI2, SOC_GDMA_TRIG_PERIPH_SPI2_BUS};
  if (gdma_connect(s_dmaTxChan, spi2Trigger) != ESP_OK) {
    gdma_del_channel(s_dmaTxChan);
    s_dmaTxChan = nullptr;
    return;
  }

  gdma_transfer_config_t xferCfg = {};
  xferCfg.max_data_burst_size = 32U;
  xferCfg.access_ext_mem = false;
  gdma_config_transfer(s_dmaTxChan, &xferCfg);

  gdma_strategy_config_t stratCfg = {};
  stratCfg.owner_check = false;
  stratCfg.auto_update_desc = false;
  stratCfg.eof_till_data_popped = false;
  gdma_apply_strategy(s_dmaTxChan, &stratCfg);

  gdma_tx_event_callbacks_t cbs = {};
  cbs.on_trans_eof = onDmaTxEof;
  if (gdma_register_tx_event_callbacks(s_dmaTxChan, &cbs, nullptr) != ESP_OK) {
    gdma_disconnect(s_dmaTxChan);
    gdma_del_channel(s_dmaTxChan);
    s_dmaTxChan = nullptr;
    return;
  }
  s_gdmaReady = true;
}

// Scoped SPI2 TX-DMA guard: restores SPI2 FIFO/full-duplex state cleanly before SD I/O resumes.
class Spi2GdmaSession {
public:
  Spi2GdmaSession() : savedUserVal_(GPSPI2.user.val) {}

  ~Spi2GdmaSession() { finishAndRestore(); }

  Spi2GdmaSession(const Spi2GdmaSession&) = delete;
  Spi2GdmaSession& operator=(const Spi2GdmaSession&) = delete;

  void waitStripDone() {
    if (!inFlight_) return;
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50)) == 0U) {
      s_dmaWaiter.store(nullptr, std::memory_order_release);
    }
    while (GPSPI2.cmd.usr) {
    }
    inFlight_ = false;
  }

  void kickStrip(int bufIdx, size_t byteLen) {
    if (byteLen == 0U) return;
    waitStripDone();
    lldesc_setup_link(s_dmaDesc[bufIdx], s_dmaBuf[bufIdx], static_cast<int>(byteLen), false);
    gdma_stop(s_dmaTxChan);
    gdma_reset(s_dmaTxChan);
    spi_ll_dma_tx_fifo_reset(&GPSPI2);
    spi_ll_dma_tx_enable(&GPSPI2, true);
    spi_ll_enable_mosi(&GPSPI2, 1);
    spi_ll_enable_miso(&GPSPI2, 0);
    GPSPI2.user.doutdin = 0;
    spi_ll_set_mosi_bitlen(&GPSPI2, byteLen * 8U);
    spi_ll_clear_int_stat(&GPSPI2);
    spi_ll_apply_config(&GPSPI2);

    xTaskNotifyStateClear(nullptr);
    s_dmaWaiter.store(xTaskGetCurrentTaskHandle(), std::memory_order_release);
    gdma_start(s_dmaTxChan, reinterpret_cast<intptr_t>(s_dmaDesc[bufIdx]));
    spi_ll_user_start(&GPSPI2);
    inFlight_ = true;
  }

  void finishAndRestore() {
    if (restored_) return;
    waitStripDone();
    gdma_stop(s_dmaTxChan);
    spi_ll_dma_tx_enable(&GPSPI2, false);
    spi_ll_dma_tx_fifo_reset(&GPSPI2);
    GPSPI2.dma_conf.buf_afifo_rst = 1;
    GPSPI2.dma_conf.buf_afifo_rst = 0;
    GPSPI2.user.val = savedUserVal_;
    spi_ll_apply_config(&GPSPI2);
    restored_ = true;
  }

private:
  uint32_t savedUserVal_;
  bool inFlight_ = false;
  bool restored_ = false;
};
#else
void initSpi2Gdma() {
  if (!s_dmaBuf[0]) {
    s_dmaBuf[0] = static_cast<uint8_t*>(heap_caps_malloc(kDmaStripBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
  }
}
#endif

bool needsInternalBounce(const void* ptr) {
#if defined(ESP_PLATFORM)
  return ptr != nullptr && esp_ptr_external_ram(ptr);
#else
  (void)ptr;
  return false;
#endif
}

void writeChunkFallback(const uint8_t* src, size_t byteCount) {
  SpiArbiter::ScopedLock spiLock;
  if (s_dmaBuf[0] && needsInternalBounce(src)) {
    size_t offset = 0;
    while (offset < byteCount) {
      const size_t rem = byteCount - offset;
      const size_t chunk = (rem > kDmaStripBytes) ? kDmaStripBytes : rem;
      memcpy(s_dmaBuf[0], src + offset, chunk);
      SPI.writeBytes(s_dmaBuf[0], chunk);
      offset += chunk;
    }
    return;
  }
  SPI.writeBytes(src, byteCount);
}

// Caller MUST hold SpiArbiter::ScopedLock and have tft.startWrite() + setAddrWindow() active.
void streamRgb565PayloadInWindow(const uint8_t* src, size_t byteCount) {
#if BMO_USE_SPI2_GDMA
  if (s_gdmaReady && byteCount >= kDmaMinBytes) {
    Spi2GdmaSession dmaSession;
    int bufIdx = 0;
    size_t offset = 0U;
    while (offset < byteCount) {
      const size_t rem = byteCount - offset;
      const size_t chunk = (rem > kDmaStripBytes) ? kDmaStripBytes : rem;
      memcpy(s_dmaBuf[bufIdx], src + offset, chunk);
      dmaSession.kickStrip(bufIdx, chunk);
      bufIdx ^= 1;
      offset += chunk;
    }
    dmaSession.finishAndRestore();
    return;
  }
#endif
  writeChunkFallback(src, byteCount);
}

void expandIndexed8Rows(const uint8_t* rawRows, int w, int rowCount, const uint16_t* palette, uint8_t indexMask,
                        uint16_t* dst) {
  const size_t totalPixels = static_cast<size_t>(w) * static_cast<size_t>(rowCount);
  uint32_t* out32 = reinterpret_cast<uint32_t*>(dst);
  size_t p = 0U;
  while (p + 4U <= totalPixels) {
    const uint16_t p0 = palette[rawRows[p] & indexMask];
    const uint16_t p1 = palette[rawRows[p + 1U] & indexMask];
    const uint16_t p2 = palette[rawRows[p + 2U] & indexMask];
    const uint16_t p3 = palette[rawRows[p + 3U] & indexMask];
    out32[p >> 1U] = static_cast<uint32_t>(p0) | (static_cast<uint32_t>(p1) << 16U);
    out32[(p >> 1U) + 1U] = static_cast<uint32_t>(p2) | (static_cast<uint32_t>(p3) << 16U);
    p += 4U;
  }
  while (p < totalPixels) {
    dst[p] = palette[rawRows[p] & indexMask];
    ++p;
  }
}

void streamIndexed8BandInWindow(const uint8_t* rawBand, int w, int rowCount, const uint16_t* palette,
                                uint8_t indexMask) {
  SpiArbiter::ScopedLock spiLock;
  const int maxRowsPerStrip = static_cast<int>(kDmaStripBytes / (static_cast<size_t>(w) * sizeof(uint16_t)));
  const int rowsPerStrip = (maxRowsPerStrip > 0) ? maxRowsPerStrip : 1;

#if BMO_USE_SPI2_GDMA
  if (s_gdmaReady) {
    Spi2GdmaSession dmaSession;
    int bufIdx = 0;
    int row = 0;
    while (row < rowCount) {
      const int chunkRows = (rowCount - row > rowsPerStrip) ? rowsPerStrip : (rowCount - row);
      const size_t chunkBytes = static_cast<size_t>(chunkRows) * static_cast<size_t>(w) * sizeof(uint16_t);
      expandIndexed8Rows(rawBand + static_cast<size_t>(row) * static_cast<size_t>(w), w, chunkRows, palette, indexMask,
                         reinterpret_cast<uint16_t*>(s_dmaBuf[bufIdx]));
      dmaSession.kickStrip(bufIdx, chunkBytes);
      bufIdx ^= 1;
      row += chunkRows;
    }
    dmaSession.finishAndRestore();
    return;
  }
#endif
  if (!s_dmaBuf[0]) return;
  int row = 0;
  while (row < rowCount) {
    const int chunkRows = (rowCount - row > rowsPerStrip) ? rowsPerStrip : (rowCount - row);
    const size_t chunkBytes = static_cast<size_t>(chunkRows) * static_cast<size_t>(w) * sizeof(uint16_t);
    expandIndexed8Rows(rawBand + static_cast<size_t>(row) * static_cast<size_t>(w), w, chunkRows, palette, indexMask,
                       reinterpret_cast<uint16_t*>(s_dmaBuf[0]));
    SPI.writeBytes(s_dmaBuf[0], chunkBytes);
    row += chunkRows;
  }
}

} // namespace

void initPanelHardware(uint32_t spiClockHz) {
  using namespace BmoDisplayInternal;
  initSpi2Gdma();
  s_dirtyInvalidatePending.store(true, std::memory_order_release);
  SpiArbiter::ScopedLock spiLock;
  tft.init(TFT_WIDTH, TFT_HEIGHT);
  tft.setSPISpeed(spiClockHz);
  tft.setRotation(3);

  const uint8_t madctl = MADCTL_MY | MADCTL_MV | MADCTL_BGR;
  tft.sendCommand(0x36, &madctl, 1);

  tft.fillScreen(ST77XX_BLACK);
}

void applySpiClock(uint32_t spiClockHz) {
  s_dirtyInvalidatePending.store(true, std::memory_order_release);
  SpiArbiter::ScopedLock spiLock;
  BmoDisplayInternal::tft.setSPISpeed(spiClockHz);
}

void fillPanelBlack() {
  BmoDisplayInternal::invalidateMenuRenderCache();
  s_dirtyInvalidatePending.store(true, std::memory_order_release);
  SpiArbiter::ScopedLock spiLock;
  BmoDisplayInternal::tft.fillScreen(ST77XX_BLACK);
}

void invalidateDirtyCache() {
  s_dirtyInvalidatePending.store(true, std::memory_order_release);
}

bool isHardwareGdmaActive() {
#if BMO_USE_SPI2_GDMA
  return s_gdmaReady;
#else
  return false;
#endif
}

BmoDisplay::DirtyStats getDirtyStats() {
  return s_dirtyTracker.stats();
}

void pushWindowLocked(int x, int y, int w, int h, const uint16_t* data, size_t byteCount) {
  if (!data || byteCount == 0U || w <= 0 || h <= 0) return;
  s_dirtyInvalidatePending.store(true, std::memory_order_release);
  SpiArbiter::ScopedLock spiLock;
  BmoDisplayInternal::tft.startWrite();
  BmoDisplayInternal::tft.setAddrWindow(x, y, w, h);
  streamRgb565PayloadInWindow(reinterpret_cast<const uint8_t*>(data), byteCount);
  BmoDisplayInternal::tft.endWrite();
}

void pushWindowDirtyLocked(int x, int y, int w, int h, const uint16_t* data) {
  if (!data || w <= 0 || h <= 0) return;
  if (s_dirtyInvalidatePending.exchange(false, std::memory_order_acq_rel)) {
    s_dirtyTracker.invalidateAll();
  }
  BmoDisplay::DirtyBand bands[BmoDisplay::kMaxDirtyBands];
  const size_t bandCount = s_dirtyTracker.planDirtyBandsRgb565(x, y, w, h, data, bands, BmoDisplay::kMaxDirtyBands);
  if (bandCount == 0U) return;

  const size_t rowBytes = static_cast<size_t>(w) * sizeof(uint16_t);
  const uint8_t* base = reinterpret_cast<const uint8_t*>(data);

  SpiArbiter::ScopedLock spiLock;
  BmoDisplayInternal::tft.startWrite();
  for (size_t i = 0U; i < bandCount; ++i) {
    const int rowY = y + static_cast<int>(bands[i].startRow);
    const int rowH = static_cast<int>(bands[i].rowCount);
    BmoDisplayInternal::tft.setAddrWindow(x, rowY, w, rowH);
    streamRgb565PayloadInWindow(base + static_cast<size_t>(bands[i].startRow) * rowBytes,
                                static_cast<size_t>(rowH) * rowBytes);
  }
  BmoDisplayInternal::tft.endWrite();
}

void pushIndexed8DirtyLocked(int x, int y, int w, int h, const uint8_t* raw8, const uint16_t* palette,
                             uint8_t indexMask, uint32_t paletteEpoch) {
  if (!raw8 || !palette || w <= 0 || h <= 0) return;
  if (s_dirtyInvalidatePending.exchange(false, std::memory_order_acq_rel)) {
    s_dirtyTracker.invalidateAll();
  }
  BmoDisplay::DirtyBand bands[BmoDisplay::kMaxDirtyBands];
  const size_t bandCount =
      s_dirtyTracker.planDirtyBandsIndexed8(x, y, w, h, raw8, paletteEpoch, bands, BmoDisplay::kMaxDirtyBands);
  if (bandCount == 0U) return;

  SpiArbiter::ScopedLock spiLock;
  BmoDisplayInternal::tft.startWrite();
  for (size_t i = 0U; i < bandCount; ++i) {
    const int startRow = static_cast<int>(bands[i].startRow);
    const int rowH = static_cast<int>(bands[i].rowCount);
    BmoDisplayInternal::tft.setAddrWindow(x, y + startRow, w, rowH);
    streamIndexed8BandInWindow(raw8 + static_cast<size_t>(startRow) * static_cast<size_t>(w), w, rowH, palette,
                               indexMask);
  }
  BmoDisplayInternal::tft.endWrite();
}

void beginRawWindowLocked(int x, int y, int w, int h) {
  s_dirtyInvalidatePending.store(true, std::memory_order_release);
  SpiArbiter::lock();
  BmoDisplayInternal::tft.startWrite();
  BmoDisplayInternal::tft.setAddrWindow(x, y, w, h);
}

void endRawWindowLocked() {
  BmoDisplayInternal::tft.endWrite();
  SpiArbiter::unlock();
}

void writeRawBytes(const uint8_t* data, size_t len) {
  SPI.writeBytes(data, len);
}

} // namespace BmoDisplayDriver

void DisplayEmu::clearScreen() {
  waitForDisplay();
  BmoDisplayDriver::fillPanelBlack();
}

void DisplayEmu::pushPixels(int yOffset, const uint16_t* rowBuffer, int rowsToDraw) {
  waitForDisplay();
  BmoDisplayDriver::pushWindowLocked(BmoDisplayPipeline::OFFSET_X, BmoDisplayPipeline::OFFSET_Y + yOffset, 240,
                                     rowsToDraw, rowBuffer, static_cast<size_t>(240 * rowsToDraw) * sizeof(uint16_t));
}

void DisplayEmu::pushPixelsRaw(int yOffset, const uint16_t* rowBuffer, int rowsToDraw) {
  BmoDisplayDriver::invalidateDirtyCache();
  BmoDisplayInternal::tft.setAddrWindow(BmoDisplayPipeline::OFFSET_X, BmoDisplayPipeline::OFFSET_Y + yOffset, 240,
                                        rowsToDraw);
  SPI.writeBytes(reinterpret_cast<const uint8_t*>(rowBuffer), static_cast<size_t>(240 * rowsToDraw) * sizeof(uint16_t));
}

void DisplayEmu::pushPixelsAt(int x, int y, int w, int h, const uint16_t* buf) {
  waitForDisplay();
  BmoDisplayDriver::pushWindowLocked(x, y, w, h, buf, static_cast<size_t>(w) * static_cast<size_t>(h) * 2U);
}

void DisplayEmu::startDirectWindow(int x, int y, int w, int h) {
  waitForDisplay();
  BmoDisplayDriver::beginRawWindowLocked(x, y, w, h);
}

void DisplayEmu::writeWindowBytes(const uint8_t* data, size_t len) {
  SPI.writeBytes(data, len);
}

void DisplayEmu::endDirectWindow() {
  BmoDisplayDriver::endRawWindowLocked();
}
