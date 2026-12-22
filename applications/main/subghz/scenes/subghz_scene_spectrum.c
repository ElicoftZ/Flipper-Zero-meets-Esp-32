#include "../subghz_i.h"

void subghz_scene_spectrum_on_enter(void* context) {
    SubGhz* subghz = context;

    /* One radio, one owner: park whatever the preset path was doing before
     * the spectrum sweep takes the CC1101. txrx rebuilds its preset on the
     * next rx/tx start. */
    subghz_txrx_stop(subghz->txrx);
    subghz_spectrum_start(subghz->subghz_spectrum);

    view_dispatcher_switch_to_view(subghz->view_dispatcher, SubGhzViewIdSpectrum);
}

bool subghz_scene_spectrum_on_event(void* context, SceneManagerEvent event) {
    UNUSED(context);
    UNUSED(event);
    return false;
}

void subghz_scene_spectrum_on_exit(void* context) {
    SubGhz* subghz = context;

    /* Stops the sweep, joins the worker and frees the sweep buffers; the
     * worker parks the CC1101 in idle/sleep on its way out. */
    subghz_spectrum_stop(subghz->subghz_spectrum);
}
