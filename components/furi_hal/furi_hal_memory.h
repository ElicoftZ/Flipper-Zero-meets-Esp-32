#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

void furi_hal_memory_init(void);
void* furi_hal_memory_alloc(size_t size);
size_t furi_hal_memory_get_free(void);
size_t furi_hal_memory_max_pool_block(void);

/* ---- PSRAM availability gate -------------------------------------------
 *
 * The T-Embed has 8 MB octal PSRAM; the Cardputer has none. Every helper
 * below checks the runtime PSRAM pool first, so the Cardputer path never
 * selects PSRAM even though the same code is compiled for both boards.
 *
 * A board with PSRAM that is full or fragmented falls back to the caller's
 * smaller internal buffer size. The status and reason are explicit so the
 * tools can log/show why the fallback was taken instead of failing silently.
 */
typedef enum {
    FuriHalPsramAvailable = 0,
    FuriHalPsramNoPsram,
    FuriHalPsramExhausted,
    FuriHalPsramFragmented,
} FuriHalPsramStatus;

static inline size_t furi_hal_psram_total(void) {
#ifdef ESP_PLATFORM
    return heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
#else
    return 0;
#endif
}

static inline size_t furi_hal_psram_free_size(void) {
#ifdef ESP_PLATFORM
    if(furi_hal_psram_total() == 0) return 0;
    return heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return 0;
#endif
}

static inline size_t furi_hal_psram_largest(void) {
#ifdef ESP_PLATFORM
    if(furi_hal_psram_total() == 0) return 0;
    return heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return 0;
#endif
}

static inline bool furi_hal_psram_available(void) {
    return furi_hal_psram_total() > 0;
}

/* Pick an internal-RAM budget for the active board. The Cardputer has no PSRAM
 * and needs the full no-PSRAM threshold; the T-Embed has PSRAM, so WiFi, the
 * NimBLE host and large streaming buffers live in external RAM while internal
 * RAM only needs to cover DMA/ISR/TCB work. */
static inline size_t furi_hal_internal_budget(size_t no_psram_bytes, size_t psram_bytes) {
    return furi_hal_psram_available() ? psram_bytes : no_psram_bytes;
}

static inline FuriHalPsramStatus furi_hal_psram_gate(
    size_t bytes,
    size_t* out_free,
    size_t* out_largest) {
    if(out_free) *out_free = 0;
    if(out_largest) *out_largest = 0;

    if(furi_hal_psram_total() == 0) {
        return FuriHalPsramNoPsram;
    }

    const size_t free_bytes = furi_hal_psram_free_size();
    const size_t largest = furi_hal_psram_largest();
    if(out_free) *out_free = free_bytes;
    if(out_largest) *out_largest = largest;

    if(bytes > free_bytes) return FuriHalPsramExhausted;
    if(bytes > largest) return FuriHalPsramFragmented;
    return FuriHalPsramAvailable;
}

static inline const char* furi_hal_psram_status_text(FuriHalPsramStatus status) {
    switch(status) {
    case FuriHalPsramAvailable:
        return "PSRAM available";
    case FuriHalPsramNoPsram:
        return "no PSRAM on this board";
    case FuriHalPsramExhausted:
        return "PSRAM exhausted";
    case FuriHalPsramFragmented:
        return "PSRAM fragmented";
    default:
        return "PSRAM unavailable";
    }
}

static inline void* furi_hal_memory_alloc_internal(size_t bytes) {
    if(bytes == 0) return NULL;
#ifdef ESP_PLATFORM
    void* p = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    void* p = malloc(bytes);
#endif
    if(!p) p = malloc(bytes);
    return p;
}

/* Allocate `psram_bytes` from PSRAM when the gate is open. Otherwise use
 * `internal_bytes` (normally the smaller fallback) in internal RAM. `used_psram`
 * and `actual_bytes` tell the caller how to size/free its structure. */
