/*
 * AirSnitch: client-isolation / reachability test.
 *
 * Ported from Sor3nt's Flipper-Zero-ESP32-Port v2.0.0
 * (applications/main/wlan_app/scenes/scene_airsnitch_scan.c,
 * scene_airsnitch_probe.c, scene_airsnitch_result.c and wlan_airsnitch.*,
 * GPL-3.0) and adapted to this tree:
 *
 *  - L2: wlan_netscan's ARP sweep discovers clients on the current AP.
 *  - L3: wlan_airsnitch's gateway-bounce probes common foreign /24 subnets
 *        from the current (guest) STA (client-isolation bypass).
 *
 * The results list shows every discovered client with its result
 * ("reachable" on the current AP, "routed" through the gateway) and offers
 * "Rerun test". WiFi is off / no clients answer / short heap are shown as
 * clear notices. Back, scene exit and app exit stop the worker, wait for its
 * sockets to close and free the sweep scratch tables.
 */

#include "../wlan_app.h"
#include "../wlan_hal.h"
#include "../wlan_netscan.h"
#include "../wlan_airsnitch.h"

#include <esp_heap_caps.h>
#include <furi_hal_memory.h>
#include <string.h>
#include <stdio.h>

#define AIRSNITCH_L2_MAX_TICKS 80 // ~20 s cap for the ARP sweep (250 ms tick)

/* Space needed for the bounded sweep scratch (~3.6 KB) and the 6 KB worker
 * stack. Refuse below this and show "Not enough RAM" instead of failing
 * half-way through the bring-up. */
#define AIRSNITCH_MIN_FREE_INTERNAL    (14 * 1024)
#define AIRSNITCH_MIN_LARGEST_INTERNAL (8 * 1024)
#define AIRSNITCH_PSRAM_MIN_FREE_INTERNAL (12 * 1024)
#define AIRSNITCH_PSRAM_MIN_LARGEST_INTERNAL (6 * 1024)

#define AIRSNITCH_ACTION_RERUN 0

typedef enum {
    AirSnitchStateProbe = 0,
    AirSnitchStateResult,
    AirSnitchStateNotice,
} AirSnitchState;

static AirSnitchState s_state;
static uint16_t s_ticks;
static bool s_l2_done;
static bool s_finished;
// popup_set_text stores only the pointer — keep the buffer alive across ticks.
static char s_status_text[96];

static void airsnitch_format_ip(uint32_t ip_be, char* out, size_t cap) {
    const uint8_t* b = (const uint8_t*)&ip_be;
    snprintf(
        out,
        cap,
        "%u.%u.%u.%u",
        (unsigned)b[0],
        (unsigned)b[1],
        (unsigned)b[2],
        (unsigned)b[3]);
}

static void airsnitch_retry_cb(GuiButtonType result, InputType type, void* context) {
    WlanApp* app = context;
    if(type == InputTypeShort && result == GuiButtonTypeCenter) {
        view_dispatcher_send_custom_event(
            app->view_dispatcher, WlanAppCustomEventAirSnitchRetry);
    }
}

static void airsnitch_show_notice(WlanApp* app, const char* line1, const char* line2) {
    widget_reset(app->widget);
    widget_add_string_element(
        app->widget, 64, 12, AlignCenter, AlignTop, FontPrimary, "AirSnitch");
    if(line1) {
        widget_add_string_element(
            app->widget, 64, 30, AlignCenter, AlignTop, FontSecondary, line1);
    }
    if(line2) {
        widget_add_string_element(
            app->widget, 64, 42, AlignCenter, AlignTop, FontSecondary, line2);
    }
    widget_add_button_element(app->widget, GuiButtonTypeCenter, "Retry", airsnitch_retry_cb, app);
    s_state = AirSnitchStateNotice;
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewWidget);
}

