#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#include <esp_heap_caps.h>
#include "boards/board.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum stored/reported length of a radio-session owner label (incl. NUL). */
#define FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX 24U

/* ---- Per-board memory policy defaults -----------------------------------
 *
 * The board headers declare the real values:
 *   - Cardputer / Cardputer-ADV: no PSRAM, internal-SRAM budget only.
 *   - T-Embed: 8 MB octal PSRAM, small internal-SRAM budget.
 * The fallbacks below keep host builds and new boards compiling. */
#ifndef BOARD_HAS_PSRAM
#define BOARD_HAS_PSRAM 0
#endif
#ifndef BOARD_PSRAM_MODE_OCTAL
#define BOARD_PSRAM_MODE_OCTAL 0
#endif
#ifndef BOARD_PSRAM_SIZE_BYTES
#define BOARD_PSRAM_SIZE_BYTES 0U
#endif
#ifndef BOARD_SRAM_BUDGET_BYTES
#ifdef ESP_PLATFORM
#define BOARD_SRAM_BUDGET_BYTES (192U * 1024U)
#else
#define BOARD_SRAM_BUDGET_BYTES 0U
#endif
#endif

/* Healthy free-SRAM floor for the board: below it the low-SRAM warning is
 * shown. No-PSRAM boards keep a larger floor because apps and radio stacks
 * must all fit in internal SRAM; PSRAM boards only need internal SRAM for
 * DMA/ISR and small control structures. */
#ifndef BOARD_SRAM_FLOOR_BYTES
#define BOARD_SRAM_FLOOR_BYTES (16U * 1024U)
#endif

/* Fixed internal-SRAM reserve kept free for DMA/interrupt-critical work.
 * PSRAM-preferred allocations only fall back to internal RAM while this much
 * SRAM (plus the request) remains available; critical/DMA helpers may consume
 * it because they are the allocations the reserve exists for. */
#ifndef FURI_HAL_MEMORY_DMA_RESERVE_BYTES
#define FURI_HAL_MEMORY_DMA_RESERVE_BYTES (8U * 1024U)
#endif

/* ---- WiFi/lwIP core internal-SRAM budget -------------------------------
 * WiFi/lwIP cannot run entirely from PSRAM: the controller, its DMA static
 * RX/TX buffers and the lwIP core control data need internal SRAM. On no-PSRAM
 * boards the whole compact WiFi profile (static_rx=2, dynamic_rx=4,
 * dynamic_tx=4) lives in SRAM. On PSRAM boards with
 * CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP only the controller/DMA pools stay
 * internal while dynamic RX, lwIP pools and the TX cache queue use PSRAM, so
 * a smaller internal floor is enough. 24/12 KB is too low once controller
 * BSS, static RX/TX DMA pools and the WiFi task are counted; 32/16 KB stays
 * below the Cardputer 56/28 KB no-PSRAM gate. */
#define FURI_HAL_MEMORY_WIFI_CORE_MIN_FREE_INTERNAL_SRAM  (56U * 1024U)
#define FURI_HAL_MEMORY_WIFI_CORE_MIN_LARGEST_INTERNAL_SRAM (28U * 1024U)
#define FURI_HAL_MEMORY_WIFI_CORE_MIN_FREE_INTERNAL_PSRAM  (32U * 1024U)
#define FURI_HAL_MEMORY_WIFI_CORE_MIN_LARGEST_INTERNAL_PSRAM (16U * 1024U)

typedef struct {
    size_t min_free_internal;
    size_t min_largest_internal;
} FuriHalMemoryWifiBudget;

static inline void furi_hal_memory_wifi_budget_get(FuriHalMemoryWifiBudget* budget) {
    if(!budget) return;
    if(BOARD_HAS_PSRAM != 0) {
        budget->min_free_internal = FURI_HAL_MEMORY_WIFI_CORE_MIN_FREE_INTERNAL_PSRAM;
        budget->min_largest_internal = FURI_HAL_MEMORY_WIFI_CORE_MIN_LARGEST_INTERNAL_PSRAM;
    } else {
        budget->min_free_internal = FURI_HAL_MEMORY_WIFI_CORE_MIN_FREE_INTERNAL_SRAM;
        budget->min_largest_internal = FURI_HAL_MEMORY_WIFI_CORE_MIN_LARGEST_INTERNAL_SRAM;
    }
}