static inline void* furi_hal_psram_alloc_gate(
    size_t psram_bytes,
    size_t internal_bytes,
    bool* used_psram,
    size_t* actual_bytes,
    FuriHalPsramStatus* status_out) {
    if(used_psram) *used_psram = false;
    if(actual_bytes) *actual_bytes = 0;

    if(psram_bytes == 0) {
        if(status_out) *status_out = FuriHalPsramNoPsram;
        return NULL;
    }
    if(internal_bytes == 0 || internal_bytes > psram_bytes) {
        internal_bytes = psram_bytes;
    }

    FuriHalPsramStatus status = furi_hal_psram_gate(psram_bytes, NULL, NULL);
    if(status_out) *status_out = status;

    if(status == FuriHalPsramAvailable) {
#ifdef ESP_PLATFORM
        void* p = heap_caps_malloc(psram_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
        void* p = NULL;
#endif
        if(p) {
            if(used_psram) *used_psram = true;
            if(actual_bytes) *actual_bytes = psram_bytes;
            return p;
        }
        status = FuriHalPsramExhausted;
        if(status_out) *status_out = status;
    }

    void* p = furi_hal_memory_alloc_internal(internal_bytes);
    if(p && actual_bytes) *actual_bytes = internal_bytes;
    return p;
}

static inline void* furi_hal_psram_alloc_prefer(size_t bytes, bool* used_psram) {
    size_t actual = 0;
    return furi_hal_psram_alloc_gate(bytes, bytes, used_psram, &actual, NULL);
}

static inline void* furi_hal_psram_calloc_gate(
    size_t count,
    size_t size,
    size_t internal_count,
    bool* used_psram,
    size_t* actual_bytes,
    FuriHalPsramStatus* status_out) {
    if(used_psram) *used_psram = false;
    if(actual_bytes) *actual_bytes = 0;
    if(count == 0 || size == 0 || count > SIZE_MAX / size) {
        if(status_out) *status_out = FuriHalPsramExhausted;
        return NULL;
    }

    const size_t psram_bytes = count * size;
    if(internal_count == 0 || internal_count > count) internal_count = count;
    if(internal_count > SIZE_MAX / size) internal_count = count;
    const size_t internal_bytes = internal_count * size;

    FuriHalPsramStatus status = furi_hal_psram_gate(psram_bytes, NULL, NULL);
    if(status_out) *status_out = status;

    if(status == FuriHalPsramAvailable) {
#ifdef ESP_PLATFORM
        void* p = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
        void* p = NULL;
#endif
        if(p) {
            if(used_psram) *used_psram = true;
            if(actual_bytes) *actual_bytes = psram_bytes;
            return p;
        }
        status = FuriHalPsramExhausted;
        if(status_out) *status_out = status;
    }

#ifdef ESP_PLATFORM
    void* p = heap_caps_calloc(internal_count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    void* p = calloc(internal_count, size);
#endif
    if(!p) p = calloc(internal_count, size);
    if(p && actual_bytes) *actual_bytes = internal_bytes;
    return p;
}

static inline void* furi_hal_psram_realloc_gate(
    void* old_ptr,
    size_t old_alloc_bytes,
    size_t psram_bytes,
    size_t internal_bytes,
    bool* used_psram,
    size_t* actual_bytes,
    FuriHalPsramStatus* status_out) {
    if(!old_ptr) {
        return furi_hal_psram_alloc_gate(
            psram_bytes, internal_bytes, used_psram, actual_bytes, status_out);
    }
    if(psram_bytes == 0) return NULL;

    bool new_used = false;
    size_t new_actual = 0;
    void* new_ptr = furi_hal_psram_alloc_gate(
        psram_bytes, internal_bytes, &new_used, &new_actual, status_out);
    if(!new_ptr) return NULL;

    const size_t copy_bytes = old_alloc_bytes < new_actual ? old_alloc_bytes : new_actual;
    if(copy_bytes) memcpy(new_ptr, old_ptr, copy_bytes);
#ifdef ESP_PLATFORM
    heap_caps_free(old_ptr);
#else
    free(old_ptr);
#endif
    if(used_psram) *used_psram = new_used;
    if(actual_bytes) *actual_bytes = new_actual;
    return new_ptr;
}

static inline void furi_hal_psram_free(void* ptr) {
    if(!ptr) return;
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

#ifdef __cplusplus
}
#endif
