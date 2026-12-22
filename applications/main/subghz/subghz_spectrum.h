#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stdint.h>

#include "views/subghz_spectrum.h"

/* Sub-GHz RF spectrum analyzer engine.
 *
 * Ported from Sor3nt's Flipper-Zero-ESP32-Port v2.0.0 SubGHz RF Spectrum
 * Analyzer (GPL-3.0), adapted to the 128x64 Flipper canvas: no PSRAM, no
 * direct colour-display takeover, and sweep buffers allocated only while the
 * scene is open.
 *
 * FREQ / SPAN / STEP are edited with the direction keys (SELECT with Left /
 * Right, VALUE with Up / Down); OK pauses and restarts the sweep. The sweep
 * shows the live RSSI trace and a decaying peak-hold trace. When no CC1101
 * answers the view names the reason instead of failing silently. */

#define SUBGHZ_SPECTRUM_RSSI_FLOOR (-95.0f)
#define SUBGHZ_SPECTRUM_RSSI_CEIL  (-30.0f)
#define SUBGHZ_SPECTRUM_CENTER_MIN 300000000UL
#define SUBGHZ_SPECTRUM_CENTER_MAX 928000000UL

typedef enum {
    SubGhzSpectrumFieldFreq = 0,
    SubGhzSpectrumFieldSpan,
    SubGhzSpectrumFieldStep,
    SubGhzSpectrumFieldCount,
} SubGhzSpectrumField;

typedef struct SubGhzSpectrum SubGhzSpectrum;

SubGhzSpectrum* subghz_spectrum_alloc(void);
void subghz_spectrum_free(SubGhzSpectrum* instance);

View* subghz_spectrum_get_view(SubGhzSpectrum* instance);

/* Called on scene enter / exit. start() allocates the sweep buffers and the
 * worker thread; stop() joins the worker, frees the buffers and leaves the
 * CC1101 parked in idle/sleep. Both are safe to call in any state. */
void subghz_spectrum_start(SubGhzSpectrum* instance);
void subghz_spectrum_stop(SubGhzSpectrum* instance);

/* Live controls (view input); safe in any radio state. */
void subghz_spectrum_next_field(SubGhzSpectrum* instance, int8_t direction);
void subghz_spectrum_change_value(SubGhzSpectrum* instance, int8_t direction);
void subghz_spectrum_toggle_pause(SubGhzSpectrum* instance);
