#include "desktop_settings.h"
#include "desktop_settings_filename.h"

#include <saved_struct.h>
#include <storage/storage.h>
#include <boards/board.h>
#include <string.h>

#define TAG "DesktopSettings"

#define DESKTOP_SETTINGS_VER_14 (14)
#define DESKTOP_SETTINGS_VER_17 (17)
#define DESKTOP_SETTINGS_VER_18 (18)
#define DESKTOP_SETTINGS_VER_19 (19)
#define DESKTOP_SETTINGS_VER_20 (20)
#define DESKTOP_SETTINGS_VER_21 (21)
#define DESKTOP_SETTINGS_VER_22 (22)
#define DESKTOP_SETTINGS_VER    (23)

#define DESKTOP_SETTINGS_PATH  INT_PATH(DESKTOP_SETTINGS_FILE_NAME)
#define DESKTOP_SETTINGS_MAGIC (0x17)

typedef struct {
    uint32_t auto_lock_delay_ms;
    uint8_t displayBatteryPercentage;
    uint8_t dummy_mode;
    uint8_t display_clock;
    FavoriteApp favorite_apps[FavoriteAppNumber];
    FavoriteApp dummy_apps[DummyAppNumber];
} DesktopSettingsV14;

typedef struct {
    uint32_t auto_lock_delay_ms;
    uint8_t usb_inhibit_auto_lock;
    uint8_t displayBatteryPercentage;
    uint8_t dummy_mode;
    uint8_t display_clock;
    FavoriteApp favorite_apps[FavoriteAppNumber];
    FavoriteApp dummy_apps[DummyAppNumber];
} DesktopSettingsV17;

typedef struct {
    uint32_t auto_lock_delay_ms;
    uint8_t usb_inhibit_auto_lock;
    uint8_t displayBatteryPercentage;
    uint8_t dummy_mode;
    uint8_t display_clock;
    FavoriteApp favorite_apps[FavoriteAppNumber];
    FavoriteApp dummy_apps[DummyAppNumber];
    uint8_t hold_ok_action;
} DesktopSettingsV18;

typedef struct {
    uint32_t auto_lock_delay_ms;
    uint8_t usb_inhibit_auto_lock;
    uint8_t displayBatteryPercentage;
    uint8_t dummy_mode;
    uint8_t display_clock;
    FavoriteApp favorite_apps[FavoriteAppNumber];
    FavoriteApp dummy_apps[DummyAppNumber];
    uint8_t hold_ok_action;
    uint8_t control_center_style;
} DesktopSettingsV20;

typedef struct {
    uint32_t auto_lock_delay_ms;
    uint8_t usb_inhibit_auto_lock;
    uint8_t displayBatteryPercentage;
    uint8_t dummy_mode;
    uint8_t display_clock;
    FavoriteApp favorite_apps[FavoriteAppNumber];
    FavoriteApp dummy_apps[DummyAppNumber];
    uint8_t hold_ok_action;
    uint8_t control_center_style;
    uint8_t control_center_custom;
    uint8_t control_center_layout[6];
} DesktopSettingsV21;

typedef struct {
    uint32_t auto_lock_delay_ms;
    uint8_t usb_inhibit_auto_lock;
    uint8_t displayBatteryPercentage;
    uint8_t dummy_mode;
    uint8_t display_clock;
    FavoriteApp favorite_apps[FavoriteAppNumber];
    FavoriteApp dummy_apps[DummyAppNumber];
    uint8_t hold_ok_action;
    uint8_t control_center_style;
    uint8_t control_center_custom;
    uint8_t control_center_layout[8];
} DesktopSettingsV22;

/* Map the old 8-slot tile ids (which still included Mesh Clients and the
 * separate Web-Filesystem action) onto the 6-slot board layout. Mesh and the
 * second WiFi tile are folded into the single local WiFi app tile. */
