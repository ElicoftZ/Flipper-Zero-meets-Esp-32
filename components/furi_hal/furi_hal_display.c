/**
 * @file furi_hal_display.c
 * Display HAL — board-driven configuration via boards/board.h
 *
 * Flipper GUI: 128x64 mono → aspect-fit scaled and centered on display
 */

#include "furi_hal_display.h"
#include "furi_hal_diag.h"
#include "furi_hal_light.h"
#include "furi_hal_resources.h"
#include "furi_hal_spi_bus.h"
#include "boards/board.h"

#include <string.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lcd_panel_ops.h>
#include <freertos/semphr.h>
#include <nvs.h>

static const char* TAG = "FuriHalDisplay";

/* Display dimensions from board config */
#define LCD_H_RES BOARD_LCD_H_RES
#define LCD_V_RES BOARD_LCD_V_RES

/* Flipper framebuffer dimensions */
#define FB_WIDTH  128
#define FB_HEIGHT 64

/* Always-on left/right inset (in physical LCD pixels) kept as plain background
 * color so the UI never sits flush against the screen's left/right edges. A
 * board may override this in its board.h; otherwise this default applies
 * everywhere. Set to 0 to disable. */
#ifndef BOARD_LCD_SIDE_MARGIN
#define BOARD_LCD_SIDE_MARGIN 4
#endif
#define DISPLAY_SIDE_MARGIN BOARD_LCD_SIDE_MARGIN

/* Horizontal resolution actually available to the UI after reserving the
 * left/right margins. The aspect-fit below scales into this, then the result
 * is centered across the full LCD resolution — so the leftover on each side
 * is always >= the margin and is painted with the background color. */
#define USABLE_H_RES (LCD_H_RES - 2 * DISPLAY_SIDE_MARGIN)

/* Runtime display layout. Fill stretches the 128x64 framebuffer across every
 * physical pixel (1.875x horizontal, 2.109x vertical on the 240x135 glass);
 * Original aspect-fits the 2:1 canvas inside the 4 px side-margin inset
 * (232x116, centred with ~9 px bars top/bottom). The mode is selected on
 * first boot and can be changed live from Sound & Display. */
#define DISPLAY_MAX_SCALED_WIDTH  LCD_H_RES
#define DISPLAY_MAX_SCALED_HEIGHT LCD_V_RES

#define DISPLAY_MODE_NVS_NAMESPACE "desktop_ui"
#define DISPLAY_MODE_NVS_KEY       "display_mode"

static FuriHalDisplayMode display_mode = FuriHalDisplayModeFill;
static bool display_mode_configured = false;
static size_t display_scaled_width = DISPLAY_MAX_SCALED_WIDTH;
static size_t display_scaled_height = DISPLAY_MAX_SCALED_HEIGHT;
static size_t display_margin_x = 0;
static size_t display_margin_y = 0;

/* Colors from board config — both are set at runtime so the user can pick
 * UI Background (fg_color, the field that fills "unset" mono pixels) and
 * UI Foreground (bg_color, what fills "set" pixels = drawn UI elements). */
static uint16_t fg_color;
static uint16_t bg_color;

/* Background gradient. The LUT spans the FULL panel extent, not just the
 * scaled canvas, so the centering margins continue the same ramp instead
 * of showing a flat band at top and bottom. Rebuilt only when the setting
 * changes, so rendering costs one array read per row/column. */
#define GRAD_LUT_SIZE ((LCD_H_RES) > (LCD_V_RES) ? (LCD_H_RES) : (LCD_V_RES))
/* RGB565 gives red/blue only 32 levels, so a ramp across ~135-240px lands on
 * the same packed value for several pixels in a row and the steps read as hard
 * lines. Each ramp position therefore stores 4 ordered-dither variants; the
 * render picks one by pixel coordinate, which scatters each step boundary
 * across neighbouring pixels and reads as a smooth blend. */
/* Ordered dither LUT, one entry per panel row/column along the ramp axis.
 * Allocated on demand in furi_hal_display_set_bg_gradient() and released when
 * no gradient is configured: 1,920 bytes of internal .bss were permanently
 * reserved even for users who never enable a background gradient. */
#define GRAD_DITHER 4
static uint16_t (*grad_lut)[GRAD_DITHER];
static bool grad_enabled = false;
/* false = ramp runs down the panel (indexed by y), true = across it (by x). */
static bool grad_horizontal = false;

/* SPI configuration from board config */
#define LCD_SPI_HOST   BOARD_LCD_SPI_HOST
#define LCD_SPI_FREQ   BOARD_LCD_SPI_FREQ_HZ
#define LCD_CMD_BITS   BOARD_LCD_CMD_BITS
#define LCD_PARAM_BITS BOARD_LCD_PARAM_BITS

/* Stripe-based rendering: render & DMA-send N lines at a time.
 * Reduces DMA buffer from full-frame (~100KB) to a small stripe (~5KB). */
#define STRIPE_HEIGHT 8

static esp_lcd_panel_handle_t panel_handle = NULL;
static esp_lcd_panel_io_handle_t lcd_io_handle = NULL;
static uint16_t* rgb565_buf = NULL; // STRIPE_HEIGHT lines only
#if defined(BOARD_LCD_SW_DIM) && BOARD_LCD_SW_DIM
/* Software-dimming scratch buffer. Some panels (Cardputer-ADV) gate the whole
 * backlight rail through a load switch whose LC/LED load cannot be PWM-dimmed
 * below ~89%, so the HAL keeps the rail on and scales RGB565 pixel values here
 * instead. Same capacity as rgb565_buf, so direct-draw stripes are chunked to
 * fit. */
static uint16_t* dim_buf = NULL;
static volatile uint8_t sw_dim_level = 255;
static uint8_t rendered_dim_level = 255;
static uint8_t margin_dim_level = 255;
#define DISPLAY_SW_DIM_ENABLED 1
#define DISPLAY_DIM_LEVEL() sw_dim_level
#else
#define DISPLAY_SW_DIM_ENABLED 0
#define DISPLAY_DIM_LEVEL() ((uint8_t)255)
#endif
static SemaphoreHandle_t lcd_flush_done = NULL;
static StaticSemaphore_t lcd_flush_done_buf;
static uint8_t x_scale_lut[DISPLAY_MAX_SCALED_WIDTH];
static uint8_t y_scale_lut[DISPLAY_MAX_SCALED_HEIGHT];

/* True from furi_hal_display_sleep() until furi_hal_display_wake() completes.
 * Drawing into the panel in that window would push commands at a panel that is
 * in (or leaving) SLPOUT, so every draw entry point bails out while it is set. */
static volatile bool panel_suspended = false;
/* True while a direct-draw app (Meshtasic/Python) owns the panel. A backlight
 * change must not repaint the retained mono GUI frame over it; the app's next
 * direct stripe picks up the new software-dimming level by itself. */
static volatile bool direct_draw_active = false;

/* Last committed u8g2 tile buffer. Kept only as a pointer (the GUI's buffer is
 * static) so the panel can be fully repainted after a light-sleep wake: the
 * commit that was in flight when the system suspended is aborted mid-stripe,
 * and because the GUI only commits when the canvas is dirtied, that torn stripe
 * would otherwise stay on screen until something happened to redraw it. */
static const uint8_t* last_frame = NULL;
static uint32_t last_frame_size = 0;

/* The margin strips do not depend on the mono framebuffer. Track the layout
 * and palette that actually reached the panel so they are repainted only when
 * the layout, colors, gradient or wake state changes instead of on every GUI
 * frame. Besides saving ~90 KB of SPI traffic per original-mode frame, this
 * removes the visible margin stamping ahead of each animated stripe update. */
