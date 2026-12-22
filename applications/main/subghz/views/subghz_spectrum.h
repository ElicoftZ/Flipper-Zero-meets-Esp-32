#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stdint.h>

/* RF spectrum view model. The engine thread owns the sweep and publishes the
 * bin values; the input callback changes the settings through the engine API.
 * The rssi/peak buffers are allocated only while the scene is open. */

#define SUBGHZ_SPECTRUM_NOTICE_LEN 24

typedef struct {
    uint32_t center;
    uint32_t span;
    uint32_t step;
    uint32_t f_start;
    uint32_t f_span;

    uint8_t field; /* SubGhzSpectrumField being edited */
    uint8_t span_index;
    uint8_t bins_index;
    uint8_t bins; /* sweep points requested */
    uint8_t active_bins; /* sweep points in rssi/peak */

    bool paused;
    bool radio_ok;
    bool has_data;
    bool ram_ok;

    char notice[SUBGHZ_SPECTRUM_NOTICE_LEN];

    float* rssi; /* SUBGHZ_SPECTRUM_MAX_BINS values, allocated on start */
    float* peak; /* peak-hold trace, allocated on start */
} SubGhzSpectrumModel;

View* subghz_spectrum_view_alloc(void);
void subghz_spectrum_view_free(View* view);
