#include "furi_hal_i2c_shared.h"

#include <furi.h>

static FuriMutex* shared_i2c_mutex = NULL;

static FuriMutex* furi_hal_shared_i2c_mutex(void) {
    if(!shared_i2c_mutex) {
        shared_i2c_mutex = furi_mutex_alloc(FuriMutexTypeRecursive);
        furi_check(shared_i2c_mutex);
    }
    return shared_i2c_mutex;
}

void furi_hal_shared_i2c_lock(void) {
    furi_check(furi_mutex_acquire(furi_hal_shared_i2c_mutex(), FuriWaitForever) == FuriStatusOk);
}

void furi_hal_shared_i2c_unlock(void) {
    furi_check(furi_mutex_release(furi_hal_shared_i2c_mutex()) == FuriStatusOk);
}