static uint16_t margin_fg_color = 0;
static uint16_t margin_bg_color = 0;
static bool margin_gradient = false;
static bool margin_gradient_horizontal = false;
static FuriHalDisplayMode margin_mode = FuriHalDisplayModeFill;
static uint32_t margin_epoch = 0; /* bumped whenever the panel GRAM was reset */
static uint32_t margin_painted_epoch = 0;

/* Partial frame refresh. The 320x170 panel is too large to resend every stripe
 * for a small UI change without visibly tearing; keep the previous mono frame
 * and skip stripes whose source pages did not change. If the palette, layout,
 * gradient or panel GRAM epoch changed, every stripe is repainted. */
static uint8_t previous_frame[FB_WIDTH * (FB_HEIGHT / 8)];
static bool previous_frame_valid = false;
static uint16_t rendered_fg_color = 0;
static uint16_t rendered_bg_color = 0;
static bool rendered_gradient = false;
static bool rendered_gradient_horizontal = false;
static uint32_t rendered_gradient_revision = 0;
static FuriHalDisplayMode rendered_mode = FuriHalDisplayModeFill;
static uint32_t rendered_panel_epoch = UINT32_MAX;
static uint32_t gradient_revision = 0;

/* ── Flush accounting ────────────────────────────────────────────────────
 * esp_lcd's SPI panel IO is created with trans_queue_depth = 1, so the single
 * transaction slot is handed back to the driver only from
 * on_color_trans_done. If that completion never arrives -- a CPU halt in the
 * middle of a stripe is the classic cause -- the *next*
 * esp_lcd_panel_draw_bitmap() blocks inside spi_device_queue_trans() with
 * portMAX_DELAY **while the caller holds the SPI bus mutex**. Every painter,
 * the GUI commit, the wake repaint and the input→notification hand-off then
 * wait forever: the screen stops updating and the wake key appears dead.
 *
 * Two invariants make that impossible:
 *   1. never halt with a stripe outstanding: furi_hal_display_drain(), run
 *      under the bus lock by furi_hal_display_sleep(), reaps it with a bound
 *      and refuses the halt when it does not land;
 *   2. never queue into a slot whose completion has not been seen: reap it
 *      with a bound, or fail closed and abandon the frame. Nothing here ever
 *      waits unbounded on a completion it merely hopes is still coming. */
#define FURI_HAL_DISPLAY_FLUSH_TIMEOUT_MS 120U /* one stripe is <1 ms on the wire */
#define FURI_HAL_DISPLAY_DRAIN_TIMEOUT_MS 250U /* pre-halt reap bound */
#define FURI_HAL_DISPLAY_DIAG_LIMIT      8U    /* skip/abort records before quiet */

/* 0 or 1: the esp_lcd transaction slot is owned by a stripe whose
 * on_color_trans_done has not been seen yet. */
static volatile uint32_t lcd_flush_inflight;
static volatile uint32_t lcd_flush_timeouts; /* completions that never landed */
static volatile uint32_t lcd_flush_aborts;   /* frames abandoned, fail-closed */
static volatile uint32_t lcd_diag_count;     /* bounded diag records written */
static volatile bool lcd_resume_marker;      /* log the first GUI frame after a resume */

static bool furi_hal_display_flush_done_callback(
    esp_lcd_panel_io_handle_t panel_io,
    esp_lcd_panel_io_event_data_t* edata,
    void* user_ctx) {
    UNUSED(panel_io);
    UNUSED(edata);
    UNUSED(user_ctx);

    /* The slot is free again. Drop the flag before signalling so a waiter that
     * receives the token also observes inflight == 0. */
    if(lcd_flush_inflight) lcd_flush_inflight--;

    BaseType_t yield = pdFALSE;
    if(lcd_flush_done) {
        xSemaphoreGiveFromISR(lcd_flush_done, &yield);
    }

    return yield == pdTRUE;
}

/* Queue one stripe. The caller holds the SPI bus lock. Returns false instead
 * of queueing when the previous completion is still missing, because queueing
 * there is the unbounded portMAX_DELAY wait inside esp_lcd that wedges the bus
 * mutex for every other task. */
static bool furi_hal_display_flush_issue(
    int x_start,
    int y_start,
    int x_end,
    int y_end,
    const uint16_t* data) {
    if(!panel_handle || !data) return false;

    if(lcd_flush_inflight) {
        /* A completion is still outstanding: give it a bound. If it does not
         * land the slot is gone and we must not touch the panel again. */
        if(!lcd_flush_done ||
           xSemaphoreTake(lcd_flush_done, pdMS_TO_TICKS(FURI_HAL_DISPLAY_DRAIN_TIMEOUT_MS)) !=
               pdTRUE) {
            lcd_flush_timeouts++;
            return false;
        }
        lcd_flush_inflight = 0;
    } else if(lcd_flush_done) {
        /* Quiescent. Drop a token left by a stripe whose waiter already gave
         * up, so the wait below matches this transaction and not the last. */
        xSemaphoreTake(lcd_flush_done, 0);
    }

    lcd_flush_inflight = 1;
    if(esp_lcd_panel_draw_bitmap(panel_handle, x_start, y_start, x_end, y_end, data) != ESP_OK) {
        lcd_flush_inflight = 0;
        if(lcd_flush_done) xSemaphoreTake(lcd_flush_done, 0);
        return false;
    }

    return true;
}

