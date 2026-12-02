#include "Display.h"
#include "hal/SharedSPIBus.h"
#include <lvgl.h>
#include "runtime/RuntimeMetrics.h"
#include "Theme.h"
#include "LvFailureDisplay.h"

// One 20-line strip: the flush is synchronous, so a second strip would sit idle in scarce internal DMA RAM.
static lv_color_t* s_buf1 = nullptr;
static LGFX_TPager* s_gfx = nullptr;

static void lvgl_flush_cb(lv_disp_drv_t* drv, const lv_area_t* area, lv_color_t* color_p) {
    uint32_t w = area->x2 - area->x1 + 1;
    uint32_t h = area->y2 - area->y1 + 1;
    SharedSPILock bus;
    configASSERT(bus.locked());
    if (!bus.locked()) return;
    s_gfx->startWrite();
    s_gfx->setAddrWindow(area->x1, area->y1, w, h);
    // Blocking pushPixels prevents SPI bus contention with SX1262 radio on shared FSPI bus
    s_gfx->pushPixels((lgfx::swap565_t*)&color_p->full, w * h);
    s_gfx->endWrite();
    handheld::displayFlushed(millis());
    lv_disp_flush_ready(drv);
}

bool Display::begin() {
    if (!initializeSharedSPIBus()) return false;
    SharedSPILock bus;
    if (!bus.locked()) return false;
    if (!_gfx.init()) return false;
    _gfx.setRotation(3);  // Landscape: 480x222, keyboard-side down
    _gfx.setBrightness(0);
    _gfx.fillScreen(TFT_BLACK);

    Serial.printf("[DISPLAY] Initialized: %dx%d (rotation=3, LovyanGFX direct)\n",
                  _gfx.width(), _gfx.height());

    return true;
}

bool Display::beginLVGL() {
    s_gfx = &_gfx;
    handheld_lvgl_failure_display(handheld::showLvglFailure<LGFX_TPager>, s_gfx);

    lv_init();

    const uint32_t bufSize = Theme::SCREEN_W * 20;
    s_buf1 = (lv_color_t*)heap_caps_malloc(bufSize * sizeof(lv_color_t), MALLOC_CAP_DMA | MALLOC_CAP_8BIT);

    // Fall back to PSRAM if DMA-capable memory not available
    if (!s_buf1) s_buf1 = (lv_color_t*)ps_malloc(bufSize * sizeof(lv_color_t));

    if (!s_buf1) {
        Serial.println("[LVGL] FATAL: buffer allocation failed!");
        return false;
    }

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, s_buf1, nullptr, bufSize);

    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = Theme::SCREEN_W;
    disp_drv.ver_res = Theme::SCREEN_H;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    if (!lv_disp_drv_register(&disp_drv)) {
        Serial.println("[LVGL] FATAL: display registration failed!");
        heap_caps_free(s_buf1);
        s_buf1 = nullptr;
        return false;
    }

    Serial.printf("[LVGL] Display driver registered (%dx%d, 20-line DMA strip)\n",
                  Theme::SCREEN_W, Theme::SCREEN_H);
    return true;
}

void Display::setBrightness(uint8_t level) {
    _gfx.setBrightness(level);
}

void Display::sleep() {
    SharedSPILock bus;
    if (!bus.locked()) return;
    _gfx.sleep();
}

void Display::wakeup() {
    SharedSPILock bus;
    if (!bus.locked()) return;
    _gfx.wakeup();
}
