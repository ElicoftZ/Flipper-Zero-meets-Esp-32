#include "../power_settings_app.h"
#include <lib/toolbox/value_index.h>

enum PowerSettingsSubmenuIndex {
    PowerSettingsSubmenuIndexBatteryInfo,
    PowerSettingsSubmenuIndexMemoryInfo,
    PowerSettingsSubmenuIndexRadioStatus,
    PowerSettingsSubmenuIndexWifiStatus,
    PowerSettingsSubmenuIndexRamWarnings,
    PowerSettingsSubmenuIndexHandoverLog,
    PowerSettingsSubmenuIndexReboot,
    PowerSettingsSubmenuIndexOff,
    PowerSettingsSubmenuIndexAutoPowerOff,
};

#define AUTO_POWEROFF_DELAY_COUNT 9
const char* const auto_poweroff_delay_text[AUTO_POWEROFF_DELAY_COUNT] =
    {"OFF", "2min", "5min", "10min", "15min", "30min", "45min", "60min", "90min"};

const uint32_t auto_poweroff_delay_value[AUTO_POWEROFF_DELAY_COUNT] =
    {0, 120000, 300000, 600000, 900000, 1800000, 2700000, 3600000, 5400000};

#define CHARGE_SUPRESS_PERCENT_COUNT 6
const char* const charge_supress_percent_text[CHARGE_SUPRESS_PERCENT_COUNT] =
    {"OFF", "90%", "85%", "80%", "75%", "70%"};

const uint32_t charge_supress_percent_value[CHARGE_SUPRESS_PERCENT_COUNT] = {0, 90, 85, 80, 75, 70};

// change variable_item_list visible text and charge_supress_percent_settings when user change item in variable_item_list
static void power_settings_scene_start_charge_supress_percent_changed(VariableItem* item) {
    PowerSettingsApp* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);

    variable_item_set_current_value_text(item, charge_supress_percent_text[index]);
    app->settings.charge_supress_percent = charge_supress_percent_value[index];
}

// change variable_item_list visible text and app_poweroff_delay_time_settings when user change item in variable_item_list
static void power_settings_scene_start_auto_poweroff_delay_changed(VariableItem* item) {
    PowerSettingsApp* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);

    variable_item_set_current_value_text(item, auto_poweroff_delay_text[index]);
    app->settings.auto_poweroff_delay_ms = auto_poweroff_delay_value[index];
}

static uint8_t power_settings_scene_start_sram_warning_floor_count(void) {
    const uint32_t default_bytes = power_settings_sram_warning_floor_default();
    if(default_bytes > POWER_SRAM_WARNING_FLOOR_MAX_BYTES) return 1;
    return (uint8_t)(1U + (POWER_SRAM_WARNING_FLOOR_MAX_BYTES - default_bytes) /
                              POWER_SRAM_WARNING_FLOOR_STEP_BYTES +
                        1U);
}

static uint32_t power_settings_scene_start_sram_warning_floor_value(uint8_t index) {
    if(index == 0) return POWER_SRAM_WARNING_FLOOR_OFF_BYTES;
    return power_settings_sram_warning_floor_default() +
           (uint32_t)(index - 1U) * POWER_SRAM_WARNING_FLOOR_STEP_BYTES;
}

static uint8_t power_settings_scene_start_sram_warning_floor_index(uint32_t bytes) {
    if(bytes == POWER_SRAM_WARNING_FLOOR_OFF_BYTES) return 0;
    const uint32_t default_bytes = power_settings_sram_warning_floor_default();
    if(bytes <= default_bytes) return 1;
    const uint8_t count = power_settings_scene_start_sram_warning_floor_count();
    uint8_t index = (uint8_t)(1U + (bytes - default_bytes) / POWER_SRAM_WARNING_FLOOR_STEP_BYTES);
    if(index >= count) index = (uint8_t)(count - 1U);
    return index;
}

static void power_settings_scene_start_sram_warning_floor_format(
    uint32_t bytes,
    char* text,
    size_t size) {
    if(bytes == POWER_SRAM_WARNING_FLOOR_OFF_BYTES) {
        snprintf(text, size, "OFF");
    } else {
        snprintf(text, size, "%uK", (unsigned)(bytes / 1024U));
    }
}

static void power_settings_scene_start_sram_warning_floor_changed(VariableItem* item) {
    PowerSettingsApp* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);
    uint32_t bytes = power_settings_scene_start_sram_warning_floor_value(index);

    char text[16];
    power_settings_scene_start_sram_warning_floor_format(bytes, text, sizeof(text));
    variable_item_set_current_value_text(item, text);
    app->settings.sram_warning_floor_bytes = bytes;
}

static void power_settings_scene_start_submenu_callback(void* context, uint32_t index) {
    //show selected menu screen by index
    furi_assert(context);
    PowerSettingsApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, index);
}