#if DISPLAY_SW_DIM_ENABLED
/* Integer square root for the software-dimming gamma curve. */
static uint32_t display_isqrt(uint32_t x) {
    uint32_t res = 0;
    uint32_t bit = 1u << 30;
    while(bit > x) bit >>= 2;
    while(bit) {
        if(x >= res + bit) {
            x -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

/* Convert a 0..255 backlight level into a 0..256 RGB565 code multiplier.
 * Displays have ~gamma 2.0, so scaling code values linearly makes low
 * brightness look almost black. sqrt(level/255) keeps perceived brightness
 * roughly proportional to the level and visible down to the 5% setting. */
static inline uint32_t display_dim_scale(uint8_t level) {
    if(level == 0) return 0;
    if(level >= 255) return 256;
    return display_isqrt((uint32_t)level * 257u); /* sqrt(level * 65536 / 255) */
}

/* Scale a byte-swapped RGB565 pixel. Display buffers store the high byte
 * first in memory (see display_pack_swap and BOARD_LCD_FG_COLOR), so swap
 * before splitting into 5/6/5 components and swap back when repacking. */
static inline uint16_t display_dim_color(uint16_t color, uint32_t scale) {
    if(scale >= 256u) return color;
    if(scale == 0) return 0;
    uint16_t v = (uint16_t)((color << 8) | (color >> 8));
    uint32_t r = (v >> 11) & 0x1F;
    uint32_t g = (v >> 5) & 0x3F;
    uint32_t b = v & 0x1F;
    r = (r * scale + 127u) >> 8;
    g = (g * scale + 127u) >> 8;
    b = (b * scale + 127u) >> 8;
    v = (uint16_t)((r << 11) | (g << 5) | b);
    return (uint16_t)((v << 8) | (v >> 8));
}
#endif

/* Queue a colour transfer, applying software dimming for boards that need it.
 * The caller holds the SPI bus lock and must ensure width*height fits in
 * rgb565_buf/dim_buf. */
static bool display_flush_dimmed(
    int x_start,
    int y_start,
    int x_end,
    int y_end,
    const uint16_t* data,
    uint8_t dim) {
#if DISPLAY_SW_DIM_ENABLED
    if(dim < 255) {
        if(!data || x_end <= x_start || y_end <= y_start) return false;
        if(!dim_buf) {
            return furi_hal_display_flush_issue(x_start, y_start, x_end, y_end, data);
        }
        const size_t pixels =
            (size_t)(x_end - x_start) * (size_t)(y_end - y_start);
        if(pixels > (size_t)LCD_H_RES * STRIPE_HEIGHT) return false;
        const uint32_t scale = display_dim_scale(dim);
        for(size_t i = 0; i < pixels; i++) {
            dim_buf[i] = display_dim_color(data[i], scale);
        }
        return furi_hal_display_flush_issue(
            x_start, y_start, x_end, y_end, dim_buf);
    }
#else
    (void)dim;
#endif
    return furi_hal_display_flush_issue(x_start, y_start, x_end, y_end, data);
}

/* Wait, bounded, for the stripe queued by furi_hal_display_flush_issue(). On
 * timeout the in-flight flag deliberately stays set: the next issue() has to
 * reap the completion or refuse to touch the panel, never queue behind it. */
static bool furi_hal_display_flush_wait(uint32_t timeout_ms) {
    if(!lcd_flush_done) return true;

    if(xSemaphoreTake(lcd_flush_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        lcd_flush_timeouts++;
        return false;
    }
    lcd_flush_inflight = 0;

    return true;
}

bool furi_hal_display_drain(uint32_t timeout_ms) {
    if(!panel_handle) return true;

    if(!lcd_flush_inflight) {
        /* Nothing outstanding. Drop a stray token from a stripe whose waiter
         * timed out so it cannot be mistaken for the next completion. */
        if(lcd_flush_done) xSemaphoreTake(lcd_flush_done, 0);
        return true;
    }

    if(!lcd_flush_done) return false;

    if(xSemaphoreTake(lcd_flush_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        lcd_flush_timeouts++;
        return false;
    }

    lcd_flush_inflight = 0;
    return true;
}

bool furi_hal_display_draw_bitmap_sync(
    int x_start,
    int y_start,
    int x_end,
    int y_end,
    const uint16_t* data) {
    if(!panel_handle || !data || panel_suspended) return false;

    furi_hal_spi_bus_lock();
    bool ok = false;
    if(!panel_suspended) {
        const int width = x_end - x_start;
        const int height = y_end - y_start;
        const uint8_t dim = DISPLAY_DIM_LEVEL();
#if DISPLAY_SW_DIM_ENABLED
        if(dim < 255 && dim_buf && width > 0 && height > 0) {
            /* Direct-draw callers may hand over stripes taller than
             * STRIPE_HEIGHT (Meshtasic sends 16 rows); split them into chunks
             * that fit the software-dimming scratch buffer. */
            const size_t max_pixels = (size_t)LCD_H_RES * STRIPE_HEIGHT;
            size_t max_rows = max_pixels / (size_t)width;
            if(max_rows < 1) max_rows = 1;
            ok = true;
            for(int row = 0; ok && row < height; row += (int)max_rows) {
                int rows = height - row;
                if((size_t)rows > max_rows) rows = (int)max_rows;
                ok = display_flush_dimmed(
                         x_start, y_start + row, x_end, y_start + row + rows,
                         data + (size_t)row * (size_t)width, dim) &&
                     furi_hal_display_flush_wait(FURI_HAL_DISPLAY_FLUSH_TIMEOUT_MS);
            }
        } else
#endif
        if(width > 0 && height > 0) {
            ok = display_flush_dimmed(
                     x_start, y_start, x_end, y_end, data, dim) &&
                 furi_hal_display_flush_wait(FURI_HAL_DISPLAY_FLUSH_TIMEOUT_MS);
        }
        /* Direct-draw apps own the panel outside the mono framebuffer. Drop the
         * partial-refresh and margin caches so the next GUI commit repaints
         * every stripe and the outer bars with the desktop background instead
         * of leaving app pixels behind where the GUI frame did not change. */
        if(ok) direct_draw_active = true;
        previous_frame_valid = false;
        margin_painted_epoch = margin_epoch - 1;
    }
    furi_hal_spi_bus_unlock();
    return ok;
}

void furi_hal_display_invalidate(void) {
    furi_hal_spi_bus_lock();
    previous_frame_valid = false;
    margin_painted_epoch = margin_epoch - 1;
    furi_hal_spi_bus_unlock();
}

static bool display_fill_color(uint16_t color);

static bool display_mode_nvs_load(FuriHalDisplayMode* out) {
    nvs_handle_t nvs;
    if(nvs_open(DISPLAY_MODE_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return false;
    uint8_t raw = 0;
    const esp_err_t err = nvs_get_u8(nvs, DISPLAY_MODE_NVS_KEY, &raw);
    nvs_close(nvs);
    if(err != ESP_OK) return false;
    if(raw != FuriHalDisplayModeOriginal && raw != FuriHalDisplayModeFill) {
        raw = FuriHalDisplayModeFill;
    }
    *out = (FuriHalDisplayMode)raw;
    return true;
}

static bool display_mode_nvs_save(FuriHalDisplayMode mode) {
    nvs_handle_t nvs;
    if(nvs_open(DISPLAY_MODE_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        ESP_LOGW(TAG, "display mode: NVS open failed");
        return false;
    }
    bool ok = nvs_set_u8(nvs, DISPLAY_MODE_NVS_KEY, (uint8_t)mode) == ESP_OK;
    if(ok) ok = nvs_commit(nvs) == ESP_OK;
    nvs_close(nvs);
    if(!ok) ESP_LOGW(TAG, "display mode: NVS save failed");
    return ok;
}

static void furi_hal_display_init_scale_lut(void) {
    for(size_t x = 0; x < display_scaled_width; x++) {
        x_scale_lut[x] = (x * FB_WIDTH) / display_scaled_width;
    }

    for(size_t y = 0; y < display_scaled_height; y++) {
        y_scale_lut[y] = (y * FB_HEIGHT) / display_scaled_height;
    }
}

/* Caller holds the SPI bus lock during live changes, or is single-threaded
 * during init. */
static void furi_hal_display_set_layout_unlocked(FuriHalDisplayMode mode) {
    if(mode != FuriHalDisplayModeOriginal && mode != FuriHalDisplayModeFill) {
        mode = FuriHalDisplayModeFill;
    }
    display_mode = mode;

    if(mode == FuriHalDisplayModeFill) {
        display_scaled_width = LCD_H_RES;
        display_scaled_height = LCD_V_RES;
        display_margin_x = 0;
        display_margin_y = 0;
    } else {
        size_t sw;
        size_t sh;
        if((USABLE_H_RES * FB_HEIGHT) <= (LCD_V_RES * FB_WIDTH)) {
            sw = USABLE_H_RES;
            sh = (USABLE_H_RES * FB_HEIGHT) / FB_WIDTH;
        } else {
            sh = LCD_V_RES;
            sw = (LCD_V_RES * FB_WIDTH) / FB_HEIGHT;
        }
        display_scaled_width = sw;
        display_scaled_height = sh;
        display_margin_x = (LCD_H_RES - sw) / 2;
        display_margin_y = (LCD_V_RES - sh) / 2;
    }

    furi_hal_display_init_scale_lut();
}

bool furi_hal_display_mode_is_configured(void) {
    return display_mode_configured;
}

FuriHalDisplayMode furi_hal_display_get_mode(void) {
    return display_mode;
}

void furi_hal_display_set_mode(FuriHalDisplayMode mode) {
    if(mode != FuriHalDisplayModeOriginal && mode != FuriHalDisplayModeFill) {
        mode = FuriHalDisplayModeFill;
    }

    furi_hal_spi_bus_lock();
    furi_hal_display_set_layout_unlocked(mode);
    /* Force margin geometry to be repainted on the next frame after a mode
     * switch; the layout changed even if colors did not. */
    margin_painted_epoch = margin_epoch - 1;
    const uint8_t* frame = last_frame;
    const uint32_t frame_size = last_frame_size;
    furi_hal_spi_bus_unlock();

    display_mode_configured = display_mode_nvs_save(mode);

    if(panel_handle && !panel_suspended) {
        if(frame) {
            furi_hal_display_commit(frame, frame_size);
        } else if(!display_fill_color(fg_color)) {
            ESP_LOGW(TAG, "display mode clear aborted");
        }
    }
}

static bool display_fill_color(uint16_t color) {
#if CONFIG_SPIRAM
    /* PSRAM boards (T-Embed) already own a full-width STRIPE_HEIGHT DMA buffer.
     * Reuse it instead of allocating a transient 640-byte line and sending 170
     * one-line transactions: the boot/mode-switch clear drops to 22 stripes. */
    if(rgb565_buf) {
        const size_t pixels = LCD_H_RES * STRIPE_HEIGHT;
        for(size_t i = 0; i < pixels; i++) rgb565_buf[i] = color;
        bool ok = true;
        furi_hal_spi_bus_lock();
        const uint8_t dim = DISPLAY_DIM_LEVEL();
        for(size_t y = 0; y < LCD_V_RES; y += STRIPE_HEIGHT) {
            size_t chunk_h = LCD_V_RES - y;
            if(chunk_h > STRIPE_HEIGHT) chunk_h = STRIPE_HEIGHT;
            /* Bounded per stripe: abandon on the first completion that does
             * not land instead of queueing behind a dead slot. */
            if(!display_flush_dimmed(
                   0, (int)y, LCD_H_RES, (int)(y + chunk_h), rgb565_buf, dim) ||
               !furi_hal_display_flush_wait(FURI_HAL_DISPLAY_FLUSH_TIMEOUT_MS)) {
                ok = false;
                break;
            }
        }
        furi_hal_spi_bus_unlock();
        return ok;
    }
#endif
    uint16_t* line = heap_caps_malloc(LCD_H_RES * sizeof(uint16_t), MALLOC_CAP_DMA);
    if(!line) return false;
    for(int i = 0; i < LCD_H_RES; i++) line[i] = color;
    bool ok = true;
    furi_hal_spi_bus_lock();
    const uint8_t dim = DISPLAY_DIM_LEVEL();
    for(int y = 0; y < LCD_V_RES; y++) {
        /* Bounded per stripe: on the first completion that does not land the
         * fill is abandoned rather than queued behind a dead slot (see the
         * flush-accounting comment above). */
        if(!display_flush_dimmed(0, y, LCD_H_RES, y + 1, line, dim) ||
           !furi_hal_display_flush_wait(FURI_HAL_DISPLAY_FLUSH_TIMEOUT_MS)) {
            ok = false;
            break;
        }
    }
    furi_hal_spi_bus_unlock();
    free(line);

    return ok;
}

/* RGB888 -> RGB565 with the ESP32-S3 SPI byte swap. Mirrors
 * ui_color_pack_swap() in components/notification/notification.c. */
static inline uint16_t display_pack_swap(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t v = ((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3);
    return ((v & 0xFF) << 8) | (v >> 8);
}

/* Background color for one panel row: the gradient when enabled, else the
 * flat UI Background. phase = pixel coordinate along the orthogonal axis. */
static inline uint16_t display_row_color(size_t panel_y, size_t phase) {
    if(!grad_enabled || grad_horizontal) return fg_color;
    if(panel_y >= LCD_V_RES) panel_y = LCD_V_RES - 1;
    return grad_lut[panel_y][phase & (GRAD_DITHER - 1)];
}

/* Column colour for the horizontal ramp. */
static inline uint16_t display_col_color(size_t panel_x, size_t phase) {
    if(!grad_enabled || !grad_horizontal) return fg_color;
    if(panel_x >= LCD_H_RES) panel_x = LCD_H_RES - 1;
    return grad_lut[panel_x][phase & (GRAD_DITHER - 1)];
}

void furi_hal_display_set_bg_gradient(
    const uint32_t* stops_rgb888, uint8_t count, uint8_t mode, bool horizontal) {
    /* Serialize LUT updates with display rendering. */
    furi_hal_spi_bus_lock();
    /* Fewer than two stops is not a gradient -- fall back to the flat color. */
    if(!stops_rgb888 || count < 2) {
        grad_enabled = false;
        gradient_revision++;
        if(grad_lut) {
            free(grad_lut);
            grad_lut = NULL;
        }
        furi_hal_spi_bus_unlock();
        return;
    }
    if(count > FURI_HAL_DISPLAY_GRADIENT_MAX_STOPS) {
        count = FURI_HAL_DISPLAY_GRADIENT_MAX_STOPS;
    }

    if(!grad_lut) {
        const size_t grad_bytes = GRAD_LUT_SIZE * GRAD_DITHER * sizeof(uint16_t);
#if CONFIG_SPIRAM
        /* CPU-only lookup table: on PSRAM boards keep it out of internal DRAM.
         * Gradient rendering reads it sequentially, so the PSRAM cache handles
         * it while the scarce internal pool stays free for stacks/DMA. */
        grad_lut = heap_caps_malloc(grad_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if(!grad_lut) {
            grad_lut = heap_caps_malloc(
                grad_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT | MALLOC_CAP_DEFAULT);
        }
#else
        grad_lut = heap_caps_malloc(
            grad_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT | MALLOC_CAP_DEFAULT);
#endif
        if(!grad_lut) {
            /* Out of memory: keep the flat background instead of crashing.
             * Identical visuals to "gradient disabled" in the settings. */
            ESP_LOGE(TAG, "Failed to allocate gradient LUT (%d bytes)",
                     (int)(GRAD_LUT_SIZE * GRAD_DITHER * sizeof(uint16_t)));
            furi_hal_spi_bus_unlock();
            return;
        }
    }

    grad_horizontal = horizontal;
    const size_t extent = horizontal ? LCD_H_RES : LCD_V_RES;

    for(size_t y = 0; y < extent; y++) {
        /* t = position along the ramp axis, 0..255 fixed point. */
        uint32_t t = (extent > 1) ? (uint32_t)(y * 255U) / (extent - 1) : 0;

        if(mode == FuriHalDisplayGradientMirror) {
            /* Ramp down to the middle and back, so top and bottom edges match. */
            t = (t <= 127) ? (t * 2) : ((255 - t) * 2);
            if(t > 255) t = 255;
        }

        uint8_t r, g, b;
        if(mode == FuriHalDisplayGradientBands) {
            /* Hard steps: N equal bands, no blending at all. */
            uint32_t idx = (t * count) / 256;
            if(idx >= count) idx = count - 1;
            uint32_t c = stops_rgb888[idx];
            r = (c >> 16) & 0xFF;
            g = (c >> 8) & 0xFF;
            b = c & 0xFF;
        } else {
            uint32_t span = count - 1;    /* number of segments */
            uint32_t pos = t * span;      /* 0 .. 255*span */
            uint32_t i = pos / 256;
            if(i >= span) i = span - 1;
            uint32_t f = pos - (i * 256); /* blend factor in segment, 0..255 */
            if(f > 255) f = 255;

            if(mode == FuriHalDisplayGradientSmooth) {
                /* smoothstep f^2*(3-2f): colors linger near each stop. */
                f = (f * f * (3 * 255 - 2 * f)) / (255 * 255);
                if(f > 255) f = 255;
            }

            uint32_t c0 = stops_rgb888[i];
            uint32_t c1 = stops_rgb888[i + 1];
            r = (uint8_t)((((c0 >> 16) & 0xFF) * (255 - f) + ((c1 >> 16) & 0xFF) * f) / 255);
            g = (uint8_t)((((c0 >> 8) & 0xFF) * (255 - f) + ((c1 >> 8) & 0xFF) * f) / 255);
            b = (uint8_t)(((c0 & 0xFF) * (255 - f) + (c1 & 0xFF) * f) / 255);
        }
        /* Ordered dither: nudge each channel by a fraction of one
         * quantisation step before packing. Red/blue quantise to 8/255,
         * green to 4/255, so the offsets are scaled per channel. */
        static const uint8_t bayer[GRAD_DITHER] = {0, 2, 1, 3};
        for(size_t d = 0; d < GRAD_DITHER; d++) {
            uint32_t rd = r + bayer[d] * 2; /* 5-bit channel: step 8 -> 0,4,2,6 */
            uint32_t gd = g + bayer[d];     /* 6-bit channel: step 4 -> 0,2,1,3 */
            uint32_t bd = b + bayer[d] * 2;
            if(rd > 255) rd = 255;
            if(gd > 255) gd = 255;
            if(bd > 255) bd = 255;
            grad_lut[y][d] = display_pack_swap((uint8_t)rd, (uint8_t)gd, (uint8_t)bd);
        }
    }
    grad_enabled = true;
    gradient_revision++;
    furi_hal_spi_bus_unlock();
}

/* Paint a rectangle with the background: one gradient row/col per pixel when
 * the gradient is on, otherwise a flat fill. Chunks vertically at STRIPE_HEIGHT
 * to stay within the buffer capacity. Caller must hold the SPI bus lock.
 * Returns false when a stripe could not be queued or drained (fail closed: the
 * caller abandons the frame instead of queueing into an owned slot). */
static bool display_paint_bg_rect(
    size_t x,
    size_t y,
    size_t w,
    size_t h,
    uint8_t dim) {
    if(w == 0 || h == 0 || w > LCD_H_RES) return true;

    for(size_t y_off = 0; y_off < h; y_off += STRIPE_HEIGHT) {
        size_t chunk_h = h - y_off;
        if(chunk_h > STRIPE_HEIGHT) chunk_h = STRIPE_HEIGHT;

        for(size_t row = 0; row < chunk_h; row++) {
            uint16_t* dst = &rgb565_buf[row * w];
            const size_t panel_y = y + y_off + row;
            if(grad_enabled && grad_horizontal) {
                /* Ramp varies across the row; dither phase comes from y. */
                for(size_t i = 0; i < w; i++) {
                    dst[i] = display_col_color(x + i, panel_y);
                }
            } else if(grad_enabled) {
                for(size_t i = 0; i < w; i++) {
                    dst[i] = display_row_color(panel_y, x + i);
                }
            } else {
                for(size_t i = 0; i < w; i++) dst[i] = fg_color;
            }
        }

        if(!display_flush_dimmed(
               x, y + y_off, x + w, y + y_off + chunk_h, rgb565_buf, dim) ||
           !furi_hal_display_flush_wait(FURI_HAL_DISPLAY_FLUSH_TIMEOUT_MS)) {
            return false;
        }
    }

    return true;
}

void furi_hal_display_init(void) {
    ESP_LOGI(TAG, "Initializing display for %s", BOARD_NAME);
    furi_hal_spi_bus_init();
    if(!lcd_flush_done) {
        /* LCD completion is given from the SPI ISR, so the semaphore lives in
         * internal RAM rather than the default heap (PSRAM on T-Embed). */
        lcd_flush_done = xSemaphoreCreateBinaryStatic(&lcd_flush_done_buf);
        ESP_ERROR_CHECK(lcd_flush_done ? ESP_OK : ESP_ERR_NO_MEM);
    }

    /* Initialize SPI bus */
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = gpio_lcd_din.pin,
        /* On shared-bus boards the LCD and SD card sit on the same SPI host, so
         * the bus must carry the SD MISO line (the LCD itself is write-only).
         * Boards that put the SD card on a SEPARATE host (e.g. Cardputer: LCD on
         * SPI2, SD on SPI3) define BOARD_PIN_LCD_SPI_MISO = -1 so we do NOT claim
         * the SD MISO pin here — otherwise that GPIO is owned by two SPI buses at
         * once and bus init fails / the panel never drives. */
#if defined(BOARD_PIN_LCD_SPI_MISO)
        .miso_io_num = BOARD_PIN_LCD_SPI_MISO,
#else
        .miso_io_num = gpio_sdcard_miso.pin,
#endif
        .sclk_io_num = gpio_lcd_clk.pin,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_H_RES * STRIPE_HEIGHT * sizeof(uint16_t),
    };
    esp_err_t spi_err = spi_bus_initialize(LCD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    /* ESP_ERR_INVALID_STATE is OK — bus may already be initialized by SubGHz on shared-bus boards */
    if(spi_err != ESP_OK && spi_err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(spi_err);
    }

    /* Create panel IO (SPI) */
    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = gpio_lcd_dc.pin,
        .cs_gpio_num = gpio_lcd_cs.pin,
        .pclk_hz = LCD_SPI_FREQ,
        .lcd_cmd_bits = LCD_CMD_BITS,
        .lcd_param_bits = LCD_PARAM_BITS,
        .spi_mode = 0,
        .trans_queue_depth = 1,
        .on_color_trans_done = furi_hal_display_flush_done_callback,
        .user_ctx = NULL,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(LCD_SPI_HOST, &io_config, &io_handle));
    /* Kept so furi_hal_display_sleep()/wake() can send the real ST7789 SLPIN /
     * SLPOUT commands, which esp_lcd exposes only through the IO handle. */
    lcd_io_handle = io_handle;

    const bool has_lcd_reset_gpio = gpio_lcd_rst.pin != UINT16_MAX;

    /* Create ST7789 panel */
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = has_lcd_reset_gpio ? (int)gpio_lcd_rst.pin : -1,
#if defined(BOARD_LCD_COLOR_ORDER_BGR) && BOARD_LCD_COLOR_ORDER_BGR
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
#else
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
#endif
        .bits_per_pixel = 16,
    };
    /* --- Bring the ST7789 to a known-clean state, every boot --------------
     * A software reset (esp_restart) does NOT power-cycle the display: the
     * ST7789 keeps every register — MADCTL/colour-order, COLMOD, inversion,
     * rotation. That happens after an `esptool` flash *and* after switching
     * back from the Bruce firmware (multi-boot). Bruce/TFT_eSPI configures
     * the panel differently, and if any of that lingers the R/B channels end
     * up swapped — Flipper orange shows up as blue — until the user pulls the
     * battery (a real cold boot). So we do what a thorough driver (TFT_eSPI)
     * does on every init: hardware-reset pulse → SWRESET command → full panel
     * init → re-assert COLMOD. After that the panel is in *our* configuration
     * regardless of what ran before. */

    /* 1) Hardware reset pulse on RESX when the board wires one. Boards with
     * RESX tied to chip reset and no GPIO reset (e.g. T-Embed) rely on the
     * software reset inside esp_lcd_panel_reset() instead. */
    if(has_lcd_reset_gpio) {
        gpio_config_t rst_cfg = {
            .mode = GPIO_MODE_OUTPUT,
            .pin_bit_mask = 1ULL << gpio_lcd_rst.pin,
        };
        gpio_config(&rst_cfg);
        gpio_set_level((gpio_num_t)gpio_lcd_rst.pin, 1);   /* ensure a clean falling edge */
        vTaskDelay(pdMS_TO_TICKS(2));
        gpio_set_level((gpio_num_t)gpio_lcd_rst.pin, 0);   /* assert reset (active low) */
        vTaskDelay(pdMS_TO_TICKS(2));                      /* RESX min low is 10us; be generous */
        gpio_set_level((gpio_num_t)gpio_lcd_rst.pin, 1);   /* release reset */
        vTaskDelay(pdMS_TO_TICKS(120));                     /* ST7789: wait ≥120ms after reset */
    }

    /* No SWRESET here: esp_lcd_panel_reset() below issues its own hardware
     * reset and waits again, so a software reset on top of the RESX pulse only
     * cost 120 ms of boot. One reset path, one settle time. */
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_config, &panel_handle));

    /* 3) esp_lcd does another RESX pulse, then SLPOUT + COLMOD + MADCTL. */
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));

    /* Display orientation and corrections from board config (these (re)write
     * MADCTL with our colour order + mirror/swap bits, and INVON/INVOFF). */
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, BOARD_LCD_INVERT_COLOR));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_handle, BOARD_LCD_SWAP_XY));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_handle, BOARD_LCD_MIRROR_X, BOARD_LCD_MIRROR_Y));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_handle, BOARD_LCD_GAP_X, BOARD_LCD_GAP_Y));

    /* 4) Belt-and-suspenders: pin down pixel format + normal display mode.
     *    COLMOD 0x55 = 16 bits/pixel (RGB565) — matches bits_per_pixel=16 above;
     *    NORON (0x13) = normal display mode (not partial/idle). Both are no-ops
     *    when the state is already right and cost nothing. */
    {
        const uint8_t colmod = 0x55;
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io_handle, 0x3A /* COLMOD */, &colmod, 1));
    }
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io_handle, 0x13 /* NORON */, NULL, 0));

    /* Turn on display */
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));

    fg_color = BOARD_LCD_FG_COLOR;
    bg_color = BOARD_LCD_BG_COLOR;

    FuriHalDisplayMode initial_mode = FuriHalDisplayModeFill;
    display_mode_configured = display_mode_nvs_load(&initial_mode);
    furi_hal_display_set_layout_unlocked(initial_mode);

    /* Allocate DMA-capable RGB565 stripe buffer (STRIPE_HEIGHT lines only).
     * Sized to the full LCD width so the same scratch buffer can paint the
     * full-width top/bottom margin strips as well as the scaled UI stripes. */
    size_t stripe_bytes = LCD_H_RES * STRIPE_HEIGHT * sizeof(uint16_t);
    rgb565_buf = heap_caps_malloc(stripe_bytes, MALLOC_CAP_DMA);
    if(!rgb565_buf) {
        ESP_LOGE(TAG, "Failed to allocate RGB565 stripe buffer (%d bytes)",
                 (int)stripe_bytes);
        return;
    }