/* ---- BLE core internal-SRAM budget --------------------------------------
 * The BLE controller and its DMA pools must stay in internal SRAM on every
 * board. On the T-Embed only the NimBLE host buffers may live in PSRAM
 * (CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL); on the no-PSRAM Cardputers the
 * host is internal too. These floors cover the measured controller + NimBLE
 * bring-up with headroom for the running app; below them nimble_port_init()
 * aborts inside ESP-IDF instead of returning an error, so every BLE start
 * path checks this first. */
#define FURI_HAL_MEMORY_BLE_CORE_MIN_FREE_INTERNAL_SRAM  (48U * 1024U)
#define FURI_HAL_MEMORY_BLE_CORE_MIN_FREE_INTERNAL_PSRAM (40U * 1024U)
#define FURI_HAL_MEMORY_BLE_CORE_MIN_LARGEST_INTERNAL    (12U * 1024U)

typedef struct {
    size_t min_free_internal;
    size_t min_largest_internal;
} FuriHalMemoryBleBudget;

typedef struct {
    bool has_psram;
    bool psram_octal;
    size_t psram_size_bytes;
    size_t sram_budget_bytes;
    size_t dma_reserve_bytes;
} FuriHalMemoryPolicy;

typedef struct {
    size_t sram_free;
    size_t sram_largest;
    size_t sram_total;
    size_t psram_free;
    size_t psram_largest;
    size_t psram_total;
    size_t sram_budget;
    size_t dma_reserve;
    bool psram_present;
    bool reserve_ok;
    char radio_core_owner[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX];
    uint32_t radio_core_refcount;
} FuriHalMemoryReport;

void furi_hal_memory_init(void);
void* furi_hal_memory_alloc(size_t size);
size_t furi_hal_memory_get_free(void);
size_t furi_hal_memory_max_pool_block(void);

static inline void furi_hal_memory_policy_get(FuriHalMemoryPolicy* policy) {
    if(!policy) return;
    policy->has_psram = BOARD_HAS_PSRAM != 0;
    policy->psram_octal = BOARD_PSRAM_MODE_OCTAL != 0;
    policy->psram_size_bytes = BOARD_PSRAM_SIZE_BYTES;
    policy->sram_budget_bytes = BOARD_SRAM_BUDGET_BYTES;
    policy->dma_reserve_bytes = FURI_HAL_MEMORY_DMA_RESERVE_BYTES;
}

static inline size_t furi_hal_memory_sram_budget(void) {
    return BOARD_SRAM_BUDGET_BYTES;
}

static inline size_t furi_hal_memory_sram_floor(void) {
    return BOARD_SRAM_FLOOR_BYTES;
}

static inline size_t furi_hal_memory_dma_reserve(void) {
    return FURI_HAL_MEMORY_DMA_RESERVE_BYTES;
}

/* ---- Internal SRAM accounting ------------------------------------------ */

static inline size_t furi_hal_memory_sram_free(void) {
#ifdef ESP_PLATFORM
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    return 0;
#endif
}

static inline size_t furi_hal_memory_sram_largest(void) {
#ifdef ESP_PLATFORM
    return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    return 0;
#endif
}

static inline size_t furi_hal_memory_sram_total(void) {
#ifdef ESP_PLATFORM
    return heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    return 0;
#endif
}

/* Internal SRAM left for optional allocations after preserving the DMA
 * reserve. Returns 0 when the reserve itself is already at risk. */
static inline size_t furi_hal_memory_sram_free_above_reserve(void) {
    const size_t free_bytes = furi_hal_memory_sram_free();
    const size_t reserve = furi_hal_memory_dma_reserve();
    return free_bytes > reserve ? free_bytes - reserve : 0;
}

