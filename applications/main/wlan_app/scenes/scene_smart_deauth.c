#include "../wlan_app.h"
#include "../wlan_hal.h"
#include "../wlan_passwords.h"
#include "../wlan_smart_deauth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Smart Deauth settings menu.
 *
 * Ported from Sor3nt v2.0.0's Smart Deauth (GPL-3.0) and extended with
 * target AP/client selection, reason code and burst/continuous timing.
 */

enum SmartDeauthMenuIndex {
    SdMenuTargetAp = 0,
    SdMenuClients,
    SdMenuMode,
    SdMenuReason,
    SdMenuTiming,
    SdMenuRescan,
    SdMenuStart,
};

static bool s_sd_skip_scan = false;
static bool s_sd_goto_child = false;
static bool s_sd_wifi_off = false;
static int16_t s_sd_target_index = -1;

static void sd_menu_cb(void* context, uint32_t index) {
    WlanApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, index);
}

static bool sd_bssid_valid(const uint8_t* bssid) {
    for(int i = 0; i < 6; ++i) {
        if(bssid[i]) return true;
    }
    return false;
}

static const char* sd_ap_name(const WlanApRecord* ap) {
    return (ap && ap->ssid[0]) ? ap->ssid : "(hidden)";
}

static void sd_clear_clients(WlanApp* app) {
    memset(app->deauth_clients, 0, sizeof(app->deauth_clients));
    app->deauth_client_count = 0;
    app->deauth_auto = false;
    app->picker_associated_ssid[0] = '\0';
}

static void sd_apply_target(WlanApp* app, uint16_t index) {
    if(index >= app->ap_count) return;
    if(memcmp(app->target_ap.bssid, app->ap_records[index].bssid, 6) != 0) {
        sd_clear_clients(app);
    }
    s_sd_target_index = (int16_t)index;
    memcpy(&app->target_ap, &app->ap_records[index], sizeof(WlanApRecord));
    app->target_selected = true;
}

static void sd_menu_scan(WlanApp* app) {
    s_sd_wifi_off = false;
    if(!wlan_hal_is_started()) {
        if(!wlan_hal_start()) {
            s_sd_wifi_off = true;
            s_sd_target_index = -1;
            return;
        }
    }

    wifi_ap_record_t* raw = NULL;
    uint16_t found = 0;
    wlan_hal_scan(&raw, &found, WLAN_APP_MAX_APS);

    app->ap_count = 0;
    if(raw) {
        for(uint16_t i = 0; i < found && app->ap_count < WLAN_APP_MAX_APS; ++i) {
            WlanApRecord* r = &app->ap_records[app->ap_count++];
            memset(r, 0, sizeof(*r));
            strncpy(r->ssid, (const char*)raw[i].ssid, sizeof(r->ssid) - 1);
            memcpy(r->bssid, raw[i].bssid, 6);
            r->rssi = raw[i].rssi;
            r->channel = raw[i].primary;
            r->authmode = raw[i].authmode;
            r->is_open = (raw[i].authmode == WIFI_AUTH_OPEN);
            r->has_password = !r->is_open && wlan_password_exists(r->ssid);
        }
        free(raw);
    }

    s_sd_target_index = -1;
    if(sd_bssid_valid(app->target_ap.bssid)) {
        for(uint16_t i = 0; i < app->ap_count; ++i) {
            if(memcmp(app->ap_records[i].bssid, app->target_ap.bssid, 6) == 0) {
                sd_apply_target(app, i);
                break;
            }
        }
    }
    if(s_sd_target_index < 0 && app->connected && app->connected_ap.ssid[0]) {
        for(uint16_t i = 0; i < app->ap_count; ++i) {
            if(memcmp(app->ap_records[i].bssid, app->connected_ap.bssid, 6) == 0) {
                sd_apply_target(app, i);
                break;
            }
        }
    }
    if(s_sd_target_index < 0 && app->ap_count > 0) {
        sd_apply_target(app, 0);
    }
}

