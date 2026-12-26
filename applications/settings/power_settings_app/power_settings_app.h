#pragma once

#include <furi.h>
#include <power/power_service/power.h>
#include <power/power_service/power_settings.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/scene_manager.h>
#include <assets_icons.h>

#include "views/battery_info.h"
#include "views/memory_monitor.h"
#include "views/radio_status.h"
#include "views/wifi_status.h"
#include "views/ram_warnings.h"
#include "views/handover_log.h"
#include <gui/modules/submenu.h>
#include <gui/modules/variable_item_list.h>
#include <gui/modules/dialog_ex.h>

#include "scenes/power_settings_scene.h"

typedef struct {
    PowerSettings settings;
    Power* power;
    Gui* gui;
    SceneManager* scene_manager;
    ViewDispatcher* view_dispatcher;
    BatteryInfo* battery_info;
    MemoryMonitor* memory_monitor;
    RadioStatus* radio_status;
    WifiStatus* wifi_status;
    RamWarnings* ram_warnings;
    HandoverLog* handover_log;
    Submenu* submenu;
    DialogEx* dialog;
    PowerInfo info;
    VariableItemList* variable_item_list;
} PowerSettingsApp;

typedef enum {
    PowerSettingsAppViewBatteryInfo,
    PowerSettingsAppViewSubmenu,
    PowerSettingsAppViewDialog,
    PowerSettingsAppViewVariableItemList,
    PowerSettingsAppViewMemoryMonitor,
    PowerSettingsAppViewRadioStatus,
    PowerSettingsAppViewWifiStatus,
    PowerSettingsAppViewRamWarnings,
    PowerSettingsAppViewHandoverLog
} PowerSettingsAppView;

typedef enum {
    RebootTypeDFU,
    RebootTypeNormal
} RebootType;