#if DISPLAY_SW_DIM_ENABLED
    dim_buf = heap_caps_malloc(stripe_bytes, MALLOC_CAP_DMA);
    if(!dim_buf) {
        ESP_LOGW(TAG, "Failed to allocate software-dimming buffer (%d bytes); continuing undimmed",
                 (int)stripe_bytes);
    }
#endif

    /* Clear entire screen to background (unset pixels = FG) */
    if(!display_fill_color(fg_color)) {
        ESP_LOGW(TAG, "Init clear aborted: LCD flush did not complete");
    }

    ESP_LOGI(
        TAG,
        "Display initialized (%dx%d, mode=%s, scaled %dx%d, stripe=%d lines, buf=%d bytes)",
        FB_WIDTH,
        FB_HEIGHT,
        display_mode == FuriHalDisplayModeFill ? "fill" : "original",
        (int)display_scaled_width,
        (int)display_scaled_height,
        STRIPE_HEIGHT,
        (int)stripe_bytes);
}

void furi_hal_display_commit(const uint8_t* data, uint32_t size) {
    UNUSED(size);
    if(!panel_handle || !rgb565_buf || !data || panel_suspended) return;

    /* Remember the frame so a light-sleep wake can repaint the whole panel. */
    last_frame = data;
    last_frame_size = size;

    /*
     * Stripe-based rendering: render STRIPE_HEIGHT lines into the small DMA
     * buffer, send via SPI, then render the next stripe.
     * Saves ~95KB of internal DMA-capable SRAM.
     *
     * u8g2 tile buffer layout:
     * 8 pages of 128 bytes each (128 columns × 8 pages = 1024 bytes)
     * Byte at [page * 128 + x]: bit n = pixel at (x, page*8 + n)
     * Bit 0 = top pixel in tile, bit 7 = bottom pixel in tile
     */
    furi_hal_spi_bus_lock();

    /* Re-check under the lock. furi_hal_display_sleep() raises the guard while
     * it holds this same bus lock, so a commit that passed the check at the top
     * of this function and then queued behind the lock must not start a frame
     * now: the halt could arrive mid-frame and strand the esp_lcd transaction
     * slot (the freeze this file exists to avoid). */
    if(panel_suspended) {
        furi_hal_spi_bus_unlock();
        return;
    }

    /* Fail closed: the first stripe whose completion does not land abandons the
     * frame. Continuing would queue the next stripe into the esp_lcd slot that
     * is still owned by a transfer whose completion can never arrive, which is
     * the unbounded portMAX_DELAY wait that holds the bus mutex forever. */
    bool ok = true;
    const uint8_t dim_level = DISPLAY_DIM_LEVEL();

    const bool frame_buffer_valid = size >= sizeof(previous_frame);
    bool style_changed = !previous_frame_valid || !frame_buffer_valid ||
                         rendered_fg_color != fg_color || rendered_bg_color != bg_color ||
                         rendered_gradient != grad_enabled ||
                         rendered_gradient_horizontal != grad_horizontal ||
                         rendered_gradient_revision != gradient_revision ||
                         rendered_mode != display_mode ||
                         rendered_panel_epoch != margin_epoch;
#if DISPLAY_SW_DIM_ENABLED
    if(rendered_dim_level != dim_level) style_changed = true;
#endif
    uint8_t dirty_pages = 0xFF;
    if(!style_changed) {
        dirty_pages = 0;
        for(size_t page = 0; page < (FB_HEIGHT / 8); page++) {
            const size_t offset = page * FB_WIDTH;
            if(memcmp(previous_frame + offset, data + offset, FB_WIDTH) != 0) {
                dirty_pages |= (uint8_t)(1U << page);
            }
        }
    }

    /* Repaint the margin strips only when their pixels can have changed. The
     * previous implementation repainted all four strips before every frame;
     * on an animated desktop that creates a second visible frame cadence and
     * flashes stale margins ahead of the new UI stripes. The margins depend
     * only on layout, foreground/background colors, gradient and panel GRAM
     * validity (wake/sleep), all tracked below. Top/bottom strips span the full
     * width; side strips cover only the scaled image height. */
    bool margin_dirty = margin_fg_color != fg_color || margin_bg_color != bg_color ||
                        margin_gradient != grad_enabled ||
                        margin_gradient_horizontal != grad_horizontal ||
                        margin_mode != display_mode ||
                        margin_painted_epoch != margin_epoch;
#if DISPLAY_SW_DIM_ENABLED
    if(margin_dim_level != dim_level) margin_dirty = true;
#endif
    if(ok && margin_dirty && (display_margin_y > 0 || display_margin_x > 0)) {
        /* Ignore intermediate failure for the side strips: if top failed we
         * skip all margins; otherwise continue painting remaining strips and
         * leave the tracking state dirty for the next frame to retry. */
        bool margin_ok = true;
        if(display_margin_y > 0) {
            margin_ok = display_paint_bg_rect(
                0, 0, LCD_H_RES, display_margin_y, dim_level);
            if(margin_ok) {
                margin_ok = display_paint_bg_rect(
                    0, display_margin_y + display_scaled_height,
                    LCD_H_RES, LCD_V_RES - display_margin_y - display_scaled_height,
                    dim_level);
            }
        }
        if(margin_ok && display_margin_x > 0) {
            margin_ok = display_paint_bg_rect(
                0, display_margin_y, display_margin_x, display_scaled_height, dim_level);
            if(margin_ok) {
                margin_ok = display_paint_bg_rect(
                    display_margin_x + display_scaled_width, display_margin_y,
                    LCD_H_RES - display_margin_x - display_scaled_width,
                    display_scaled_height, dim_level);
            }
        }
        if(!margin_ok) {
            ok = false;
        } else {
            margin_fg_color = fg_color;
            margin_bg_color = bg_color;
            margin_gradient = grad_enabled;
            margin_gradient_horizontal = grad_horizontal;
            margin_mode = display_mode;
            margin_painted_epoch = margin_epoch;
#if DISPLAY_SW_DIM_ENABLED
            margin_dim_level = dim_level;
#endif
        }
    }

    for(size_t stripe_y = 0; ok && (stripe_y < display_scaled_height); stripe_y += STRIPE_HEIGHT) {
        size_t stripe_h = STRIPE_HEIGHT;
        if(stripe_y + stripe_h > display_scaled_height) {
            stripe_h = display_scaled_height - stripe_y;
        }

        if(!style_changed) {
            uint8_t stripe_pages = 0;
            for(size_t row = 0; row < stripe_h; row++) {
                const uint8_t mono_y = y_scale_lut[stripe_y + row];
                stripe_pages |= (uint8_t)(1U << (mono_y >> 3));
            }
            if((stripe_pages & dirty_pages) == 0) continue;
        }

        /* Render stripe into buffer */
        for(size_t row = 0; row < stripe_h; row++) {
            const size_t sy = stripe_y + row;
            const uint8_t mono_y = y_scale_lut[sy];
            const size_t page = mono_y >> 3;
            const uint8_t bit_mask = 1U << (mono_y & 0x07);
            uint16_t* dst = &rgb565_buf[row * display_scaled_width];
            /* Vertical ramp is one lookup per row; horizontal needs one per
             * column, which is the same cost as the x_scale_lut read already
             * in this loop. */
            const size_t panel_y = display_margin_y + sy;
            if(grad_enabled && grad_horizontal) {
                for(size_t sx = 0; sx < display_scaled_width; sx++) {
                    const uint8_t mono_x = x_scale_lut[sx];
                    const bool pixel_set = (data[page * FB_WIDTH + mono_x] & bit_mask) != 0;
                    dst[sx] = pixel_set ? bg_color :
                                          grad_lut[display_margin_x + sx][panel_y & (GRAD_DITHER - 1)];
                }
            } else if(grad_enabled) {
                /* Row is fixed, so the dither phase is the x coordinate. */
                const uint16_t* row_ramp = grad_lut[panel_y];
                for(size_t sx = 0; sx < display_scaled_width; sx++) {
                    const uint8_t mono_x = x_scale_lut[sx];
                    const bool pixel_set = (data[page * FB_WIDTH + mono_x] & bit_mask) != 0;
                    dst[sx] = pixel_set ? bg_color : row_ramp[sx & (GRAD_DITHER - 1)];
                }
            } else {
                for(size_t sx = 0; sx < display_scaled_width; sx++) {
                    const uint8_t mono_x = x_scale_lut[sx];
                    const bool pixel_set = (data[page * FB_WIDTH + mono_x] & bit_mask) != 0;
                    dst[sx] = pixel_set ? bg_color : fg_color;
                }
            }
        }

        /* DMA send this stripe, bounded and fail-closed. */
        ok = display_flush_dimmed(
                 display_margin_x, display_margin_y + stripe_y,
                 display_margin_x + display_scaled_width, display_margin_y + stripe_y + stripe_h,
                 rgb565_buf, dim_level) &&
             furi_hal_display_flush_wait(FURI_HAL_DISPLAY_FLUSH_TIMEOUT_MS);
    }

    furi_hal_spi_bus_unlock();

    if(!ok) {
        lcd_flush_aborts++;
        if(lcd_diag_count < FURI_HAL_DISPLAY_DIAG_LIMIT) {
            lcd_diag_count++;
            /* Flash write: task context only, and throttled because a failing
             * frame path must not log once per frame. */
            fw_diag_log(
                "LCD frame aborted inflight=%u timeouts=%u",
                (unsigned)lcd_flush_inflight,
                (unsigned)lcd_flush_timeouts);
        }
        return;
    }

    if(frame_buffer_valid) {
        memcpy(previous_frame, data, sizeof(previous_frame));
        previous_frame_valid = true;
        direct_draw_active = false;
        rendered_fg_color = fg_color;
        rendered_bg_color = bg_color;
        rendered_gradient = grad_enabled;
        rendered_gradient_horizontal = grad_horizontal;
        rendered_gradient_revision = gradient_revision;
        rendered_mode = display_mode;
        rendered_panel_epoch = margin_epoch;
#if DISPLAY_SW_DIM_ENABLED
        rendered_dim_level = dim_level;
#endif
    }

    if(lcd_resume_marker) {
        /* First frame the GUI/desktop painted on its own after a resume: the
         * stage after the retained-frame repaint. */
        lcd_resume_marker = false;
        fw_diag_log("WAKE stage=gui aborts=%u", (unsigned)lcd_flush_aborts);
    }
}

