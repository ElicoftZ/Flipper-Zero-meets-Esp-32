#include "../wlan_app.h"
#include "../wlan_smart_deauth.h"

#include <stdio.h>
#include <string.h>

/*
 * Live Smart Deauth run screen.
 *
 * Ported from Sor3nt v2.0.0's Smart Deauth (GPLv3 attribution) and extended
 * with OK start/stop, frames sent and clear WiFi off / AP gone / radio busy
 * reasons.
 */

static bool s_sd_run_auto_start = false;

static void sd_run_sync(WlanApp* app) {
    WlanSmartDeauthViewModel* m = view_get_model(app->view_smart_deauth);

    const char* ssid = app->target_ap.ssid[0] ? app->target_ap.ssid : "(hidden)";
    strncpy(m->ssid, ssid, sizeof(m->ssid) - 1);
    m->ssid[sizeof(m->ssid) - 1] = '\0';

    uint8_t channel = wlan_smart_deauth_channel();
    if(channel == 0) channel = app->target_ap.channel ? app->target_ap.channel : 1;
    m->channel = channel;
    m->mode = app->smart_deauth.mode;
    m->timing = app->smart_deauth.timing;
    m->reason_code =
        wlan_smart_deauth_reason_code(app->smart_deauth.reason_index);
    m->clients = wlan_app_picker_selection_count(app);
    m->frames = wlan_smart_deauth_frames();
    m->status = wlan_smart_deauth_status();
    m->running = wlan_smart_deauth_is_running();

    view_commit_model(app->view_smart_deauth, true);
}

void wlan_app_scene_smart_deauth_run_on_enter(void* context) {
    WlanApp* app = context;

    s_sd_run_auto_start = true;
    sd_run_sync(app);

    WlanSmartDeauthViewModel* m = view_get_model(app->view_smart_deauth);
    m->status = WlanSmartDeauthStatusCheckingAp;
    m->running = false;
    view_commit_model(app->view_smart_deauth, true);

    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewSmartDeauth);
}

bool wlan_app_scene_smart_deauth_run_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        if(s_sd_run_auto_start) {
            s_sd_run_auto_start = false;
            wlan_smart_deauth_start(app);
        }
        sd_run_sync(app);
        consumed = true;
    } else if(
        event.type == SceneManagerEventTypeCustom &&
        event.event == WlanAppCustomEventSmartDeauthToggle) {
        if(s_sd_run_auto_start) {
            s_sd_run_auto_start = false;
            wlan_smart_deauth_start(app);
        } else if(wlan_smart_deauth_is_running()) {
            wlan_smart_deauth_stop();
        } else {
            wlan_smart_deauth_start(app);
        }
        sd_run_sync(app);
        consumed = true;
    } else if(event.type == SceneManagerEventTypeBack) {
        s_sd_run_auto_start = false;
        wlan_smart_deauth_stop();
        scene_manager_previous_scene(app->scene_manager);
        consumed = true;
    }

    return consumed;
}

void wlan_app_scene_smart_deauth_run_on_exit(void* context) {
    WlanApp* app = context;
    (void)app;
    s_sd_run_auto_start = false;
    wlan_smart_deauth_stop();
}
