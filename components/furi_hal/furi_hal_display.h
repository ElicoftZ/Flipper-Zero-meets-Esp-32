/**
 * @file furi_hal_display.h
 * Display HAL API (ESP32-C6, ST7789V2 via esp_lcd)
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <esp_lcd_types.h>

#ifdef __cplusplus
extern "C" {
#endif

/** How the 128x64 mono canvas is mapped onto the colour panel. */
typedef enum {
    FuriHalDisplayModeOriginal = 0, /**< aspect-fit 2:1 with side/top margins */
    FuriHalDisplayModeFill = 1, /**< stretch across the full panel */
} FuriHalDisplayMode;

/** Initialize display hardware (ST7789V2 via SPI + esp_lcd)
 */
void furi_hal_display_init(void);

/** Whether the user has saved a display mode yet. False means first boot:
 * the first-boot chooser should be shown, and the display starts in Fill. */
bool furi_hal_display_mode_is_configured(void);

/** Get the active display mode (defaults to Fill before the first choice). */
FuriHalDisplayMode furi_hal_display_get_mode(void);

/** Switch between Original and Fill screen immediately, repaint the retained
 * frame and persist the choice for the next boot. */
void furi_hal_display_set_mode(FuriHalDisplayMode mode);

/** Commit display buffer to screen
 *
 * Converts u8g2 mono framebuffer (128x64, 1bpp tile format) to
 * RGB565 with aspect-fit scaling and sends it to ST7789V2 via DMA.
 *
 * @param      data  pointer to u8g2 framebuffer data
 * @param      size  size of framebuffer data in bytes
 */
void furi_hal_display_commit(const uint8_t* data, uint32_t size);

/** Set display backlight brightness
 *
 * @param      brightness  brightness level [0-255]
 */
void furi_hal_display_set_backlight(uint8_t brightness);

/** Put the display panel into sleep mode (ST7789 DISPOFF + SLPIN).
 *
 * Drains the stripe that may still be in flight *before* the panel is told to
 * sleep, so the CPU can be halted with no esp_lcd transaction outstanding.
 * Safe to call without holding the SPI bus lock — it grabs the lock internally.
 *
 * @return true when the panel is asleep (all stripes reaped); false when the
 *         in-flight stripe's completion did not arrive in time, in which case
 *         the panel is left awake and the caller must NOT halt the CPU.
 */
bool furi_hal_display_sleep(void);

/** Wake the display panel from sleep and repaint it.
 *
 * Reverses furi_hal_display_sleep(): SLPIN drops every ST7789 register, so
 * this re-runs the panel init (SLPOUT + MADCTL + COLMOD + invert/swap/mirror/
 * gap + NORON + DISPON), waits out the SLPOUT settle time, repaints the whole
 * panel from the retained frame and restores the last backlight level. Safe to
 * call without holding the SPI bus lock; it grabs the lock internally.
 */
void furi_hal_display_wake(void);

/** Reap the LCD stripe that is still in flight, with a bound.
 *
 * Call with the SPI bus lock held (that is what makes the result conclusive:
 * furi_hal_display_commit() keeps the lock for a whole frame, so no new stripe
 * can be queued behind the drain). Must be called from task context.
 *
 * @param      timeout_ms  How long to wait for the completion
 * @return     true when nothing is outstanding, false when the completion did
 *             not arrive (the panel's esp_lcd transaction slot is stranded and
 *             no further draw may be issued)
 */
bool furi_hal_display_drain(uint32_t timeout_ms);

/** Last backlight level requested through furi_hal_display_set_backlight(),
 * after the readable-floor clamp. */
uint8_t furi_hal_display_get_backlight(void);

/** Set the UI foreground color (the tint that fills the "ink" of every
 * monochrome u8g2 frame on this color port). Stored as RGB565, byte-swapped
 * for the ST7789 SPI byte order.
 *
 * Takes effect on the next frame commit (no full redraw needed).
 *
 * @param      color  RGB565 (byte-swapped) color value
 */
