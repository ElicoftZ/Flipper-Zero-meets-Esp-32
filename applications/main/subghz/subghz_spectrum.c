/* Sub-GHz RF spectrum analyzer engine.
 * Ported from Sor3nt's Flipper-Zero-ESP32-Port v2.0.0 SubGHz RF Spectrum
 * Analyzer (GPL-3.0), adapted to the Flipper canvas and no-PSRAM boards. */

#include <furi.h>
#include <furi_hal_memory.h>
#include <stdio.h>
#include <string.h>

#include "subghz_spectrum.h"
#include "helpers/subghz_spectrum_worker.h"

#define TAG "SubGhzSpectrum"

#define SUBGHZ_SPECTRUM_DEFAULT_CENTER     433920000UL
#define SUBGHZ_SPECTRUM_DEFAULT_SPAN       6000000UL
#define SUBGHZ_SPECTRUM_DEFAULT_SPAN_INDEX 3
#define SUBGHZ_SPECTRUM_DEFAULT_BINS       64
#define SUBGHZ_SPECTRUM_DEFAULT_BINS_INDEX 1

/* Explicit gate before the sweep buffers and the 4 KB worker stack are
 * allocated. Below this the screen says "Not enough RAM" instead of failing
 * inside the worker allocation on a no-PSRAM board. */
#define SUBGHZ_SPECTRUM_MIN_FREE_INTERNAL    (12 * 1024)
#define SUBGHZ_SPECTRUM_MIN_LARGEST_INTERNAL (4096 + 2048)

static const uint32_t subghz_spectrum_spans[] = {
    1000000UL,
    2000000UL,
    4000000UL,
    6000000UL,
    10000000UL,
    16000000UL,
};

/* Ascending step order: fewer bins (coarser step) at the end. */
static const uint8_t subghz_spectrum_bins[] = {128, 64, 32, 16};

struct SubGhzSpectrum {
    View* view;
    SubGhzSpectrumWorker* worker;
};

static void subghz_spectrum_update_window(SubGhzSpectrumModel* model) {
    uint32_t step = 0;
    uint32_t f_start = 0;
    uint32_t f_span = 0;
    subghz_spectrum_window_calc(
        model->center, model->span, model->bins, &step, &f_start, &f_span);
    model->step = step;
    model->f_start = f_start;
    model->f_span = f_span;
}

static void subghz_spectrum_reset_data(SubGhzSpectrumModel* model) {
    if(model->rssi && model->peak) {
        for(uint8_t i = 0; i < SUBGHZ_SPECTRUM_MAX_BINS; i++) {
            model->rssi[i] = SUBGHZ_SPECTRUM_RSSI_FLOOR;
            model->peak[i] = SUBGHZ_SPECTRUM_RSSI_FLOOR;
        }
    }
    model->has_data = false;
    model->active_bins = 0;
}

static void subghz_spectrum_copy_notice(
    SubGhzSpectrumModel* model,
    const char* notice) {
    if(!notice) notice = "";
    strncpy(model->notice, notice, sizeof(model->notice) - 1);
    model->notice[sizeof(model->notice) - 1] = '\0';
}

static void subghz_spectrum_set_status(
    SubGhzSpectrumModel* model,
    SubGhzSpectrumRadioStatus status) {
    model->radio_ok = status == SubGhzSpectrumRadioOk;
    if(status == SubGhzSpectrumRadioNotCc1101) {
        subghz_spectrum_copy_notice(model, "SX1262, not CC1101");
        model->has_data = false;
        model->active_bins = 0;
    } else if(status == SubGhzSpectrumRadioAbsent) {
        subghz_spectrum_copy_notice(model, "No Sub-GHz module");
        model->has_data = false;
        model->active_bins = 0;
    } else {
        model->notice[0] = '\0';
    }
}

static void subghz_spectrum_worker_callback(
    void* context,
    const float* rssi,
    uint8_t bins,
    uint32_t center,
    uint32_t span,
    SubGhzSpectrumRadioStatus status) {
    SubGhzSpectrum* instance = context;

    with_view_model(
        instance->view,
        SubGhzSpectrumModel * model,
        {
            if(status != SubGhzSpectrumRadioOk) {
                subghz_spectrum_set_status(model, status);
            } else {
                model->radio_ok = true;
                model->notice[0] = '\0';
                if(rssi && bins >= 2 && bins <= SUBGHZ_SPECTRUM_MAX_BINS &&
                   model->ram_ok && model->rssi && model->peak &&
                   model->center == center && model->span == span &&
                   model->bins == bins) {
                    for(uint8_t i = 0; i < bins; i++) {
                        model->rssi[i] = rssi[i];
                        if(model->peak[i] > SUBGHZ_SPECTRUM_RSSI_FLOOR) {
                            model->peak[i] -= 0.5f;
                        } else {
                            model->peak[i] = SUBGHZ_SPECTRUM_RSSI_FLOOR;
                        }
                        if(rssi[i] > model->peak[i]) model->peak[i] = rssi[i];
                    }
                    model->active_bins = bins;
                    model->has_data = true;
                }
            }
        },
        true);
}