void power_settings_scene_start_on_enter(void* context) {
    PowerSettingsApp* app = context;
    VariableItemList* variable_item_list = app->variable_item_list;

    variable_item_list_add(variable_item_list, "Battery Info", 1, NULL, NULL);
    variable_item_list_add(variable_item_list, "Memory Info", 1, NULL, NULL);
    variable_item_list_add(variable_item_list, "Radio Status", 1, NULL, NULL);
    variable_item_list_add(variable_item_list, "WiFi Status", 1, NULL, NULL);
    variable_item_list_add(variable_item_list, "RAM Warnings", 1, NULL, NULL);
    variable_item_list_add(variable_item_list, "Handover Log", 1, NULL, NULL);
    variable_item_list_add(variable_item_list, "Reboot", 1, NULL, NULL);
    variable_item_list_add(variable_item_list, "Power OFF", 1, NULL, NULL);

    VariableItem* item;
    uint8_t value_index;

    item = variable_item_list_add(
        variable_item_list,
        "Auto PowerOff",
        AUTO_POWEROFF_DELAY_COUNT,
        power_settings_scene_start_auto_poweroff_delay_changed,
        app);

    value_index = value_index_uint32(
        app->settings.auto_poweroff_delay_ms,
        auto_poweroff_delay_value,
        AUTO_POWEROFF_DELAY_COUNT);
    variable_item_set_current_value_index(item, value_index);
    variable_item_set_current_value_text(item, auto_poweroff_delay_text[value_index]);

    item = variable_item_list_add(
        variable_item_list,
        "Limit Charge",
        CHARGE_SUPRESS_PERCENT_COUNT,
        power_settings_scene_start_charge_supress_percent_changed,
        app);

    value_index = value_index_uint32(
        app->settings.charge_supress_percent,
        charge_supress_percent_value,
        CHARGE_SUPRESS_PERCENT_COUNT);
    variable_item_set_current_value_index(item, value_index);
    variable_item_set_current_value_text(item, charge_supress_percent_text[value_index]);

    item = variable_item_list_add(
        variable_item_list,
        "Low SRAM Floor",
        power_settings_scene_start_sram_warning_floor_count(),
        power_settings_scene_start_sram_warning_floor_changed,
        app);

    value_index =
        power_settings_scene_start_sram_warning_floor_index(app->settings.sram_warning_floor_bytes);
    variable_item_set_current_value_index(item, value_index);
    char floor_text[16];
    power_settings_scene_start_sram_warning_floor_format(
        power_settings_scene_start_sram_warning_floor_value(value_index),
        floor_text,
        sizeof(floor_text));
    variable_item_set_current_value_text(item, floor_text);

    variable_item_list_set_selected_item(
        variable_item_list,
        scene_manager_get_scene_state(app->scene_manager, PowerSettingsAppSceneStart));
    variable_item_list_set_enter_callback(
        variable_item_list, power_settings_scene_start_submenu_callback, app);
    view_dispatcher_switch_to_view(app->view_dispatcher, PowerSettingsAppViewVariableItemList);
}

bool power_settings_scene_start_on_event(void* context, SceneManagerEvent event) {
    PowerSettingsApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == PowerSettingsSubmenuIndexBatteryInfo) {
            scene_manager_next_scene(app->scene_manager, PowerSettingsAppSceneBatteryInfo);
        } else if(event.event == PowerSettingsSubmenuIndexMemoryInfo) {
            scene_manager_next_scene(app->scene_manager, PowerSettingsAppSceneMemoryInfo);
        } else if(event.event == PowerSettingsSubmenuIndexRadioStatus) {
            scene_manager_next_scene(app->scene_manager, PowerSettingsAppSceneRadioStatus);
        } else if(event.event == PowerSettingsSubmenuIndexWifiStatus) {
            scene_manager_next_scene(app->scene_manager, PowerSettingsAppSceneWifiStatus);
        } else if(event.event == PowerSettingsSubmenuIndexRamWarnings) {
            scene_manager_next_scene(app->scene_manager, PowerSettingsAppSceneRamWarnings);
        } else if(event.event == PowerSettingsSubmenuIndexHandoverLog) {
            scene_manager_next_scene(app->scene_manager, PowerSettingsAppSceneHandoverLog);
        } else if(event.event == PowerSettingsSubmenuIndexReboot) {
            scene_manager_next_scene(app->scene_manager, PowerSettingsAppSceneReboot);
        } else if(event.event == PowerSettingsSubmenuIndexOff) {
            scene_manager_next_scene(app->scene_manager, PowerSettingsAppScenePowerOff);
        }
        scene_manager_set_scene_state(app->scene_manager, PowerSettingsAppSceneStart, event.event);
        consumed = true;
    }
    return consumed;
}

void power_settings_scene_start_on_exit(void* context) {
    PowerSettingsApp* app = context;
    variable_item_list_reset(app->variable_item_list);
    power_settings_save(&app->settings);
}