static uint8_t desktop_settings_migrate_tile_id(uint8_t old_id) {
    switch(old_id) {
    case 1:
        return DesktopControlCenterQflipper;
    case 2:
        return DesktopControlCenterUsbStorage;
    case 3:
        return DesktopControlCenterBluetooth;
    case 4: /* Mesh Clients -> WiFi app */
    case 10: /* Web-Filesystem -> WiFi app */
    case 11:
        return DesktopControlCenterWifi;
    case 5:
        return DesktopControlCenterBigFap;
    case 6:
        return DesktopControlCenterStatusLed;
    case 7:
        return DesktopControlCenterDarkMode;
    case 8:
        return DesktopControlCenterLock;
    case 9:
        return DesktopControlCenterFavoriteApp;
    default:
        return DesktopControlCenterNone;
    }
}

static void desktop_settings_migrate_layout(
    DesktopSettings* settings,
    const uint8_t* old_layout,
    size_t old_count) {
    memset(settings->control_center_layout, 0, sizeof(settings->control_center_layout));
    if(!settings->control_center_custom || !old_layout) return;

    uint8_t used = 0;
    for(size_t i = 0; i < old_count && used < DESKTOP_CONTROL_CENTER_TILE_COUNT; i++) {
        const uint8_t id = desktop_settings_migrate_tile_id(old_layout[i]);
        if(id == DesktopControlCenterNone) continue;
        bool duplicate = false;
        for(uint8_t j = 0; j < used; j++) {
            if(settings->control_center_layout[j] == id) {
                duplicate = true;
                break;
            }
        }
        if(!duplicate) settings->control_center_layout[used++] = id;
    }
}

static void desktop_settings_migrate_v21(
    DesktopSettings* settings,
    const DesktopSettingsV21* settings_v21) {
    settings->auto_lock_delay_ms = settings_v21->auto_lock_delay_ms;
    settings->usb_inhibit_auto_lock = settings_v21->usb_inhibit_auto_lock;
    settings->displayBatteryPercentage = settings_v21->displayBatteryPercentage;
    settings->dummy_mode = settings_v21->dummy_mode;
    settings->display_clock = settings_v21->display_clock;
    memcpy(
        settings->favorite_apps,
        settings_v21->favorite_apps,
        sizeof(settings->favorite_apps));
    memcpy(settings->dummy_apps, settings_v21->dummy_apps, sizeof(settings->dummy_apps));
    settings->hold_ok_action = settings_v21->hold_ok_action < DesktopHoldOkActionCount ?
                                   settings_v21->hold_ok_action :
                                   DesktopHoldOkActionFavoriteApp;
    settings->control_center_style =
        settings_v21->control_center_style < DesktopControlCenterStyleCount ?
            settings_v21->control_center_style :
            DesktopControlCenterStyleMomentum;
    settings->control_center_custom =
        settings_v21->control_center_custom <= 1 ? settings_v21->control_center_custom : 0;
    desktop_settings_migrate_layout(
        settings, settings_v21->control_center_layout, sizeof(settings_v21->control_center_layout));
}

static void desktop_settings_migrate_v22(
    DesktopSettings* settings,
    const DesktopSettingsV22* settings_v22) {
    settings->auto_lock_delay_ms = settings_v22->auto_lock_delay_ms;
    settings->usb_inhibit_auto_lock = settings_v22->usb_inhibit_auto_lock;
    settings->displayBatteryPercentage = settings_v22->displayBatteryPercentage;
    settings->dummy_mode = settings_v22->dummy_mode;
    settings->display_clock = settings_v22->display_clock;
    memcpy(
        settings->favorite_apps,
        settings_v22->favorite_apps,
        sizeof(settings->favorite_apps));
    memcpy(settings->dummy_apps, settings_v22->dummy_apps, sizeof(settings->dummy_apps));
    settings->hold_ok_action = settings_v22->hold_ok_action < DesktopHoldOkActionCount ?
                                   settings_v22->hold_ok_action :
                                   DesktopHoldOkActionFavoriteApp;
    settings->control_center_style =
        settings_v22->control_center_style < DesktopControlCenterStyleCount ?
            settings_v22->control_center_style :
            DesktopControlCenterStyleMomentum;
    settings->control_center_custom =
        settings_v22->control_center_custom <= 1 ? settings_v22->control_center_custom : 0;
    desktop_settings_migrate_layout(
        settings, settings_v22->control_center_layout, sizeof(settings_v22->control_center_layout));
}