static void sd_menu_build(WlanApp* app) {
    const uint32_t selected = submenu_get_selected_item(app->submenu);
    char label[64];

    submenu_reset(app->submenu);
    submenu_set_header_centered(app->submenu, "Smart Deauth");

    if(s_sd_wifi_off) {
        snprintf(label, sizeof(label), "AP: WiFi is off");
    } else if(app->ap_count == 0) {
        snprintf(label, sizeof(label), "AP: No APs found");
    } else if(s_sd_target_index >= 0 && s_sd_target_index < (int16_t)app->ap_count) {
        snprintf(label, sizeof(label), "AP: %s", sd_ap_name(&app->target_ap));
    } else {
        snprintf(label, sizeof(label), "AP: (gone)");
    }
    submenu_add_item(app->submenu, label, SdMenuTargetAp, sd_menu_cb, app);

    const uint8_t clients = wlan_app_picker_selection_count(app);
    snprintf(label, sizeof(label), "Clients: %u sel", (unsigned)clients);
    submenu_add_item(app->submenu, label, SdMenuClients, sd_menu_cb, app);

    snprintf(
        label,
        sizeof(label),
        "Mode: %s",
        wlan_smart_deauth_mode_name(app->smart_deauth.mode));
    submenu_add_item(app->submenu, label, SdMenuMode, sd_menu_cb, app);

    const uint8_t ridx = app->smart_deauth.reason_index;
    snprintf(
        label,
        sizeof(label),
        "Reason: %u %s",
        (unsigned)wlan_smart_deauth_reason_code(ridx),
        wlan_smart_deauth_reason_name(ridx));
    submenu_add_item(app->submenu, label, SdMenuReason, sd_menu_cb, app);

    snprintf(
        label,
        sizeof(label),
        "Timing: %s",
        wlan_smart_deauth_timing_name(app->smart_deauth.timing));
    submenu_add_item(app->submenu, label, SdMenuTiming, sd_menu_cb, app);

    submenu_add_item(app->submenu, "Rescan APs", SdMenuRescan, sd_menu_cb, app);
    submenu_add_separator(app->submenu);
    submenu_add_item_centered(app->submenu, "Start", SdMenuStart, sd_menu_cb, app);

    submenu_set_selected_item(app->submenu, selected);
}

void wlan_app_scene_smart_deauth_on_enter(void* context) {
    WlanApp* app = context;

    app->channel_mode_active = false;
    wlan_smart_deauth_stop();
    s_sd_goto_child = false;

    /* Rescan on a fresh visit (or if the previous visit left no AP list);
     * keep the list when coming back from the client picker / run screen. */
    if(!s_sd_skip_scan || app->ap_count == 0) {
        sd_menu_scan(app);
        wlan_smart_deauth_remember_connection(app);
    }
    s_sd_skip_scan = false;

    sd_menu_build(app);
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewSubmenu);
}

bool wlan_app_scene_smart_deauth_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        switch(event.event) {
        case SdMenuTargetAp:
            if(s_sd_wifi_off || app->ap_count == 0) {
                sd_menu_scan(app);
            } else if(
                s_sd_target_index >= 0 && s_sd_target_index < (int16_t)app->ap_count) {
                uint16_t next =
                    (uint16_t)((s_sd_target_index + 1) % (int16_t)app->ap_count);
                sd_apply_target(app, next);
            } else {
                sd_apply_target(app, 0);
            }
            sd_menu_build(app);
            consumed = true;
            break;

        case SdMenuClients:
            if(app->ap_count > 0 && s_sd_target_index >= 0) {
                app->channel_mode_active = false;
                s_sd_skip_scan = true;
                s_sd_goto_child = true;
                scene_manager_next_scene(app->scene_manager, WlanAppSceneClientPicker);
            }
            consumed = true;
            break;

        case SdMenuMode:
            app->smart_deauth.mode =
                (app->smart_deauth.mode == WlanSmartDeauthModeTargeted) ?
                    WlanSmartDeauthModeBroadcast :
                    WlanSmartDeauthModeTargeted;
            sd_menu_build(app);
            consumed = true;
            break;

        case SdMenuReason:
            app->smart_deauth.reason_index =
                (uint8_t)((app->smart_deauth.reason_index + 1) %
                          wlan_smart_deauth_reason_count());
            sd_menu_build(app);
            consumed = true;
            break;

        case SdMenuTiming:
            app->smart_deauth.timing =
                (app->smart_deauth.timing == WlanSmartDeauthTimingBurst) ?
                    WlanSmartDeauthTimingContinuous :
                    WlanSmartDeauthTimingBurst;
            sd_menu_build(app);
            consumed = true;
            break;

        case SdMenuRescan:
            sd_menu_scan(app);
            sd_menu_build(app);
            consumed = true;
            break;

        case SdMenuStart:
            s_sd_skip_scan = true;
            s_sd_goto_child = true;
            scene_manager_next_scene(app->scene_manager, WlanAppSceneSmartDeauthRun);
            consumed = true;
            break;
        }
    }

    return consumed;
}

void wlan_app_scene_smart_deauth_on_exit(void* context) {
    WlanApp* app = context;
    submenu_reset(app->submenu);

    if(s_sd_goto_child) {
        s_sd_goto_child = false;
        return;
    }

    wlan_smart_deauth_stop();
    wlan_smart_deauth_restore_connection();
    s_sd_skip_scan = false;
    s_sd_wifi_off = false;
}