static inline bool furi_hal_memory_reserve_ok(void) {
    return furi_hal_memory_sram_free() >= furi_hal_memory_dma_reserve();
}

static inline bool furi_hal_memory_sram_has_room(size_t bytes) {
    if(bytes == 0) return false;
    return furi_hal_memory_sram_free_above_reserve() >= bytes &&
           furi_hal_memory_sram_largest() >= bytes;
}

static inline bool furi_hal_memory_wifi_core_fits_values(
    size_t free_bytes,
    size_t largest_bytes) {
    FuriHalMemoryWifiBudget budget;
    furi_hal_memory_wifi_budget_get(&budget);
    return free_bytes >= budget.min_free_internal &&
           largest_bytes >= budget.min_largest_internal;
}

static inline bool furi_hal_memory_wifi_core_fits(void) {
    return furi_hal_memory_wifi_core_fits_values(
        furi_hal_memory_sram_free(), furi_hal_memory_sram_largest());
}

/* ---- Radio-core ownership tracking -------------------------------------
 *
 * WiFi and BLE radio sessions are tracked with explicit per-session leases
 * (tokens) so the memory monitor, the radio status screen and the handover
 * event log can show who owns the shared radio. Every acquisition returns a
 * token, and leave/recover releases exactly that token idempotently: a late or
 * duplicate leave cannot unbalance a newer session, and a wedged/abandoned
 * worker can have its lease released from the owner's timeout path.
 *
 * Leases do NOT change the global malloc policy. Earlier builds latched
 * heap_caps_malloc_extmem_enable(96 KB) for the whole WiFi/BLE session, which
 * forced almost every small allocation into internal SRAM on the T-Embed and
 * starved apps and the radio bring-up gates. Default malloc stays on the board
 * policy (PSRAM-first above the configured small threshold); WiFi/lwIP and
 * NimBLE use ESP-IDF's explicit PSRAM allocation paths and DMA/ISR-critical
 * buffers stay internal through explicit heap_caps allocations. */
typedef enum {
    FuriHalMemoryRadioOwnerNone = 0,
    FuriHalMemoryRadioOwnerWifi,
    FuriHalMemoryRadioOwnerBle,
} FuriHalMemoryRadioOwner;

typedef uint32_t FuriHalMemoryRadioSession;
#define FURI_HAL_MEMORY_RADIO_SESSION_NONE 0U

/* Acquire a radio-core session lease. `owner_name` is a short static label
 * shown in the memory report. */
FuriHalMemoryRadioSession furi_hal_memory_radio_core_enter(
    FuriHalMemoryRadioOwner owner,
    const char* owner_name);

/* Release a session lease by token. Idempotent: an already released/recovered
 * token is a no-op. */
void furi_hal_memory_radio_core_leave(FuriHalMemoryRadioSession session);

/* Release a stale/abandoned session after an owner timeout or task abandon.
 * Logs the dropped owner and remaining refcount. */
bool furi_hal_memory_radio_core_recover(
    FuriHalMemoryRadioSession session,
    const char* reason);

/* Recover stale lease(s) matching an owner kind and optional owner label
 * (NULL/empty label matches every session of that owner kind). Returns the
 * number of released leases. */
uint32_t furi_hal_memory_radio_core_recover_stale(
    FuriHalMemoryRadioOwner owner,
    const char* owner_name,
    const char* reason);

FuriHalMemoryRadioSession furi_hal_memory_wifi_core_enter(const char* owner_name);
void furi_hal_memory_wifi_core_leave(FuriHalMemoryRadioSession session);
FuriHalMemoryRadioSession furi_hal_memory_ble_core_enter(const char* owner_name);
void furi_hal_memory_ble_core_leave(FuriHalMemoryRadioSession session);

/* Live snapshot of the shared radio-core ownership for the memory monitor.
 * `pins_internal_sram` is kept for UI compatibility and is false: leases no
 * longer pin default allocations to internal SRAM. `owner`/`owner_name` name
 * the oldest active session (the primary owner), `refcount` is the total
 * active lease count and `wifi_refcount`/`ble_refcount` are its per-radio
 * split. */
