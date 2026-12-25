#include "../power_settings_app.h"

void power_settings_scene_memory_info_on_enter(void* context) {
    PowerSettingsApp* app = context;
    memory_monitor_reset(app->memory_monitor);
    memory_monitor_update(app->memory_monitor);
    view_dispatcher_switch_to_view(app->view_dispatcher, PowerSettingsAppViewMemoryMonitor);
}

bool power_settings_scene_memory_info_on_event(void* context, SceneManagerEvent event) {
    PowerSettingsApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        memory_monitor_update(app->memory_monitor);
        consumed = true;
    }

    return consumed;
}

void power_settings_scene_memory_info_on_exit(void* context) {
    UNUSED(context);
}
