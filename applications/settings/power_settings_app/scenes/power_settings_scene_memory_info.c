#include "../power_settings_app.h"
#include <furi_hal_memory.h>

void power_settings_scene_memory_info_dialog_callback(DialogExResult result, void* context) {
    furi_assert(context);
    PowerSettingsApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, result);
}

void power_settings_scene_memory_info_on_enter(void* context) {
    PowerSettingsApp* app = context;
    DialogEx* dialog = app->dialog;

    FuriHalMemoryReport report;
    furi_hal_memory_get_report(&report);
    char text[128];
    furi_hal_memory_report_format(&report, text, sizeof(text));

    dialog_ex_set_header(dialog, "Memory Info", 64, 0, AlignCenter, AlignTop);
    dialog_ex_set_text(dialog, text, 4, 14, AlignLeft, AlignTop);
    dialog_ex_set_center_button_text(dialog, "Ok");
    dialog_ex_set_result_callback(dialog, power_settings_scene_memory_info_dialog_callback);
    dialog_ex_set_context(dialog, app);

    view_dispatcher_switch_to_view(app->view_dispatcher, PowerSettingsAppViewDialog);
}

bool power_settings_scene_memory_info_on_event(void* context, SceneManagerEvent event) {
    PowerSettingsApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == DialogExResultCenter) {
            scene_manager_previous_scene(app->scene_manager);
        }
        consumed = true;
    }
    return consumed;
}

void power_settings_scene_memory_info_on_exit(void* context) {
    PowerSettingsApp* app = context;
    dialog_ex_reset(app->dialog);
}