/* Per-board readable backlight floor. The Cardputer and Cardputer-ADV panels
 * use hardware PWM and can dim down to the PWM offset floor (1); the T-Embed's
 * directly-driven backlight keeps a low floor (24) so idle visibly dims. The
 * clamp applies to ALL backlight writes (idle + Night Shift + manual
 * brightness). Deep/light sleep still cuts the backlight fully through
 * furi_hal_power.c, bypassing this path. */
#ifndef BOARD_LCD_BACKLIGHT_MIN
#define BOARD_LCD_BACKLIGHT_MIN 1
#endif
#define FURI_HAL_DISPLAY_BACKLIGHT_MIN BOARD_LCD_BACKLIGHT_MIN
/* Software-dimmed boards (Cardputer / Cardputer-ADV) keep the backlight rail
 * fully on and dim the pixel data instead, so the idle timeout must target a
 * clearly visible dim level rather than cut the rail to 0 or crush pixels to
 * ~6% luminance (which reads as black). */
#define DISPLAY_SW_IDLE_LEVEL 16
#define DISPLAY_SW_MIN_ACTIVE 12
#define DISPLAY_SW_MIN_IDLE   8
#define FURI_HAL_DISPLAY_BACKLIGHT_INIT 255

/* Last level requested through the HAL, after the readable-floor clamp. The
 * light-sleep path cuts the LED straight to 0 through furi_hal_light_set() (to
 * go below the floor for the halt), so the wake path cannot recover the
 * user's level from the LEDC duty — it restores it from here. */
