#include "../power_settings_app.h"

void power_settings_scene_handover_log_on_enter(void* context) {
    PowerSettingsApp* app = context;
    handover_log_reset(app->handover_log);
    handover_log_update(app->handover_log);
    view_dispatcher_switch_to_view(app->view_dispatcher, PowerSettingsAppViewHandoverLog);
}

bool power_settings_scene_handover_log_on_event(void* context, SceneManagerEvent event) {
    PowerSettingsApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        handover_log_update(app->handover_log);
        consumed = true;
    }

    return consumed;
}

void power_settings_scene_handover_log_on_exit(void* context) {
    UNUSED(context);
}