SubGhzSpectrum* subghz_spectrum_alloc(void) {
    SubGhzSpectrum* instance = furi_hal_psram_calloc_prefer(1, sizeof(SubGhzSpectrum), NULL);
    if(!instance) return NULL;
    memset(instance, 0, sizeof(SubGhzSpectrum));

    instance->view = subghz_spectrum_view_alloc();
    view_set_context(instance->view, instance);

    with_view_model(
        instance->view,
        SubGhzSpectrumModel * model,
        {
            model->center = SUBGHZ_SPECTRUM_DEFAULT_CENTER;
            model->span = SUBGHZ_SPECTRUM_DEFAULT_SPAN;
            model->span_index = SUBGHZ_SPECTRUM_DEFAULT_SPAN_INDEX;
            model->bins = SUBGHZ_SPECTRUM_DEFAULT_BINS;
            model->bins_index = SUBGHZ_SPECTRUM_DEFAULT_BINS_INDEX;
            model->field = SubGhzSpectrumFieldFreq;
            model->paused = false;
            model->radio_ok = true;
            model->has_data = false;
            model->ram_ok = false;
            model->active_bins = 0;
            model->notice[0] = '\0';
            model->rssi = NULL;
            model->peak = NULL;
            subghz_spectrum_update_window(model);
        },
        true);

    return instance;
}

void subghz_spectrum_free(SubGhzSpectrum* instance) {
    furi_assert(instance);

    subghz_spectrum_stop(instance);
    subghz_spectrum_view_free(instance->view);
    furi_hal_psram_free(instance);
}

void subghz_spectrum_start(SubGhzSpectrum* instance) {
    furi_assert(instance);

    // The scene can be re-entered after a previous exit. Keep start
    // idempotent and release any stale buffers/worker first.
    subghz_spectrum_stop(instance);

    const size_t free_internal = furi_hal_memory_sram_free();
    const size_t largest_internal = furi_hal_memory_sram_largest();
    if(free_internal < SUBGHZ_SPECTRUM_MIN_FREE_INTERNAL ||
       largest_internal < SUBGHZ_SPECTRUM_MIN_LARGEST_INTERNAL) {
        FURI_LOG_W(
            TAG,
            "worker refused: %u B free, %u B largest (need %u / %u)",
            (unsigned)free_internal,
            (unsigned)largest_internal,
            (unsigned)SUBGHZ_SPECTRUM_MIN_FREE_INTERNAL,
            (unsigned)SUBGHZ_SPECTRUM_MIN_LARGEST_INTERNAL);
        with_view_model(
            instance->view,
            SubGhzSpectrumModel * model,
            {
                model->ram_ok = false;
                model->has_data = false;
                model->active_bins = 0;
                model->paused = false;
                model->radio_ok = true;
                subghz_spectrum_copy_notice(model, "Close apps, reopen");
                subghz_spectrum_update_window(model);
            },
            true);
        return;
    }

    bool ram_ok = false;
    with_view_model(
        instance->view,
        SubGhzSpectrumModel * model,
        {
            model->ram_ok = false;
            model->has_data = false;
            model->active_bins = 0;
            model->paused = false;
            model->radio_ok = true;
            model->notice[0] = '\0';
            model->rssi = furi_hal_psram_alloc_prefer(SUBGHZ_SPECTRUM_MAX_BINS * sizeof(float), NULL);
            model->peak = furi_hal_psram_alloc_prefer(SUBGHZ_SPECTRUM_MAX_BINS * sizeof(float), NULL);
            if(model->rssi && model->peak) {
                for(uint8_t i = 0; i < SUBGHZ_SPECTRUM_MAX_BINS; i++) {
                    model->rssi[i] = SUBGHZ_SPECTRUM_RSSI_FLOOR;
                    model->peak[i] = SUBGHZ_SPECTRUM_RSSI_FLOOR;
                }
                model->ram_ok = true;
                ram_ok = true;
            } else {
                furi_hal_psram_free(model->rssi);
                furi_hal_psram_free(model->peak);
                model->rssi = NULL;
                model->peak = NULL;
                subghz_spectrum_copy_notice(model, "Close apps, reopen");
            }
            subghz_spectrum_update_window(model);
        },
        true);

    if(!ram_ok) return;

    SubGhzSpectrumWorker* worker = subghz_spectrum_worker_alloc();
    if(!worker) {
        with_view_model(
            instance->view,
            SubGhzSpectrumModel * model,
            {
                furi_hal_psram_free(model->rssi);
                furi_hal_psram_free(model->peak);
                model->rssi = NULL;
                model->peak = NULL;
                model->ram_ok = false;
                model->has_data = false;
                model->active_bins = 0;
                subghz_spectrum_copy_notice(model, "Close apps, reopen");
            },
            true);
        return;
    }
    instance->worker = worker;

    subghz_spectrum_worker_set_callback(
        worker, subghz_spectrum_worker_callback, instance);

    uint32_t center = 0;
    uint32_t span = 0;
    uint8_t bins = 0;
    const SubGhzSpectrumRadioStatus status = subghz_spectrum_radio_status();
    with_view_model(
        instance->view,
        SubGhzSpectrumModel * model,
        {
            center = model->center;
            span = model->span;
            bins = model->bins;
            subghz_spectrum_set_status(model, status);
        },
        true);

    subghz_spectrum_worker_set_window(worker, center, span, bins);
    subghz_spectrum_worker_set_paused(worker, false);
    subghz_spectrum_worker_start(worker);
}