static uint8_t backlight_level = FURI_HAL_DISPLAY_BACKLIGHT_INIT;

void furi_hal_display_set_backlight(uint8_t brightness) {
    const bool user_on = brightness > 0;
#if DISPLAY_SW_DIM_ENABLED
    /* The Cardputer-ADV backlight rail cannot be PWM-dimmed below ~89% without
     * going dark. Keep the load switch fully on whenever the screen is on and
     * apply the requested level in software to every RGB565 transfer instead. */
    uint8_t effective;
    if(user_on) {
        effective = brightness < DISPLAY_SW_MIN_ACTIVE ? DISPLAY_SW_MIN_ACTIVE : brightness;
        /* A timeout/sleep write of 0 must not destroy the user's saved level:
         * the wake path restores backlight_level. */
        backlight_level = effective;
    } else {
        /* Idle timeout (brightness 0): scale down to a clearly visible dim
         * level instead of crushing pixels to near-black. */
        effective = (uint8_t)(backlight_level / 2);
        if(effective > DISPLAY_SW_IDLE_LEVEL) effective = DISPLAY_SW_IDLE_LEVEL;
        if(effective < DISPLAY_SW_MIN_IDLE) effective = DISPLAY_SW_MIN_IDLE;
    }
    furi_hal_spi_bus_lock();
    const bool level_changed = sw_dim_level != effective;
    sw_dim_level = effective;
    furi_hal_spi_bus_unlock();
    furi_hal_light_set(LightBacklight, 255);
    if(level_changed && panel_handle && last_frame && !panel_suspended &&
       !direct_draw_active) {
        /* The GUI only repaints dirty pages, so a brightness change has to
         * repaint the retained frame to take effect immediately. */
        furi_hal_display_commit(last_frame, last_frame_size);
    }
#else
    uint8_t effective = brightness;
    if(effective < FURI_HAL_DISPLAY_BACKLIGHT_MIN) effective = FURI_HAL_DISPLAY_BACKLIGHT_MIN;
    /* A timeout/sleep write of 0 must not destroy the user's saved level: the
     * wake path restores backlight_level, and storing 0 there left the panel
     * permanently dark after the first idle screen-off. */
    if(user_on) backlight_level = effective;
    furi_hal_light_set(LightBacklight, effective);
#endif
}