typedef struct {
    bool wifi_core_active;
    bool ble_core_active;
    bool pins_internal_sram;
    FuriHalMemoryRadioOwner owner;
    char owner_name[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX];
    uint32_t refcount;
    uint32_t wifi_refcount;
    uint32_t ble_refcount;
    uint32_t recovered_sessions;
} FuriHalMemoryRadioCoreReport;

void furi_hal_memory_radio_core_get(FuriHalMemoryRadioCoreReport* report);

/* ---- Radio handover events for the memory graph -------------------------
 *
 * Counts the shared-radio owner changes and footprint-gate refusals since
 * boot, and keeps the latest event label/type for the graph header. The
 * memory monitor converts these counters into markers on its rolling graph. */
typedef enum {
    FuriHalMemoryHandoverOwnerChanged = 0,
    FuriHalMemoryHandoverGateRefused,
} FuriHalMemoryHandoverEventType;

typedef struct {
    uint32_t owner_changes;
    uint32_t gate_refusals;
    FuriHalMemoryHandoverEventType last_event_type;
    char last_owner_name[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX];
} FuriHalMemoryHandoverReport;

void furi_hal_memory_handover_get(FuriHalMemoryHandoverReport* report);

#define FURI_HAL_MEMORY_HANDOVER_EVENT_MAX 16U

typedef struct {
    uint32_t uptime_s;
    FuriHalMemoryHandoverEventType type;
    char owner_name[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX];
} FuriHalMemoryHandoverEvent;

typedef struct {
    FuriHalMemoryHandoverEvent events[FURI_HAL_MEMORY_HANDOVER_EVENT_MAX];
    uint8_t head;
    uint8_t count;
} FuriHalMemoryHandoverHistory;

void furi_hal_memory_handover_history_snapshot(FuriHalMemoryHandoverHistory* history);

static inline size_t furi_hal_memory_handover_history_count(
    const FuriHalMemoryHandoverHistory* history) {
    return history ? history->count : 0U;
}

/* Fetch an event by newest-first index (0 = most recent event). */
static inline const FuriHalMemoryHandoverEvent* furi_hal_memory_handover_history_get(
    const FuriHalMemoryHandoverHistory* history,
    size_t index) {
    if(!history || index >= history->count) return NULL;
    const size_t slot =
        ((size_t)history->head + FURI_HAL_MEMORY_HANDOVER_EVENT_MAX - 1U - index) %
        FURI_HAL_MEMORY_HANDOVER_EVENT_MAX;
    return &history->events[slot];
}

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
    FuriHalPsramInternalReserve,
    FuriHalPsramInternalFailed,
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

/* true when this board routes NimBLE host buffers to PSRAM (T-Embed). The
 * controller core stays internal either way. */
static inline bool furi_hal_memory_ble_host_in_psram(void) {
#if defined(CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL)
    return BOARD_HAS_PSRAM != 0;
#else
    return false;
#endif
}

static inline void furi_hal_memory_ble_budget_get(FuriHalMemoryBleBudget* budget) {
    if(!budget) return;
    budget->min_free_internal = furi_hal_memory_ble_host_in_psram() ?
                                    FURI_HAL_MEMORY_BLE_CORE_MIN_FREE_INTERNAL_PSRAM :
                                    FURI_HAL_MEMORY_BLE_CORE_MIN_FREE_INTERNAL_SRAM;
    budget->min_largest_internal = FURI_HAL_MEMORY_BLE_CORE_MIN_LARGEST_INTERNAL;
}

static inline bool furi_hal_memory_ble_core_fits_values(
    size_t free_bytes,
    size_t largest_bytes) {
    FuriHalMemoryBleBudget budget;
    furi_hal_memory_ble_budget_get(&budget);
    return free_bytes >= budget.min_free_internal &&
           largest_bytes >= budget.min_largest_internal;
}

static inline bool furi_hal_memory_ble_core_fits(void) {
    return furi_hal_memory_ble_core_fits_values(
        furi_hal_memory_sram_free(), furi_hal_memory_sram_largest());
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
    case FuriHalPsramInternalReserve:
        return "internal RAM reserve kept free";
    case FuriHalPsramInternalFailed:
        return "internal RAM fallback failed";
    default:
        return "PSRAM unavailable";
    }
}

