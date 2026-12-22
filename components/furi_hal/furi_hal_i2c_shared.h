#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Serialize legacy ESP-IDF I2C transactions on the shared Qwiic/NFC bus.
 * Recursive so the NFC session can hold it across a whole HAL session while
 * nested probe helpers still take it safely on the same thread. */
void furi_hal_shared_i2c_lock(void);
void furi_hal_shared_i2c_unlock(void);

#ifdef __cplusplus
}
#endif