uint8_t furi_hal_display_get_backlight(void) {
    return backlight_level;
}

bool furi_hal_display_sleep(void) {
    if(!panel_handle) return true; /* nothing was ever driven: nothing to drain */

    furi_hal_spi_bus_lock();
    /* Raise the guard before draining. Holding the bus lock is what makes the
     * drain conclusive (furi_hal_display_commit() keeps it for a whole frame),
     * and putting the guard up first means a painter that is already waiting
     * for the lock re-checks it and bails out instead of starting a frame the
     * halt would cut in half. If the in-flight stripe cannot be reaped the
     * guard comes straight back down and the sleep is refused — halting then
     * would strand the esp_lcd transaction slot, and the first draw after the
     * wake would block in spi_device_queue_trans(portMAX_DELAY) with the bus
     * mutex held, which is the freeze. A refused sleep only costs idle power. */
    panel_suspended = true;
    if(!furi_hal_display_drain(FURI_HAL_DISPLAY_DRAIN_TIMEOUT_MS)) {
        panel_suspended = false;
        furi_hal_spi_bus_unlock();
        if(lcd_diag_count < FURI_HAL_DISPLAY_DIAG_LIMIT) {
            lcd_diag_count++;
            fw_diag_log(
                "SLP refused inflight=%u timeouts=%u",
                (unsigned)lcd_flush_inflight,
                (unsigned)lcd_flush_timeouts);
        }
        return false;
    }

    /* The guard went up before the drain, so no painter can start a stripe
     * behind us; DISPOFF + SLPIN now land on a quiet panel and stay in effect
     * until furi_hal_display_wake(). */
    esp_lcd_panel_disp_on_off(panel_handle, false); /* DISPOFF */
    if(lcd_io_handle) {
        /* SLPIN: stop the panel's internal oscillator/booster to cut idle
         * current. GRAM still holds the image, but every register
         * (MADCTL/COLMOD/inversion/gap/DISPON) is lost -- see wake(). */
        esp_lcd_panel_io_tx_param(lcd_io_handle, 0x10 /* SLPIN */, NULL, 0);
    }
    furi_hal_spi_bus_unlock();
    /* ST7789 requires 5 ms after SLPIN before the next command. */
    furi_delay_ms(5);

    return true;
}