static void desktop_settings_migrate_v20(
    DesktopSettings* settings,
    const DesktopSettingsV20* settings_v20) {
    settings->auto_lock_delay_ms = settings_v20->auto_lock_delay_ms;
    settings->usb_inhibit_auto_lock = settings_v20->usb_inhibit_auto_lock;
    settings->displayBatteryPercentage = settings_v20->displayBatteryPercentage;
    settings->dummy_mode = settings_v20->dummy_mode;
    settings->display_clock = settings_v20->display_clock;
    memcpy(
        settings->favorite_apps,
        settings_v20->favorite_apps,
        sizeof(settings->favorite_apps));
    memcpy(settings->dummy_apps, settings_v20->dummy_apps, sizeof(settings->dummy_apps));
    settings->hold_ok_action =
        settings_v20->hold_ok_action < DesktopHoldOkActionCount ?
            settings_v20->hold_ok_action :
            DesktopHoldOkActionFavoriteApp;
    settings->control_center_style =
        settings_v20->control_center_style < DesktopControlCenterStyleCount ?
            settings_v20->control_center_style :
            DesktopControlCenterStyleMomentum;
    settings->control_center_custom = 0;
    memset(settings->control_center_layout, 0, sizeof(settings->control_center_layout));
}

static void desktop_settings_migrate_v17(
    DesktopSettings* settings,
    const DesktopSettingsV17* settings_v17) {
    settings->auto_lock_delay_ms = settings_v17->auto_lock_delay_ms;
    settings->usb_inhibit_auto_lock = settings_v17->usb_inhibit_auto_lock;
    settings->displayBatteryPercentage = settings_v17->displayBatteryPercentage;
    settings->dummy_mode = settings_v17->dummy_mode;
    settings->display_clock = settings_v17->display_clock;
    memcpy(
        settings->favorite_apps,
        settings_v17->favorite_apps,
        sizeof(settings->favorite_apps));
    memcpy(settings->dummy_apps, settings_v17->dummy_apps, sizeof(settings->dummy_apps));
    settings->hold_ok_action = DesktopHoldOkActionFavoriteApp;
    settings->control_center_style = DesktopControlCenterStyleMomentum;
    settings->control_center_custom = 0;
    memset(settings->control_center_layout, 0, sizeof(settings->control_center_layout));
}

static void desktop_settings_migrate_v18(
    DesktopSettings* settings,
    const DesktopSettingsV18* settings_v18) {
    settings->auto_lock_delay_ms = settings_v18->auto_lock_delay_ms;
    settings->usb_inhibit_auto_lock = settings_v18->usb_inhibit_auto_lock;
    settings->displayBatteryPercentage = settings_v18->displayBatteryPercentage;
    settings->dummy_mode = settings_v18->dummy_mode;
    settings->display_clock = settings_v18->display_clock;
    memcpy(
        settings->favorite_apps,
        settings_v18->favorite_apps,
        sizeof(settings->favorite_apps));
    memcpy(settings->dummy_apps, settings_v18->dummy_apps, sizeof(settings->dummy_apps));
    settings->hold_ok_action =
        settings_v18->hold_ok_action < DesktopHoldOkActionCount ?
            settings_v18->hold_ok_action :
            DesktopHoldOkActionFavoriteApp;
    settings->control_center_style = DesktopControlCenterStyleMomentum;
    settings->control_center_custom = 0;
    memset(settings->control_center_layout, 0, sizeof(settings->control_center_layout));
}

// Actual size of DesktopSettings v13
//static_assert(sizeof(DesktopSettingsV13) == 1234);

