#include "../power_settings_app.h"

void power_settings_scene_wifi_status_on_enter(void* context) {
    PowerSettingsApp* app = context;
    wifi_status_reset(app->wifi_status);
    wifi_status_update(app->wifi_status);
    view_dispatcher_switch_to_view(app->view_dispatcher, PowerSettingsAppViewWifiStatus);
}

bool power_settings_scene_wifi_status_on_event(void* context, SceneManagerEvent event) {
    PowerSettingsApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        wifi_status_update(app->wifi_status);
        consumed = true;
    }

    return consumed;
}

void power_settings_scene_wifi_status_on_exit(void* context) {
    UNUSED(context);
}
