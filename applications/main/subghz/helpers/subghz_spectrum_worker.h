#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Sub-GHz RF spectrum analyzer sweep worker.
 *
 * Ported from Sor3nt's Flipper-Zero-ESP32-Port v2.0.0
 * (applications/main/subghz/helpers/subghz_spectrum_worker.c, GPL-3.0) and
 * extended with an explicit bin count and pause support for the Flipper canvas
 * port. The worker owns the CC1101 only while the spectrum view is open. */

#define SUBGHZ_SPECTRUM_MAX_BINS 128

typedef enum {
    SubGhzSpectrumRadioOk = 0,
    SubGhzSpectrumRadioAbsent,
    SubGhzSpectrumRadioNotCc1101,
} SubGhzSpectrumRadioStatus;

typedef struct SubGhzSpectrumWorker SubGhzSpectrumWorker;

typedef void (*SubGhzSpectrumWorkerSweepCallback)(
    void* context,
    const float* rssi,
    uint8_t bins,
    uint32_t center,
    uint32_t span,
    SubGhzSpectrumRadioStatus status);

/** Real bin spacing and actual sweep window for the requested settings.
 * The sweep never reaches wider than the requested span. */
static inline void subghz_spectrum_window_calc(
    uint32_t center,
    uint32_t span,
    uint8_t bins,
    uint32_t* step,
    uint32_t* f_start,
    uint32_t* f_span) {
    if(bins < 2) bins = 2;
    if(bins > SUBGHZ_SPECTRUM_MAX_BINS) bins = SUBGHZ_SPECTRUM_MAX_BINS;

    uint32_t s = span / bins;
    if(s == 0) s = 1;
    const uint32_t actual = s * bins;
    const uint32_t start = center > actual / 2 ? center - actual / 2 : 0;

    if(step) *step = s;
    if(f_start) *f_start = start;
    if(f_span) *f_span = actual;
}

/** Probe the fitted radio without touching the sweep state. */
SubGhzSpectrumRadioStatus subghz_spectrum_radio_status(void);

SubGhzSpectrumWorker* subghz_spectrum_worker_alloc(void);
void subghz_spectrum_worker_free(SubGhzSpectrumWorker* instance);

void subghz_spectrum_worker_set_callback(
    SubGhzSpectrumWorker* instance,
    SubGhzSpectrumWorkerSweepCallback callback,
    void* context);

/** Thread-safe; effective on the next sweep. */
void subghz_spectrum_worker_set_window(
    SubGhzSpectrumWorker* instance,
    uint32_t center,
    uint32_t span,
    uint8_t bins);

/** Pause parks the radio without tearing the worker thread down. */
void subghz_spectrum_worker_set_paused(SubGhzSpectrumWorker* instance, bool paused);
bool subghz_spectrum_worker_is_paused(SubGhzSpectrumWorker* instance);

void subghz_spectrum_worker_start(SubGhzSpectrumWorker* instance);
void subghz_spectrum_worker_stop(SubGhzSpectrumWorker* instance);
bool subghz_spectrum_worker_is_running(SubGhzSpectrumWorker* instance);
