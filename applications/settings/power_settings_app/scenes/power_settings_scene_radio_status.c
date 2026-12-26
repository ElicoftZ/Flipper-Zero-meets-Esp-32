#include "../power_settings_app.h"

void power_settings_scene_radio_status_on_enter(void* context) {
    PowerSettingsApp* app = context;
    radio_status_reset(app->radio_status);
    radio_status_update(app->radio_status);
    view_dispatcher_switch_to_view(app->view_dispatcher, PowerSettingsAppViewRadioStatus);
}

bool power_settings_scene_radio_status_on_event(void* context, SceneManagerEvent event) {
    PowerSettingsApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        radio_status_update(app->radio_status);
        consumed = true;
    }

    return consumed;
}

void power_settings_scene_radio_status_on_exit(void* context) {
    UNUSED(context);
}