static void airsnitch_start(WlanApp* app) {
    /* Stop any previous run first so its worker has closed its sockets and
     * freed the scratch tables before the next run resets the state. */
    wlan_airsnitch_stop();
    wlan_netscan_stop_hostname_resolve();

    s_ticks = 0;
    s_l2_done = false;
    s_finished = false;

    wlan_netscan_reset();
    wlan_airsnitch_reset();

    if(!wlan_hal_is_started() || !wlan_hal_is_connected()) {
        airsnitch_show_notice(app, "WiFi is off", "Connect to WiFi first");
        return;
    }

    const size_t freeh = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(freeh <
           furi_hal_internal_budget(AIRSNITCH_MIN_FREE_INTERNAL, AIRSNITCH_PSRAM_MIN_FREE_INTERNAL) ||
       largest <
           furi_hal_internal_budget(AIRSNITCH_MIN_LARGEST_INTERNAL, AIRSNITCH_PSRAM_MIN_LARGEST_INTERNAL)) {
        airsnitch_show_notice(app, "Not enough RAM", "Free up RAM first");
        return;
    }
    if(!wlan_airsnitch_start()) {
        airsnitch_show_notice(app, "Not enough RAM", "Probe start failed");
        return;
    }

    s_state = AirSnitchStateProbe;
    popup_reset(app->popup);
    popup_set_header(app->popup, "AirSnitch", 64, 10, AlignCenter, AlignTop);
    popup_set_text(app->popup, "Probing ...", 64, 34, AlignCenter, AlignCenter);
    popup_set_context(app->popup, app);
    popup_disable_timeout(app->popup);
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewPopup);
}

static bool airsnitch_seen(const uint32_t* seen, uint8_t n, uint32_t ip) {
    for(uint8_t i = 0; i < n; ++i) {
        if(seen[i] == ip) return true;
    }
    return false;
}

static void airsnitch_render_results(WlanApp* app) {
    View* v = app->view_lan;
    wlan_lan_view_clear_menu(v);
    wlan_lan_view_close_menu(v);
    wlan_lan_view_clear(v);

    wlan_lan_view_add_action_centered(v, "Rerun test", AIRSNITCH_ACTION_RERUN);
    wlan_lan_view_add_separator(v);

    const uint32_t own_ip = wlan_hal_get_own_ip();
    const uint32_t gw_ip = wlan_hal_get_gw_ip();
    uint32_t seen[WLAN_AIRSNITCH_MAX_RESULTS];
    uint8_t seen_count = 0;
    uint8_t rows = 0;
    char ip_buf[20];

    // L2: same-subnet clients discovered by the ARP sweep on this AP.
    uint8_t l2 = wlan_netscan_get_host_count();
    for(uint8_t i = 0; i < l2 && rows < WLAN_AIRSNITCH_MAX_RESULTS; ++i) {
        WlanNetscanHost h;
        if(!wlan_netscan_get_host(i, &h)) continue;
        if(h.ip == own_ip || (gw_ip && h.ip == gw_ip)) continue;
        if(airsnitch_seen(seen, seen_count, h.ip)) continue;
        seen[seen_count++] = h.ip;
        airsnitch_format_ip(h.ip, ip_buf, sizeof(ip_buf));
        const char* host = h.hostname[0] ? h.hostname : "?";
        wlan_lan_view_add_device(v, ip_buf, host, "reachable", NULL, true, rows);
        rows++;
    }

    // L3: foreign-subnet hosts reachable through the gateway.
    uint8_t l3 = wlan_airsnitch_get_count();
    for(uint8_t i = 0; i < l3 && rows < WLAN_AIRSNITCH_MAX_RESULTS; ++i) {
        uint32_t ip = 0;
        if(!wlan_airsnitch_get(i, &ip)) continue;
        if(ip == own_ip || (gw_ip && ip == gw_ip)) continue;
        if(airsnitch_seen(seen, seen_count, ip)) continue;
        seen[seen_count++] = ip;
        airsnitch_format_ip(ip, ip_buf, sizeof(ip_buf));
        wlan_lan_view_add_device(v, ip_buf, "?", "routed", NULL, true, rows);
        rows++;
    }

    if(rows == 0) {
        airsnitch_show_notice(app, "No clients answer", NULL);
        return;
    }

    char title[16];
    snprintf(title, sizeof(title), "AirSnitch %u", (unsigned)rows);
    wlan_lan_view_set_header_title(v, title);
    wlan_lan_view_set_empty_text(v, NULL);
    wlan_lan_view_set_force_selection_counter(v, false);
    wlan_lan_view_set_selected(v, 0);
    s_state = AirSnitchStateResult;
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewLan);
}