void furi_hal_display_set_fg_color(uint16_t color);

/** Get the current UI foreground color (RGB565 byte-swapped). Useful for
 * spectrum/animation drivers that need to derive the next frame's color.
 */
uint16_t furi_hal_display_get_fg_color(void);

/** Set/get the UI background color — fills the "set" mono pixels (the drawn
 * UI elements). Default is BOARD_LCD_BG_COLOR (typically black). Pairs with
 * fg_color to give the user full control of the bichromatic UI palette. */
void furi_hal_display_set_bg_color(uint16_t color);
uint16_t furi_hal_display_get_bg_color(void);

/** Maximum gradient stops the UI Background can blend between. */
#define FURI_HAL_DISPLAY_GRADIENT_MAX_STOPS 4

/** How the gradient stops are mixed down the panel. */
typedef enum {
    FuriHalDisplayGradientLinear = 0, /**< even blend between stops */
    FuriHalDisplayGradientSmooth,     /**< eased blend, lingers near each stop */
    FuriHalDisplayGradientBands,      /**< hard steps, no blending */
    FuriHalDisplayGradientMirror,     /**< down to the middle and back */
    FuriHalDisplayGradientModeCount,
} FuriHalDisplayGradientMode;

/** Replace the flat UI Background with a vertical or horizontal gradient.
 *
 * Builds a per-row/column lookup table spanning the whole panel, so the
 * centering margins share the ramp and rendering stays one lookup per pixel.
 * Passing count < 2 (or a NULL array) turns the gradient off and returns the
 * display to the flat fg_color.
 *
 * @param      stops_rgb888  Array of 0xRRGGBB stops
 * @param      count         Number of stops, 2..FURI_HAL_DISPLAY_GRADIENT_MAX_STOPS
 * @param      mode          A FuriHalDisplayGradientMode value
 * @param      horizontal    true = ramp across the panel, false = down it
 */
void furi_hal_display_set_bg_gradient(
    const uint32_t* stops_rgb888,
    uint8_t count,
    uint8_t mode,
    bool horizontal);

/** Get native panel dimensions (post swap_xy). Intended for full-screen
 * takeover apps (e.g. game emulators) that bypass the 128x64 framebuffer.
 */
uint16_t furi_hal_display_get_h_res(void);
uint16_t furi_hal_display_get_v_res(void);

/** Get the underlying esp_lcd panel handle for direct full-screen drawing.
 *
 * The returned handle must only be used while the caller holds the SPI bus
 * lock (furi_hal_spi_bus_lock) and has acquired fullscreen access via the
 * GUI service (gui_direct_draw_acquire). The Furi GUI HAL keeps rendering
 * its 128x64 framebuffer, so callers that do not pause the GUI will flicker.
 */
esp_lcd_panel_handle_t furi_hal_display_get_panel_handle(void);

/** Drop the cached GUI frame and margin state after direct panel drawing.
 *
 * Direct-draw apps bypass the 128x64 framebuffer, so the partial-refresh
 * comparison and margin cache no longer describe what is on the glass. The
 * next GUI commit will repaint every stripe plus the outer background bars.
 */
void furi_hal_display_invalidate(void);

/** Queue one RGB565 rectangle and wait for its DMA transfer to finish.
 *
 * esp_lcd_panel_draw_bitmap() queues the colour transfer asynchronously and
 * returns before the DMA has read the caller's buffer, so a direct-draw app
 * that reuses one stripe buffer immediately corrupts the frame on hardware.
 * This helper takes the SPI bus lock, queues the rectangle through the same
 * bounded flush accounting as furi_hal_display_commit(), and returns only
 * after on_color_trans_done (or a bounded timeout).
 *
 * @return true when the stripe was sent and completed; false when the panel
 *         is absent/suspended or the completion did not arrive in time
 */
bool furi_hal_display_draw_bitmap_sync(
    int x_start,
    int y_start,
    int x_end,
    int y_end,
    const uint16_t* data);

#ifdef __cplusplus
}
#endif
