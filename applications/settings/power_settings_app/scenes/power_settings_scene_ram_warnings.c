#include "../power_settings_app.h"

static void power_settings_scene_ram_warnings_update(PowerSettingsApp* app) {
    PowerSramWarningHistory history;
    power_get_sram_warning_history(app->power, &history);
    ram_warnings_update(app->ram_warnings, &history);
}

void power_settings_scene_ram_warnings_on_enter(void* context) {
    PowerSettingsApp* app = context;
    ram_warnings_reset(app->ram_warnings);
    power_settings_scene_ram_warnings_update(app);
    view_dispatcher_switch_to_view(app->view_dispatcher, PowerSettingsAppViewRamWarnings);
}

bool power_settings_scene_ram_warnings_on_event(void* context, SceneManagerEvent event) {
    PowerSettingsApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        power_settings_scene_ram_warnings_update(app);
        consumed = true;
    }

    return consumed;
}

void power_settings_scene_ram_warnings_on_exit(void* context) {
    UNUSED(context);
}
