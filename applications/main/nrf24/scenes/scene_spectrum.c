#include "../nrf24_app.h"
#include "../nrf24_hw.h"

#include <furi.h>
#include <furi_hal_diag.h>
#include <esp_heap_caps.h>
#include <stdlib.h>

#define TAG "Nrf24Spectrum"

/* Explicit gate before the spectrum worker task (4 KB stack) is started: below
 * this the screen says "Not enough RAM" instead of starting a task that cannot
 * be created. */
#define NRF24_SPECTRUM_MIN_FREE_INTERNAL    (8 * 1024)
#define NRF24_SPECTRUM_MIN_LARGEST_INTERNAL (4096 + 2048)

static void nrf24_spectrum_trace(const char* stage) {
    const unsigned free_internal = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const unsigned largest_internal =
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    FURI_LOG_I(TAG, "Spectrum %s: free=%u largest=%u", stage, free_internal, largest_internal);
    fw_diag_log("Spectrum %s free=%u big=%u", stage, free_internal, largest_internal);
}

typedef struct {
    Nrf24App* app;
    FuriThread* worker;
    volatile bool stop;
} Nrf24SpectrumCtx;

static Nrf24SpectrumCtx* g_ctx = NULL;

static int32_t nrf24_spectrum_worker(void* context) {
    Nrf24SpectrumCtx* ctx = context;
    Nrf24App* app = ctx->app;

    nrf24_hw_init();

    nrf24_hw_acquire();
    bool ok = nrf24_hw_probe();
    nrf24_hw_release();

    with_view_model(
        app->spectrum_view,
        Nrf24SpectrumModel * model,
        {
            model->hardware_ok = ok;
            model->running = ok;
            for(int i = 0; i < NRF24_SPECTRUM_CHANNELS; i++) model->levels[i] = 0;
            model->sweep_count = 0;
        },
        true);

    if(!ok) {
        FURI_LOG_W(TAG, "NRF24 probe failed");
        nrf24_hw_deinit();
        return 0;
    }

    uint8_t local_levels[NRF24_SPECTRUM_CHANNELS] = {0};

    while(!ctx->stop) {
        nrf24_hw_acquire();

        for(uint8_t ch = 0; ch < NRF24_SPECTRUM_CHANNELS && !ctx->stop; ch++) {
            uint8_t rpd = nrf24_hw_listen_rpd(ch);
            local_levels[ch] = (uint8_t)((local_levels[ch] * 3 + rpd * 125) / 4);
        }

        nrf24_hw_release();

        with_view_model(
            app->spectrum_view,
            Nrf24SpectrumModel * model,
            {
                memcpy(model->levels, local_levels, NRF24_SPECTRUM_CHANNELS);
                model->sweep_count++;
            },
            true);

        furi_delay_ms(20);
    }

    nrf24_hw_acquire();
    nrf24_hw_power_down();
    nrf24_hw_release();
    nrf24_hw_deinit();

    return 0;
}

void nrf24_app_scene_spectrum_on_enter(void* context) {
    Nrf24App* app = context;

    nrf24_spectrum_trace("open");
    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    const bool no_ram = free_internal < NRF24_SPECTRUM_MIN_FREE_INTERNAL ||
                        largest_internal < NRF24_SPECTRUM_MIN_LARGEST_INTERNAL;

    Nrf24SpectrumCtx* ctx = malloc(sizeof(Nrf24SpectrumCtx));
    if(!ctx) {
        with_view_model(
            app->spectrum_view,
            Nrf24SpectrumModel * model,
            {
                model->hardware_ok = true;
                model->no_ram = true;
                model->running = false;
                model->sweep_count = 0;
                for(int i = 0; i < NRF24_SPECTRUM_CHANNELS; i++) model->levels[i] = 0;
            },
            true);
        view_dispatcher_switch_to_view(app->view_dispatcher, Nrf24ViewSpectrum);
        return;
    }
    ctx->app = app;
    ctx->stop = false;
    ctx->worker = NULL;
    g_ctx = ctx;

    with_view_model(
        app->spectrum_view,
        Nrf24SpectrumModel * model,
        {
            model->hardware_ok = true;
            model->no_ram = no_ram;
            model->running = false;
            model->sweep_count = 0;
            for(int i = 0; i < NRF24_SPECTRUM_CHANNELS; i++) model->levels[i] = 0;
        },
        true);

    view_dispatcher_switch_to_view(app->view_dispatcher, Nrf24ViewSpectrum);
    if(no_ram) {
        FURI_LOG_W(
            TAG,
            "worker refused: %u B free, %u B largest",
            (unsigned)free_internal,
            (unsigned)largest_internal);
        return;
    }

    ctx->worker = furi_thread_alloc_ex("Nrf24Spectrum", 4096, nrf24_spectrum_worker, ctx);
    if(!ctx->worker) {
        with_view_model(
            app->spectrum_view,
            Nrf24SpectrumModel * model,
            {
                model->no_ram = true;
                model->running = false;
            },
            true);
        return;
    }
    furi_thread_start(ctx->worker);
    nrf24_spectrum_trace("ready");
}

bool nrf24_app_scene_spectrum_on_event(void* context, SceneManagerEvent event) {
    UNUSED(context);
    UNUSED(event);
    return false;
}

void nrf24_app_scene_spectrum_on_exit(void* context) {
    UNUSED(context);
    if(!g_ctx) return;

    g_ctx->stop = true;
    if(g_ctx->worker) {
        furi_thread_join(g_ctx->worker);
        furi_thread_free(g_ctx->worker);
        g_ctx->worker = NULL;
    }
    free(g_ctx);
    g_ctx = NULL;
    nrf24_spectrum_trace("close");
}
