#pragma once

#include <stdint.h>
#include <stdbool.h>

/* Low-SRAM warning floor bounds: selectable in 8 KB steps from the board
 * default up to 64 KB, or OFF to warn only below the DMA reserve. */
#define POWER_SRAM_WARNING_FLOOR_OFF_BYTES  (0U)
#define POWER_SRAM_WARNING_FLOOR_STEP_BYTES (8U * 1024U)
#define POWER_SRAM_WARNING_FLOOR_MAX_BYTES  (64U * 1024U)

typedef struct {
    uint32_t auto_poweroff_delay_ms;
    uint8_t charge_supress_percent;
    uint32_t sram_warning_floor_bytes;
} PowerSettings;

#ifdef __cplusplus
extern "C" {
#endif

void power_settings_load(PowerSettings* settings);
void power_settings_save(const PowerSettings* settings);
uint32_t power_settings_sram_warning_floor_default(void);

#ifdef __cplusplus
}
#endif