void wlan_app_scene_airsnitch_on_enter(void* context) {
    WlanApp* app = context;
    s_state = AirSnitchStateProbe;
    s_ticks = 0;
    s_l2_done = false;
    s_finished = false;
    airsnitch_start(app);
}

bool wlan_app_scene_airsnitch_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        if(s_state == AirSnitchStateProbe) {
            if(!wlan_hal_is_connected()) {
                wlan_airsnitch_stop();
                airsnitch_show_notice(app, "WiFi is off", "Connect to WiFi first");
            } else if(s_finished) {
                // Already rendered; wait for the scene switch.
            } else {
                if(!s_l2_done) {
                    bool arp_done = wlan_netscan_arp_step();
                    s_ticks++;
                    if(arp_done || s_ticks >= AIRSNITCH_L2_MAX_TICKS) s_l2_done = true;
                }
                bool l3_done = wlan_airsnitch_is_done();

                char sub[24];
                wlan_airsnitch_get_status(sub, sizeof(sub));
                snprintf(
                    s_status_text,
                    sizeof(s_status_text),
                    "L2 %u  L3 %u%% (%u)\n%s",
                    (unsigned)wlan_netscan_get_host_count(),
                    (unsigned)wlan_airsnitch_get_progress(),
                    (unsigned)wlan_airsnitch_get_count(),
                    sub[0] ? sub : "local /24");
                popup_set_text(app->popup, s_status_text, 64, 34, AlignCenter, AlignCenter);

                if(s_l2_done && l3_done) {
                    s_finished = true;
                    airsnitch_render_results(app);
                }
            }
            consumed = true;
        }
    } else if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == WlanAppCustomEventAirSnitchRetry) {
            airsnitch_start(app);
            consumed = true;
        } else if(event.event == WlanAppCustomEventLanItemOk) {
            if(s_state == AirSnitchStateResult) {
                uint8_t sel = wlan_lan_view_get_selected(app->view_lan);
                WlanLanItem it = wlan_lan_view_get_item(app->view_lan, sel);
                if(it.kind == WlanLanItemKindAction && it.user_id == AIRSNITCH_ACTION_RERUN) {
                    airsnitch_start(app);
                }
                consumed = true;
            }
        } else if(event.event == WlanAppCustomEventLanItemLongOk) {
            if(s_state == AirSnitchStateResult) consumed = true;
        }
    } else if(event.type == SceneManagerEventTypeBack) {
        wlan_airsnitch_stop();
        wlan_netscan_stop_hostname_resolve();
        scene_manager_previous_scene(app->scene_manager);
        consumed = true;
    }

    return consumed;
}

void wlan_app_scene_airsnitch_on_exit(void* context) {
    WlanApp* app = context;

    wlan_airsnitch_stop();
    wlan_netscan_stop_hostname_resolve();

    View* v = app->view_lan;
    wlan_lan_view_clear_menu(v);
    wlan_lan_view_close_menu(v);
    wlan_lan_view_clear(v);
    wlan_lan_view_set_header_title(v, NULL);
    wlan_lan_view_set_empty_text(v, NULL);
    wlan_lan_view_set_force_selection_counter(v, false);
    widget_reset(app->widget);
    popup_reset(app->popup);

    wlan_netscan_reset();
    wlan_airsnitch_reset();

    /* AirSnitch borrowed the shared STA: stop it and release the worker on
     * exit since WiFi is app-local. */
    if(wlan_hal_is_started()) {
        wlan_hal_disconnect();
        wlan_hal_stop();
    }
    wlan_hal_worker_release();

    s_state = AirSnitchStateProbe;
    s_ticks = 0;
    s_l2_done = false;
    s_finished = false;
}