void desktop_settings_load(DesktopSettings* settings) {
    furi_assert(settings);

    bool success = false;

    do {
        uint8_t version;
        if(!saved_struct_get_metadata(DESKTOP_SETTINGS_PATH, NULL, &version, NULL)) break;

        if(version == DESKTOP_SETTINGS_VER) {
            success = saved_struct_load(
                DESKTOP_SETTINGS_PATH,
                settings,
                sizeof(DesktopSettings),
                DESKTOP_SETTINGS_MAGIC,
                DESKTOP_SETTINGS_VER);

            if(success && settings->hold_ok_action >= DesktopHoldOkActionCount) {
                settings->hold_ok_action = DesktopHoldOkActionFavoriteApp;
            }
            if(success &&
               settings->control_center_style >= DesktopControlCenterStyleCount) {
                settings->control_center_style = DesktopControlCenterStyleMomentum;
            }
            if(success) {
                if(settings->control_center_custom > 1) settings->control_center_custom = 0;
                for(size_t i = 0; i < DESKTOP_CONTROL_CENTER_TILE_COUNT; i++) {
                    if(settings->control_center_layout[i] >= DesktopControlCenterChoiceCount) {
                        settings->control_center_layout[i] = DesktopControlCenterNone;
                    }
                }
            }

        } else if(version == DESKTOP_SETTINGS_VER_22) {
            DesktopSettingsV22* settings_v22 = malloc(sizeof(DesktopSettingsV22));

            success = saved_struct_load(
                DESKTOP_SETTINGS_PATH,
                settings_v22,
                sizeof(DesktopSettingsV22),
                DESKTOP_SETTINGS_MAGIC,
                DESKTOP_SETTINGS_VER_22);

            if(success) {
                desktop_settings_migrate_v22(settings, settings_v22);
            }

            free(settings_v22);

        } else if(version == DESKTOP_SETTINGS_VER_21) {
            DesktopSettingsV21* settings_v21 = malloc(sizeof(DesktopSettingsV21));

            success = saved_struct_load(
                DESKTOP_SETTINGS_PATH,
                settings_v21,
                sizeof(DesktopSettingsV21),
                DESKTOP_SETTINGS_MAGIC,
                DESKTOP_SETTINGS_VER_21);

            if(success) {
                desktop_settings_migrate_v21(settings, settings_v21);
            }

            free(settings_v21);

        } else if(version == DESKTOP_SETTINGS_VER_20) {
            DesktopSettingsV20* settings_v20 = malloc(sizeof(DesktopSettingsV20));

            success = saved_struct_load(
                DESKTOP_SETTINGS_PATH,
                settings_v20,
                sizeof(DesktopSettingsV20),
                DESKTOP_SETTINGS_MAGIC,
                DESKTOP_SETTINGS_VER_20);

            if(success) {
                desktop_settings_migrate_v20(settings, settings_v20);
            }

            free(settings_v20);

        } else if(version == DESKTOP_SETTINGS_VER_19) {
            DesktopSettingsV20* settings_v19 = malloc(sizeof(DesktopSettingsV20));

            success = saved_struct_load(
                DESKTOP_SETTINGS_PATH,
                settings_v19,
                sizeof(DesktopSettingsV20),
                DESKTOP_SETTINGS_MAGIC,
                DESKTOP_SETTINGS_VER_19);

            if(success) {
                desktop_settings_migrate_v20(settings, settings_v19);
                settings->control_center_style = DesktopControlCenterStyleMomentum;
            }

            free(settings_v19);

        } else if(version == DESKTOP_SETTINGS_VER_18) {
            DesktopSettingsV18* settings_v18 = malloc(sizeof(DesktopSettingsV18));

            success = saved_struct_load(
                DESKTOP_SETTINGS_PATH,
                settings_v18,
                sizeof(DesktopSettingsV18),
                DESKTOP_SETTINGS_MAGIC,
                DESKTOP_SETTINGS_VER_18);

            if(success) {
                desktop_settings_migrate_v18(settings, settings_v18);
            }

            free(settings_v18);

        } else if(version == DESKTOP_SETTINGS_VER_17) {
            DesktopSettingsV17* settings_v17 = malloc(sizeof(DesktopSettingsV17));

            success = saved_struct_load(
                DESKTOP_SETTINGS_PATH,
                settings_v17,
                sizeof(DesktopSettingsV17),
                DESKTOP_SETTINGS_MAGIC,
                DESKTOP_SETTINGS_VER_17);

            if(success) {
                desktop_settings_migrate_v17(settings, settings_v17);
            }

            free(settings_v17);

        } else if(version == DESKTOP_SETTINGS_VER_14) {
            DesktopSettingsV14* settings_v14 = malloc(sizeof(DesktopSettingsV14));

            success = saved_struct_load(
                DESKTOP_SETTINGS_PATH,
                settings_v14,
                sizeof(DesktopSettingsV14),
                DESKTOP_SETTINGS_MAGIC,
                DESKTOP_SETTINGS_VER_14);

            if(success) {
                settings->auto_lock_delay_ms = settings_v14->auto_lock_delay_ms;
                settings->usb_inhibit_auto_lock = 0;
                settings->displayBatteryPercentage = settings_v14->displayBatteryPercentage;
                settings->dummy_mode = settings_v14->dummy_mode;
                settings->display_clock = settings_v14->display_clock;
                memcpy(
                    settings->favorite_apps,
                    settings_v14->favorite_apps,
                    sizeof(settings->favorite_apps));
                memcpy(
                    settings->dummy_apps, settings_v14->dummy_apps, sizeof(settings->dummy_apps));
                settings->hold_ok_action = DesktopHoldOkActionFavoriteApp;
                settings->control_center_style = DesktopControlCenterStyleMomentum;
                settings->control_center_custom = 0;
                memset(
                    settings->control_center_layout,
                    0,
                    sizeof(settings->control_center_layout));
            }

            free(settings_v14);
        }

    } while(false);

    if(!success) {
        FURI_LOG_W(TAG, "Failed to load file, using defaults");
        memset(settings, 0, sizeof(DesktopSettings));
        settings->hold_ok_action = DesktopHoldOkActionFavoriteApp;
        settings->control_center_style = DesktopControlCenterStyleMomentum;
        desktop_settings_save(settings);
    }
}