void subghz_spectrum_stop(SubGhzSpectrum* instance) {
    furi_assert(instance);

    if(instance->worker) {
        if(subghz_spectrum_worker_is_running(instance->worker)) {
            subghz_spectrum_worker_stop(instance->worker);
        }
        subghz_spectrum_worker_free(instance->worker);
        instance->worker = NULL;
    }

    with_view_model(
        instance->view,
        SubGhzSpectrumModel * model,
        {
            furi_hal_psram_free(model->rssi);
            furi_hal_psram_free(model->peak);
            model->rssi = NULL;
            model->peak = NULL;
            model->ram_ok = false;
            model->has_data = false;
            model->active_bins = 0;
            model->paused = false;
        },
        false);
}

void subghz_spectrum_next_field(SubGhzSpectrum* instance, int8_t direction) {
    furi_assert(instance);

    with_view_model(
        instance->view,
        SubGhzSpectrumModel * model,
        {
            int field = (int)model->field + direction;
            if(field < 0) field = SubGhzSpectrumFieldCount - 1;
            if(field >= SubGhzSpectrumFieldCount) field = 0;
            model->field = (uint8_t)field;
        },
        true);
}

void subghz_spectrum_change_value(SubGhzSpectrum* instance, int8_t direction) {
    furi_assert(instance);

    bool changed_window = false;
    uint32_t window_center = 0;
    uint32_t window_span = 0;
    uint8_t window_bins = 0;

    with_view_model(
        instance->view,
        SubGhzSpectrumModel * model,
        {
            switch((SubGhzSpectrumField)model->field) {
            case SubGhzSpectrumFieldFreq: {
                uint32_t stepc = model->span / 16UL;
                if(stepc < 50000UL) stepc = 50000UL;
                int64_t next =
                    (int64_t)model->center + (int64_t)direction * (int64_t)stepc;
                if(next < (int64_t)SUBGHZ_SPECTRUM_CENTER_MIN)
                    next = SUBGHZ_SPECTRUM_CENTER_MIN;
                if(next > (int64_t)SUBGHZ_SPECTRUM_CENTER_MAX)
                    next = SUBGHZ_SPECTRUM_CENTER_MAX;
                if((uint32_t)next != model->center) {
                    model->center = (uint32_t)next;
                    changed_window = true;
                }
                break;
            }
            case SubGhzSpectrumFieldSpan: {
                int index = (int)model->span_index + direction;
                if(index < 0) index = 0;
                if(index >= (int)COUNT_OF(subghz_spectrum_spans))
                    index = (int)COUNT_OF(subghz_spectrum_spans) - 1;
                if((uint8_t)index != model->span_index) {
                    model->span_index = (uint8_t)index;
                    model->span = subghz_spectrum_spans[index];
                    changed_window = true;
                }
                break;
            }
            case SubGhzSpectrumFieldStep: {
                // Up increases the step: fewer bins for the same span.
                int index = (int)model->bins_index + direction;
                if(index < 0) index = 0;
                if(index >= (int)COUNT_OF(subghz_spectrum_bins))
                    index = (int)COUNT_OF(subghz_spectrum_bins) - 1;
                if((uint8_t)index != model->bins_index) {
                    model->bins_index = (uint8_t)index;
                    model->bins = subghz_spectrum_bins[index];
                    changed_window = true;
                }
                break;
            }
            default:
                break;
            }

            if(changed_window) {
                subghz_spectrum_update_window(model);
                subghz_spectrum_reset_data(model);
                window_center = model->center;
                window_span = model->span;
                window_bins = model->bins;
            }
        },
        true);

    if(changed_window && instance->worker) {
        subghz_spectrum_worker_set_window(
            instance->worker, window_center, window_span, window_bins);
    }
}

void subghz_spectrum_toggle_pause(SubGhzSpectrum* instance) {
    furi_assert(instance);

    bool toggled = false;
    bool paused = false;

    with_view_model(
        instance->view,
        SubGhzSpectrumModel * model,
        {
            if(model->ram_ok) {
                model->paused = !model->paused;
                paused = model->paused;
                toggled = true;
            }
        },
        true);

    if(toggled && instance->worker) {
        subghz_spectrum_worker_set_paused(instance->worker, paused);
    }
}

View* subghz_spectrum_get_view(SubGhzSpectrum* instance) {
    furi_assert(instance);
    return instance->view;
}
