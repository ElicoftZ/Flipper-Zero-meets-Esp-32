#include "power_settings.h"
#include "power_settings_filename.h"

#include <boards/board.h>
#include <furi_hal_memory.h>
#include <saved_struct.h>
#include <storage/storage.h>

#define TAG "PowerSettings"

#define POWER_SETTINGS_VER_1 (1) // Previous version number
#define POWER_SETTINGS_VER_2 (2) // Previous version number
#define POWER_SETTINGS_VER_3 (3) // Previous version number
#define POWER_SETTINGS_VER   (4) // New version number

#define POWER_SETTINGS_PATH     INT_PATH(POWER_SETTINGS_FILE_NAME)
#define POWER_SETTINGS_MAGIC_V1 (0x19)
#define POWER_SETTINGS_MAGIC_V2 (0x21)
#define POWER_SETTINGS_MAGIC_V3 (0x21)
#define POWER_SETTINGS_MAGIC    (0x21)

#ifndef BOARD_DEFAULT_AUTO_POWEROFF_DELAY_MS
#define BOARD_DEFAULT_AUTO_POWEROFF_DELAY_MS (0U)
#endif

typedef struct {
    uint32_t auto_poweroff_delay_ms;
} PowerSettingsPrevious;

typedef struct {
    uint32_t auto_poweroff_delay_ms;
    uint8_t charge_supress_percent;
} PowerSettingsV2;

typedef struct {
    uint32_t auto_poweroff_delay_ms;
    uint8_t charge_supress_percent;
} PowerSettingsV3;

uint32_t power_settings_sram_warning_floor_default(void) {
    return (uint32_t)furi_hal_memory_sram_floor();
}

static bool power_settings_sram_warning_floor_valid(uint32_t bytes) {
    if(bytes == POWER_SRAM_WARNING_FLOOR_OFF_BYTES) return true;
    const uint32_t min_bytes = power_settings_sram_warning_floor_default();
    if(min_bytes > POWER_SRAM_WARNING_FLOOR_MAX_BYTES) return false;
    return bytes >= min_bytes && bytes <= POWER_SRAM_WARNING_FLOOR_MAX_BYTES &&
           ((bytes - min_bytes) % POWER_SRAM_WARNING_FLOOR_STEP_BYTES) == 0U;
}

/* The v3 bump migrates boards that gained a default idle deep sleep (T-Embed:
 * 2 minutes). An old v2 file saved as the previous OFF default is upgraded once;
 * a user-selected timeout or later OFF in v3 is preserved. */
static void power_settings_apply_board_defaults(PowerSettings* settings, bool migrating) {
#if BOARD_DEFAULT_AUTO_POWEROFF_DELAY_MS > 0
    if(migrating && settings->auto_poweroff_delay_ms == 0) {
        settings->auto_poweroff_delay_ms = BOARD_DEFAULT_AUTO_POWEROFF_DELAY_MS;
    }
#else
    (void)migrating;
#endif
}

void power_settings_load(PowerSettings* settings) {
    furi_assert(settings);

    bool success = false;
    bool needs_save = false;

    do {
        uint8_t version;
        if(!saved_struct_get_metadata(POWER_SETTINGS_PATH, NULL, &version, NULL)) break;

        // if config actual version - load it directly
        if(version == POWER_SETTINGS_VER) {
            success = saved_struct_load(
                POWER_SETTINGS_PATH,
                settings,
                sizeof(PowerSettings),
                POWER_SETTINGS_MAGIC,
                POWER_SETTINGS_VER);
            if(success &&
               !power_settings_sram_warning_floor_valid(settings->sram_warning_floor_bytes)) {
                settings->sram_warning_floor_bytes = power_settings_sram_warning_floor_default();
                needs_save = true;
            }
        } else if(version == POWER_SETTINGS_VER_3) {
            PowerSettingsV3 previous = {0};
            success = saved_struct_load(
                POWER_SETTINGS_PATH,
                &previous,
                sizeof(PowerSettingsV3),
                POWER_SETTINGS_MAGIC_V3,
                POWER_SETTINGS_VER_3);
            if(success) {
                settings->auto_poweroff_delay_ms = previous.auto_poweroff_delay_ms;
                settings->charge_supress_percent = previous.charge_supress_percent;
                settings->sram_warning_floor_bytes = power_settings_sram_warning_floor_default();
                needs_save = true;
            }
        } else if(version == POWER_SETTINGS_VER_2) {
            PowerSettingsV2 previous = {0};
            success = saved_struct_load(
                POWER_SETTINGS_PATH,
                &previous,
                sizeof(PowerSettingsV2),
                POWER_SETTINGS_MAGIC_V2,
                POWER_SETTINGS_VER_2);
            if(success) {
                settings->auto_poweroff_delay_ms = previous.auto_poweroff_delay_ms;
                settings->charge_supress_percent = previous.charge_supress_percent;
                power_settings_apply_board_defaults(settings, true);
                settings->sram_warning_floor_bytes = power_settings_sram_warning_floor_default();
                needs_save = true;
            }

            // if config previous version - load it and manual set new settings to inital value
        } else if(version == POWER_SETTINGS_VER_1) {
            PowerSettingsPrevious* settings_previous = malloc(sizeof(PowerSettingsPrevious));

            success = saved_struct_load(
                POWER_SETTINGS_PATH,
                settings_previous,
                sizeof(PowerSettingsPrevious),
                POWER_SETTINGS_MAGIC_V1,
                POWER_SETTINGS_VER_1);
            // new settings initialization
            if(success) {
                settings->auto_poweroff_delay_ms = settings_previous->auto_poweroff_delay_ms;
                settings->charge_supress_percent = 0;
                power_settings_apply_board_defaults(settings, true);
                settings->sram_warning_floor_bytes = power_settings_sram_warning_floor_default();
                needs_save = true;
            }

            free(settings_previous);
        }

    } while(false);

    if(!success) {
        FURI_LOG_W(TAG, "Failed to load file, using defaults");
        memset(settings, 0, sizeof(PowerSettings));
        settings->auto_poweroff_delay_ms = BOARD_DEFAULT_AUTO_POWEROFF_DELAY_MS;
        settings->sram_warning_floor_bytes = power_settings_sram_warning_floor_default();
        power_settings_save(settings);
    } else if(needs_save) {
        power_settings_save(settings);
    }
}

void power_settings_save(const PowerSettings* settings) {
    furi_assert(settings);

    const bool success = saved_struct_save(
        POWER_SETTINGS_PATH,
        settings,
        sizeof(PowerSettings),
        POWER_SETTINGS_MAGIC,
        POWER_SETTINGS_VER);

    if(!success) {
        FURI_LOG_E(TAG, "Failed to save file");
    }
}