const char* desktop_control_center_tile_name(uint8_t tile) {
    switch(tile) {
    case DesktopControlCenterNone:
        return "None";
    case DesktopControlCenterQflipper:
        return "qFlipper";
    case DesktopControlCenterUsbStorage:
        return "USB Storage";
    case DesktopControlCenterBluetooth:
        return "Bluetooth";
    case DesktopControlCenterBigFap:
        return "Big FAP Mode";
    case DesktopControlCenterStatusLed:
        return "Status LED";
    case DesktopControlCenterDarkMode:
        return "Dark Mode";
    case DesktopControlCenterLock:
        return "Lock";
    case DesktopControlCenterFavoriteApp:
        return "Favourite app (Hold OK)";
    case DesktopControlCenterWifi:
        return "WiFi";
    default:
        return "None";
    }
}

void desktop_control_center_default_layout(
    uint8_t layout[DESKTOP_CONTROL_CENTER_TILE_COUNT]) {
    if(!layout) return;
    static const uint8_t defaults[DESKTOP_CONTROL_CENTER_TILE_COUNT] = {
        DesktopControlCenterQflipper,
        DesktopControlCenterUsbStorage,
        DesktopControlCenterBluetooth,
        DesktopControlCenterWifi,
#if defined(BOARD_LED_USER_ONLY) && BOARD_LED_USER_ONLY
        /* Boards without a user-status LED skip the Status LED tile, so use
         * the free slot for Dark Mode and keep all six tiles filled. */
        DesktopControlCenterDarkMode,
#else
        DesktopControlCenterStatusLed,
#endif
        DesktopControlCenterLock,
    };
    memcpy(layout, defaults, sizeof(defaults));
}

void desktop_settings_save(const DesktopSettings* settings) {
    furi_assert(settings);

    const bool success = saved_struct_save(
        DESKTOP_SETTINGS_PATH,
        settings,
        sizeof(DesktopSettings),
        DESKTOP_SETTINGS_MAGIC,
        DESKTOP_SETTINGS_VER);

    if(!success) {
        FURI_LOG_E(TAG, "Failed to save file");
    }
}
