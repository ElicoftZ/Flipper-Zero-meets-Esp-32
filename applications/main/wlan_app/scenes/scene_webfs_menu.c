/* Web-Filesystem entry menu: pick the connected WiFi network or the built-in
 * SoftAP file server. Ported from Sor3nt v2.0.0 (GPL-3.0). */

#include "../wlan_app.h"

enum {
    WebFsMenuUseWifi,
    WebFsMenuSoftAp,
};

static void webfs_menu_submenu_cb(void* context, uint32_t index) {
    WlanApp* app = context;
    view_dispatcher_send_custom_event(
        app->view_dispatcher,
        index == WebFsMenuUseWifi ? WlanAppCustomEventWebFsSelectWifi :
                                    WlanAppCustomEventWebFsDedicatedAp);
}

void wlan_app_scene_webfs_menu_on_enter(void* context) {
    WlanApp* app = context;
    app->webfs_flow = false;
    submenu_reset(app->submenu);
    submenu_set_header_centered(app->submenu, "Web-Filesystem");
    submenu_add_item(
        app->submenu,
        app->connected ? "Connected WiFi" : "Connect WiFi",
        WebFsMenuUseWifi,
        webfs_menu_submenu_cb,
        app);
    submenu_add_item(
        app->submenu, "Built-in SoftAP", WebFsMenuSoftAp, webfs_menu_submenu_cb, app);
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewSubmenu);
}

bool wlan_app_scene_webfs_menu_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == WlanAppCustomEventWebFsSelectWifi) {
            if(app->connected) {
                scene_manager_set_scene_state(
                    app->scene_manager, WlanAppSceneWebFsInfo, 0 /* STA */);
                scene_manager_next_scene(app->scene_manager, WlanAppSceneWebFsInfo);
            } else {
                /* Reuse the Select Wifi / connect flow; scene_ssid_connect
                 * routes to WebFsInfo on successful connect. */
                app->webfs_flow = true;
                scene_manager_next_scene(app->scene_manager, WlanAppSceneConnect);
            }
            consumed = true;
        } else if(event.event == WlanAppCustomEventWebFsDedicatedAp) {
            scene_manager_next_scene(app->scene_manager, WlanAppSceneWebFsAp);
            consumed = true;
        }
    }

    return consumed;
}

void wlan_app_scene_webfs_menu_on_exit(void* context) {
    WlanApp* app = context;
    submenu_reset(app->submenu);
}