/* Allocate from internal SRAM without eating into the fixed DMA reserve.
 * Returns NULL when the request cannot fit above the reserve. */
static inline void* furi_hal_memory_alloc_internal(size_t bytes) {
    if(bytes == 0) return NULL;
#ifdef ESP_PLATFORM
    if(!furi_hal_memory_sram_has_room(bytes)) return NULL;
    return heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    return malloc(bytes);
#endif
}

/* Critical internal allocation (task TCB/stack, handover state, etc.) that is
 * allowed to draw on the fixed reserve. */
static inline void* furi_hal_memory_alloc_critical(size_t bytes) {
    if(bytes == 0) return NULL;
#ifdef ESP_PLATFORM
    return heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    return malloc(bytes);
#endif
}

/* DMA-capable internal allocation; may consume the reserve. */
static inline void* furi_hal_memory_alloc_dma(size_t bytes) {
    if(bytes == 0) return NULL;
#ifdef ESP_PLATFORM
    void* p = heap_caps_malloc(bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if(!p) p = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p;
#else
    return malloc(bytes);
#endif
}

/* Allocate `psram_bytes` from PSRAM when the gate is open. Otherwise use
 * `internal_bytes` (normally the smaller fallback) in internal RAM without
 * consuming the fixed DMA reserve. `used_psram` and `actual_bytes` tell the
 * caller how to size/free its structure. */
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

    if(!furi_hal_memory_sram_has_room(internal_bytes)) {
        if(status_out) *status_out = FuriHalPsramInternalReserve;
        return NULL;
    }
    void* p = furi_hal_memory_alloc_internal(internal_bytes);
    if(p) {
        if(actual_bytes) *actual_bytes = internal_bytes;
    } else if(status_out) {
        *status_out = FuriHalPsramInternalFailed;
    }
    return p;
}

static inline void* furi_hal_psram_alloc_prefer(size_t bytes, bool* used_psram) {
    size_t actual = 0;
    return furi_hal_psram_alloc_gate(bytes, bytes, used_psram, &actual, NULL);
}

/* Aligned PSRAM-preferred allocation for memory with alignment requirements
 * (ELF sections, DMA-aligned buffers): PSRAM when available, otherwise
 * internal SRAM with the caller's required capabilities (e.g.
 * MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT for data, MALLOC_CAP_EXEC |
 * MALLOC_CAP_8BIT for executable code on no-PSRAM boards). The internal
 * fallback preserves the fixed DMA reserve. */