void furi_hal_display_wake(void) {
    if(!panel_handle) return;

    furi_hal_spi_bus_lock();
    /* Every esp_lcd call -- tx_param (SLPOUT/MADCTL/COLMOD/DISPON) as well as
     * tx_color -- starts by waiting *unbounded* (portMAX_DELAY) for any
     * transaction that esp_lcd still counts as in flight
     * (esp_lcd_panel_io_spi.c: panel_io_spi_tx_param -> get_trans_result).
     * So if a stripe is still stranded, re-initialising the panel here would
     * hang forever while holding the SPI bus mutex, which is the same freeze
     * with a different name. Reap it with a bound first; if it does not land,
     * refuse to touch the panel at all and say so. */
    if(!furi_hal_display_drain(FURI_HAL_DISPLAY_DRAIN_TIMEOUT_MS)) {
        furi_hal_spi_bus_unlock();
        if(lcd_diag_count < FURI_HAL_DISPLAY_DIAG_LIMIT) {
            lcd_diag_count++;
            fw_diag_log(
                "WAKE stage=panel stranded inflight=%u",
                (unsigned)lcd_flush_inflight);
        }
        /* panel_suspended stays set: painters keep failing closed instead of
         * blocking inside esp_lcd, so keys and the rest of the system live on. */
        return;
    }

    /* SLPIN does not just park the oscillator: the ST7789 comes back with
     * every register at its reset value, so assume nothing survived. Re-run the
     * boot sequence's register set rather than only SLPOUT:
     *   esp_lcd_panel_init() -> SLPOUT + 100 ms + MADCTL (our swap/mirror
     *   bits, tracked inside esp_lcd) + COLMOD + RAMCTRL,
     * then the registers esp_lcd's init() does not re-send: inversion, the
     * explicit COLMOD, NORON and DISPON. */
    const esp_err_t init_err = esp_lcd_panel_init(panel_handle);
    esp_lcd_panel_invert_color(panel_handle, BOARD_LCD_INVERT_COLOR);
    esp_lcd_panel_swap_xy(panel_handle, BOARD_LCD_SWAP_XY);
    esp_lcd_panel_mirror(panel_handle, BOARD_LCD_MIRROR_X, BOARD_LCD_MIRROR_Y);
    esp_lcd_panel_set_gap(panel_handle, BOARD_LCD_GAP_X, BOARD_LCD_GAP_Y);
    if(lcd_io_handle) {
        const uint8_t colmod = 0x55; /* 16 bpp RGB565, matches bits_per_pixel */
        esp_lcd_panel_io_tx_param(lcd_io_handle, 0x3A /* COLMOD */, &colmod, 1);
        esp_lcd_panel_io_tx_param(lcd_io_handle, 0x13 /* NORON */, NULL, 0);
    }
    esp_lcd_panel_disp_on_off(panel_handle, true); /* DISPON */
    furi_hal_spi_bus_unlock();

    /* ST7789 datasheet: 120 ms after SLPOUT before any further command or
     * pixel data. esp_lcd_panel_init() already waited 100 ms, so cover the
     * rest here; that is what stops the first stripe after a wake from being
     * dropped, which showed up as a garbled band along the top. */
    furi_delay_ms(20);

    /* The repaint must start from a clean slot: the drain above already saw
     * the only stripe the halt could have stranded, and a token from it must
     * not be matched by the first stripe of the repaint. */
    lcd_flush_inflight = 0;
    if(lcd_flush_done) xSemaphoreTake(lcd_flush_done, 0);
    panel_suspended = false;

    fw_diag_log("WAKE stage=panel rc=%d", (int)init_err);

    /* SLPIN resets the panel registers and the wake path reinitializes the
     * controller, so cached margin pixels are invalid. The retained commit
     * below must repaint them even if layout and colors are unchanged. */
    margin_epoch++;
    margin_painted_epoch = margin_epoch - 1;

    /* Repaint the entire panel from the retained framebuffer. The GUI only
     * commits when its canvas is dirtied, and the halt left a stripe torn, so
     * without this the screen would keep showing it. */
    if(last_frame) furi_hal_display_commit(last_frame, last_frame_size);
    /* From here on, the next commit is the desktop/app painting on its own:
     * that is the resume stage after the retained-frame repaint. */
    lcd_resume_marker = true;

    /* SLPIN left the panel dark and the sleep path drove the LED to 0. Restore
     * the level the user had; the floor clamp in set_backlight() guarantees it
     * is readable even if the last write was the idle floor. */
    furi_hal_display_set_backlight(backlight_level);

    fw_diag_log(
        "WAKE stage=paint frame=%d aborts=%u bl=%u",
        last_frame != NULL,
        (unsigned)lcd_flush_aborts,
        (unsigned)backlight_level);
}

uint16_t furi_hal_display_get_h_res(void) {
    return LCD_H_RES;
}

uint16_t furi_hal_display_get_v_res(void) {
    return LCD_V_RES;
}

esp_lcd_panel_handle_t furi_hal_display_get_panel_handle(void) {
    return panel_handle;
}

void furi_hal_display_set_fg_color(uint16_t color) {
    fg_color = color;
}

uint16_t furi_hal_display_get_fg_color(void) {
    return fg_color;
}

void furi_hal_display_set_bg_color(uint16_t color) {
    bg_color = color;
}

uint16_t furi_hal_display_get_bg_color(void) {
    return bg_color;
}
