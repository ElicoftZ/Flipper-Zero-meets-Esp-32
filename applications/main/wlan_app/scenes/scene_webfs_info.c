/* Web-Filesystem info/run scene: starts the file server (AP or STA per scene
 * state: 1 = AP, 0 = STA), shows the SSID, URL, client count, live transfer
 * progress and error reasons. Back stops the server and returns to the menu.
 * Ported from Sor3nt v2.0.0 (GPL-3.0). */

#include "../wlan_app.h"
#include "../wlan_webfs.h"

#include <stdio.h>
#include <string.h>

static WlanWebFsSnapshot s_last;
static bool s_have_last = false;

static bool webfs_snapshot_equal(const WlanWebFsSnapshot* a, const WlanWebFsSnapshot* b) {
    return a->running == b->running && a->is_ap == b->is_ap && a->clients == b->clients &&
           a->activity == b->activity && a->error == b->error && a->done == b->done &&
           a->total == b->total && a->percent == b->percent && strcmp(a->ip, b->ip) == 0;
}

static void webfs_info_render(WlanApp* app, const WlanWebFsSnapshot* snap) {
    char url[24];
    if(snap->ip[0]) {
        snprintf(url, sizeof(url), "http://%s", snap->ip);
    } else {
        strcpy(url, "http://0.0.0.0");
    }

    const char* ssid;
    if(snap->is_ap) {
        ssid = app->webfs_ssid;
    } else if(app->connected && app->connected_ap.ssid[0]) {
        ssid = app->connected_ap.ssid;
    } else {
        ssid = "Connected WiFi";
    }

    const char* status;
    const char* error = "";
    bool progress_visible = false;
    if(snap->error != WlanWebFsErrorNone) {
        status = snap->running ? "Error" : "Start failed";
        error = wlan_webfs_error_text(snap->error);
    } else if(snap->activity != WlanWebFsActivityNone) {
        status = wlan_webfs_activity_text(snap->activity);
        progress_visible =
            (snap->activity == WlanWebFsActivityUpload ||
             snap->activity == WlanWebFsActivityDownload) &&
            snap->total > 0;
    } else {
        status = snap->running ? "Ready" : "Stopped";
    }

    wlan_webfs_view_update(
        app->view_webfs,
        ssid,
        url,
        status,
        error,
        snap->percent,
        snap->clients,
        snap->running,
        snap->is_ap,
        progress_visible);
}

void wlan_app_scene_webfs_info_on_enter(void* context) {
    WlanApp* app = context;
    s_have_last = false;

    uint32_t mode =
        scene_manager_get_scene_state(app->scene_manager, WlanAppSceneWebFsInfo);
    if(mode == 1 && app->webfs_ssid[0] == '\0') {
        wlan_webfs_config_load(app->webfs_ssid, app->webfs_pw);
    }

    const char* ssid = mode == 1 ?
                           app->webfs_ssid :
                           (app->connected && app->connected_ap.ssid[0] ?
                                app->connected_ap.ssid :
                                "Connected WiFi");
    wlan_webfs_view_update(
        app->view_webfs,
        ssid,
        "http://0.0.0.0",
        "Starting...",
        "",
        0,
        0,
        false,
        mode == 1,
        false);
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewWebFs);

    if(mode == 1) {
        wlan_webfs_start_ap(app->webfs_ssid, app->webfs_pw);
    } else {
        wlan_webfs_start_sta();
    }

    WlanWebFsSnapshot snap;
    wlan_webfs_get_snapshot(&snap);
    if(!snap.running && mode == 1) snap.is_ap = true;
    s_last = snap;
    s_have_last = true;
    webfs_info_render(app, &snap);
}

bool wlan_app_scene_webfs_info_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        WlanWebFsSnapshot snap;
        wlan_webfs_get_snapshot(&snap);
        if(!s_have_last || !webfs_snapshot_equal(&snap, &s_last)) {
            s_last = snap;
            s_have_last = true;
            webfs_info_render(app, &snap);
        }
    } else if(event.type == SceneManagerEventTypeBack) {
        /* Return to the Web-Filesystem menu when it is in the stack (SoftAP
         * or connected-WiFi flow). The connect flow has SsidConnect below,
         * whose on_enter would reconnect, so fall back to Main there. When
         * launched straight from the desktop (only this scene is on the
         * stack), leave Back unconsumed so the scene manager pops the scene
         * and closes the app. on_exit stops the server in every case. */
        if(scene_manager_search_and_switch_to_previous_scene(
               app->scene_manager, WlanAppSceneWebFsMenu)) {
            consumed = true;
        } else if(scene_manager_search_and_switch_to_previous_scene(
                      app->scene_manager, WlanAppSceneMain)) {
            consumed = true;
        }
    }

    return consumed;
}

void wlan_app_scene_webfs_info_on_exit(void* context) {
    WlanApp* app = context;
    wlan_webfs_stop();
    s_have_last = false;
}