static inline void* furi_hal_psram_aligned_alloc_gate(
    size_t bytes,
    size_t alignment,
    uint32_t internal_caps,
    bool* used_psram,
    FuriHalPsramStatus* status_out) {
    if(used_psram) *used_psram = false;
    if(bytes == 0) {
        if(status_out) *status_out = FuriHalPsramExhausted;
        return NULL;
    }
    if(alignment == 0) alignment = 1;

    FuriHalPsramStatus status = furi_hal_psram_gate(bytes, NULL, NULL);
    if(status_out) *status_out = status;

    if(status == FuriHalPsramAvailable) {
#ifdef ESP_PLATFORM
        void* p = heap_caps_aligned_alloc(
            alignment, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
        void* p = NULL;
#endif
        if(p) {
            if(used_psram) *used_psram = true;
            return p;
        }
        status = FuriHalPsramExhausted;
        if(status_out) *status_out = status;
    }

    if(!furi_hal_memory_sram_has_room(bytes)) {
        if(status_out) *status_out = FuriHalPsramInternalReserve;
        return NULL;
    }
#ifdef ESP_PLATFORM
    const uint32_t caps = (internal_caps ? internal_caps : MALLOC_CAP_INTERNAL) |
                          MALLOC_CAP_8BIT;
    if(heap_caps_get_free_size(caps) < bytes ||
       heap_caps_get_largest_free_block(caps) < bytes) {
        if(status_out) *status_out = FuriHalPsramInternalFailed;
        return NULL;
    }
    return heap_caps_aligned_alloc(alignment, bytes, caps);
#else
    (void)internal_caps;
    return NULL;
#endif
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

    if(!furi_hal_memory_sram_has_room(internal_bytes)) {
        if(status_out) *status_out = FuriHalPsramInternalReserve;
        return NULL;
    }
#ifdef ESP_PLATFORM
    void* p = heap_caps_calloc(internal_count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    void* p = calloc(internal_count, size);
#endif
    if(p) {
        if(actual_bytes) *actual_bytes = internal_bytes;
    } else if(status_out) {
        *status_out = FuriHalPsramInternalFailed;
    }
    return p;
}

static inline void* furi_hal_psram_calloc_prefer(
    size_t count,
    size_t size,
    bool* used_psram) {
    return furi_hal_psram_calloc_gate(count, size, count, used_psram, NULL, NULL);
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

/* ---- Launch footprint gate ---------------------------------------------
 *
 * Apps and services with a known runtime footprint (WiFi/BLE core, streaming
 * decoders, Doom/Wolf3D zones, MicroPython, Hotspot Arcade) check it here
 * before allocating big buffers. The gate compares internal SRAM free above
 * the fixed DMA reserve and, on PSRAM boards, the PSRAM pool when the
 * footprint asks for it. Refusals are logged with the actual and required
 * values so thresholds can be re-tuned from the log, and the same snapshot
 * formats the on-screen "Not enough RAM" dialog. */
typedef struct {
    const char* name; /* short consumer name for the log */
    size_t sram_bytes; /* internal SRAM required above the DMA reserve */
    size_t sram_largest; /* largest internal SRAM block required */
    size_t psram_bytes; /* PSRAM free required (PSRAM boards only, 0 = none) */
    size_t psram_largest; /* largest PSRAM block required (PSRAM boards only) */
} FuriHalMemoryFootprint;

typedef enum {
    FuriHalMemoryFootprintOk = 0,
    FuriHalMemoryFootprintSramFree,
    FuriHalMemoryFootprintSramFragmented,
    FuriHalMemoryFootprintPsramFree,
    FuriHalMemoryFootprintPsramFragmented,
} FuriHalMemoryFootprintStatus;

typedef struct {
    bool ok;
    FuriHalMemoryFootprintStatus status;
    bool psram_present;
    size_t sram_free; /* actual internal SRAM free above the DMA reserve */
    size_t sram_largest; /* actual largest internal SRAM block */
    size_t sram_required;
    size_t sram_largest_required;
    size_t psram_free;
    size_t psram_largest;
    size_t psram_required;
    size_t psram_largest_required;
} FuriHalMemoryFootprintResult;

bool furi_hal_memory_footprint_check(
    const FuriHalMemoryFootprint* footprint,
    FuriHalMemoryFootprintResult* result);
const char* furi_hal_memory_footprint_status_text(FuriHalMemoryFootprintStatus status);
/* Status recorded by the most recent furi_hal_memory_footprint_check() call. */
FuriHalMemoryFootprintStatus furi_hal_memory_footprint_last_status(void);
/* Result snapshot recorded by the most recent furi_hal_memory_footprint_check() call. */
void furi_hal_memory_footprint_last_result(FuriHalMemoryFootprintResult* result);
size_t furi_hal_memory_footprint_format_refusal(
    const FuriHalMemoryFootprintResult* result,
    char* out,
    size_t out_size);

/* ---- Memory report ------------------------------------------------------
 *
 * Boot + on-demand snapshot: free SRAM, largest SRAM block and free PSRAM.
 * The boot snapshot is logged from furi_hal_memory_init(); the same values
 * are available to the Power/About info screens through these functions. */
void furi_hal_memory_get_report(FuriHalMemoryReport* report);
void furi_hal_memory_report_log(const char* context);
size_t furi_hal_memory_report_format(
    const FuriHalMemoryReport* report,
    char* out,
    size_t out_size);

#ifdef __cplusplus
}
#endif
