#include "furi_hal_memory.h"
#include <furi.h>
#include <stdio.h>

#if defined(ESP_PLATFORM)
#include <sdkconfig.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#define TAG "FuriHalMemory"

/* Last footprint-gate result, surfaced by the Radio Status screen. */
static volatile FuriHalMemoryFootprintStatus s_last_footprint_status =
    FuriHalMemoryFootprintOk;
static FuriHalMemoryFootprintResult s_last_footprint_result;

/* Handover event counters surfaced on the Power > Memory Info graph. */
static FuriHalMemoryHandoverReport s_handover_report = {.last_owner_name = "off"};
static FuriHalMemoryHandoverHistory s_handover_history;

/* Provided by furi_hal_power.c; local declaration keeps memory-core host
 * builds independent of the full power HAL header tree. */
extern uint32_t furi_hal_power_get_uptime_sec(void);

static void handover_copy_owner(char* dst, const char* src) {
    if(!dst) return;
    if(!src || !src[0]) src = "off";
    strncpy(dst, src, FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX - 1U);
    dst[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX - 1U] = '\0';
}

#ifdef ESP_PLATFORM
static portMUX_TYPE s_handover_mux = portMUX_INITIALIZER_UNLOCKED;
#endif

static void handover_record_event(FuriHalMemoryHandoverEventType type, const char* owner_name) {
    const uint32_t uptime_s = furi_hal_power_get_uptime_sec();
#ifdef ESP_PLATFORM
    taskENTER_CRITICAL(&s_handover_mux);
#endif
    if(type == FuriHalMemoryHandoverOwnerChanged) {
        s_handover_report.owner_changes++;
    } else {
        s_handover_report.gate_refusals++;
    }
    s_handover_report.last_event_type = type;
    handover_copy_owner(s_handover_report.last_owner_name, owner_name);
    const size_t slot = s_handover_history.head;
    s_handover_history.events[slot].uptime_s = uptime_s;
    s_handover_history.events[slot].type = type;
    handover_copy_owner(s_handover_history.events[slot].owner_name, owner_name);
    s_handover_history.head =
        (uint8_t)((slot + 1U) % FURI_HAL_MEMORY_HANDOVER_EVENT_MAX);
    if(s_handover_history.count < FURI_HAL_MEMORY_HANDOVER_EVENT_MAX) {
        s_handover_history.count++;
    }
#ifdef ESP_PLATFORM
    taskEXIT_CRITICAL(&s_handover_mux);
#endif
}

/* WiFi and BLE radio sessions are serialized by the single radio owner, and
 * both need plain malloc() to prefer internal SRAM for their session lifetime.
 * The mode is tracked with explicit per-session leases rather than raw
 * enter/leave counts: each lease has a token, so a wedged/abandoned session can
 * be released from a timeout path and a late leave cannot unbalance a newer
 * session. */
#ifdef ESP_PLATFORM
#define FURI_HAL_MEMORY_RADIO_MAX_SESSIONS 16U

typedef struct {
    FuriHalMemoryRadioSession session;
    FuriHalMemoryRadioOwner owner;
    const char* owner_name;
    uint32_t sequence;
} FuriHalMemoryRadioLease;

typedef struct {
    bool heap_latch_recovered;
    bool heap_mode_reapplied;
} RadioCoreSyncEvents;

static portMUX_TYPE s_radio_core_mux = portMUX_INITIALIZER_UNLOCKED;
static FuriHalMemoryRadioLease s_radio_core_leases[FURI_HAL_MEMORY_RADIO_MAX_SESSIONS];
static uint32_t s_radio_core_lease_next = 1U;
static uint32_t s_radio_core_sequence_next = 1U;
static uint32_t s_radio_core_recovered = 0U;
static bool s_radio_core_heap_pinned = false;
/* Effective owner tracked to detect shared-radio owner transitions. */
static FuriHalMemoryRadioOwner s_handover_owner = FuriHalMemoryRadioOwnerNone;
static char s_handover_owner_name[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX] = "off";
static uint32_t s_handover_refcount = 0U;

static const char* radio_core_owner_default_name(FuriHalMemoryRadioOwner owner) {
    switch(owner) {
    case FuriHalMemoryRadioOwnerWifi:
        return "WiFi";
    case FuriHalMemoryRadioOwnerBle:
        return "BLE";
    default:
        return "radio";
    }
}

static void radio_core_copy_name(
    char* dst,
    const char* src,
    FuriHalMemoryRadioOwner owner) {
    if(!dst) return;
    if(!src || !src[0]) src = radio_core_owner_default_name(owner);
    strncpy(dst, src, FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX - 1U);
    dst[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX - 1U] = '\0';
}

static uint32_t radio_core_count_locked(void) {
    uint32_t count = 0;
    for(size_t i = 0; i < FURI_HAL_MEMORY_RADIO_MAX_SESSIONS; i++) {
        if(s_radio_core_leases[i].session != FURI_HAL_MEMORY_RADIO_SESSION_NONE) count++;
    }
    return count;
}

static void radio_core_heap_enable_locked(void) {
    /* Leave default malloc on the idle PSRAM policy. Pinning the threshold to
     * the 96 KB T-Embed SRAM budget forced almost every allocation into
     * internal RAM for the whole radio session. Wi-Fi/lwIP/controller paths
     * that must stay internal already use explicit heap_caps. Cardputer has
     * no PSRAM, so this call is a no-op there either way. */
    size_t restore = 0;
#if defined(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL)
    restore = CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL;
#endif
    heap_caps_malloc_extmem_enable(restore);
    s_radio_core_heap_pinned = true;
}

static void radio_core_heap_restore_locked(void) {
    size_t restore = 0;
#if defined(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL)
    restore = CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL;
#endif
    heap_caps_malloc_extmem_enable(restore);
    s_radio_core_heap_pinned = false;
}

/* Keep the heap policy in sync with the active lease table and heal a stale
 * latch if the refcount and the allocation mode ever disagree. A normal final
 * release restores the heap policy as part of that release, not as stale
 * recovery; `stale_latch_check` is false when the caller just removed the last
 * lease itself. */
static void radio_core_sync_locked(
    bool psram_present,
    bool stale_latch_check,
    RadioCoreSyncEvents* events) {
    const uint32_t active = radio_core_count_locked();
    if(!psram_present) {
        s_radio_core_heap_pinned = false;
        return;
    }
    if(active == 0 && s_radio_core_heap_pinned) {
        radio_core_heap_restore_locked();
        if(stale_latch_check) {
            s_radio_core_recovered++;
            if(events) events->heap_latch_recovered = true;
        }
    } else if(active > 0 && !s_radio_core_heap_pinned) {
        radio_core_heap_enable_locked();
        if(events) events->heap_mode_reapplied = true;
    }
}

static FuriHalMemoryRadioLease* radio_core_find_slot_locked(FuriHalMemoryRadioSession session) {
    if(session == FURI_HAL_MEMORY_RADIO_SESSION_NONE) return NULL;
    for(size_t i = 0; i < FURI_HAL_MEMORY_RADIO_MAX_SESSIONS; i++) {
        if(s_radio_core_leases[i].session == session) return &s_radio_core_leases[i];
    }
    return NULL;
}

static void radio_core_clear_slot_locked(FuriHalMemoryRadioLease* slot) {
    if(!slot) return;
    memset(slot, 0, sizeof(*slot));
}

static bool radio_core_track_owner_locked(
    char* changed_name,
    size_t changed_name_size) {
    const FuriHalMemoryRadioLease* oldest = NULL;
    uint32_t total = 0;
    for(size_t i = 0; i < FURI_HAL_MEMORY_RADIO_MAX_SESSIONS; i++) {
        const FuriHalMemoryRadioLease* slot = &s_radio_core_leases[i];
        if(slot->session == FURI_HAL_MEMORY_RADIO_SESSION_NONE) continue;
        total++;
        if(!oldest || slot->sequence < oldest->sequence) oldest = slot;
    }
    const FuriHalMemoryRadioOwner owner =
        oldest ? oldest->owner : FuriHalMemoryRadioOwnerNone;
    char name[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX] = {0};
    if(oldest) {
        radio_core_copy_name(name, oldest->owner_name, oldest->owner);
    } else {
        snprintf(name, sizeof(name), "%s", "off");
    }
    const bool changed = ((s_handover_refcount > 0U) != (total > 0U)) ||
                         (s_handover_owner != owner) ||
                         (strcmp(s_handover_owner_name, name) != 0);
    s_handover_owner = owner;
    s_handover_refcount = total;
    strncpy(s_handover_owner_name, name, sizeof(s_handover_owner_name) - 1U);
    s_handover_owner_name[sizeof(s_handover_owner_name) - 1U] = '\0';
    if(changed && changed_name && changed_name_size > 0U) {
        strncpy(changed_name, name, changed_name_size - 1U);
        changed_name[changed_name_size - 1U] = '\0';
    }
    return changed;
}

static bool radio_core_release_one(
    FuriHalMemoryRadioSession session,
    const char* reason,
    bool recovered) {
    if(session == FURI_HAL_MEMORY_RADIO_SESSION_NONE) return false;

    const bool psram_present = furi_hal_psram_available();
    RadioCoreSyncEvents events = {0};
    FuriHalMemoryRadioLease removed = {0};
    bool found = false;
    bool owner_changed = false;
    char changed_owner[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX] = {0};
    uint32_t remaining = 0;

    taskENTER_CRITICAL(&s_radio_core_mux);
    FuriHalMemoryRadioLease* slot = radio_core_find_slot_locked(session);
    if(slot) {
        removed = *slot;
        radio_core_clear_slot_locked(slot);
        found = true;
        if(recovered) s_radio_core_recovered++;
    }
    radio_core_sync_locked(psram_present, !found, &events);
    remaining = radio_core_count_locked();
    owner_changed = radio_core_track_owner_locked(changed_owner, sizeof(changed_owner));
    taskEXIT_CRITICAL(&s_radio_core_mux);

    if(owner_changed) {
        handover_record_event(FuriHalMemoryHandoverOwnerChanged, changed_owner);
    }

    if(events.heap_latch_recovered) {
        FURI_LOG_W(TAG, "radio core: restored stale heap latch after session release");
    }
    if(found && recovered) {
        FURI_LOG_W(
            TAG,
            "radio core: recovered stale session '%s' [%s] id=%u (%s), remaining=%u",
            removed.owner_name ? removed.owner_name : "?",
            radio_core_owner_default_name(removed.owner),
            (unsigned)session,
            (reason && reason[0]) ? reason : "stale session",
            (unsigned)remaining);
    }
    return found;
}
#endif

FuriHalMemoryRadioSession furi_hal_memory_radio_core_enter(
    FuriHalMemoryRadioOwner owner,
    const char* owner_name) {
#ifdef ESP_PLATFORM
    const bool psram_present = furi_hal_psram_available();
    RadioCoreSyncEvents events = {0};
    FuriHalMemoryRadioLease* slot = NULL;
    FuriHalMemoryRadioSession session = FURI_HAL_MEMORY_RADIO_SESSION_NONE;
    bool owner_changed = false;
    char changed_owner[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX] = {0};

    taskENTER_CRITICAL(&s_radio_core_mux);
    radio_core_sync_locked(psram_present, true, &events);
    for(size_t i = 0; i < FURI_HAL_MEMORY_RADIO_MAX_SESSIONS; i++) {
        if(s_radio_core_leases[i].session == FURI_HAL_MEMORY_RADIO_SESSION_NONE) {
            slot = &s_radio_core_leases[i];
            break;
        }
    }
    if(slot) {
        session = s_radio_core_lease_next++;
        if(session == FURI_HAL_MEMORY_RADIO_SESSION_NONE) {
            session = s_radio_core_lease_next++;
        }
        uint32_t seq = s_radio_core_sequence_next++;
        if(seq == 0) seq = s_radio_core_sequence_next++;
        slot->session = session;
        slot->owner = owner;
        slot->sequence = seq;
        slot->owner_name = (owner_name && owner_name[0]) ? owner_name :
                                                          radio_core_owner_default_name(owner);
        if(psram_present && !s_radio_core_heap_pinned) {
            radio_core_heap_enable_locked();
        }
    }
    owner_changed = radio_core_track_owner_locked(changed_owner, sizeof(changed_owner));
    taskEXIT_CRITICAL(&s_radio_core_mux);

    if(owner_changed) {
        handover_record_event(FuriHalMemoryHandoverOwnerChanged, changed_owner);
    }
    if(events.heap_latch_recovered) {
        FURI_LOG_W(TAG, "radio core: restored stale heap latch (no active sessions)");
    }
    if(!slot) {
        FURI_LOG_E(
            TAG,
            "radio core: session table full; '%s' not tracked",
            owner_name ? owner_name : radio_core_owner_default_name(owner));
    }
    return session;
#else
    (void)owner;
    (void)owner_name;
    return FURI_HAL_MEMORY_RADIO_SESSION_NONE;
#endif
}

void furi_hal_memory_radio_core_leave(FuriHalMemoryRadioSession session) {
#ifdef ESP_PLATFORM
    (void)radio_core_release_one(session, NULL, false);
#else
    (void)session;
#endif
}

bool furi_hal_memory_radio_core_recover(
    FuriHalMemoryRadioSession session,
    const char* reason) {
#ifdef ESP_PLATFORM
    return radio_core_release_one(session, reason, true);
#else
    (void)session;
    (void)reason;
    return false;
#endif
}

uint32_t furi_hal_memory_radio_core_recover_stale(
    FuriHalMemoryRadioOwner owner,
    const char* owner_name,
    const char* reason) {
#ifdef ESP_PLATFORM
    const bool psram_present = furi_hal_psram_available();
    RadioCoreSyncEvents events = {0};
    uint32_t removed_count = 0;
    uint32_t remaining = 0;
    bool owner_changed = false;
    char changed_owner[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX] = {0};
    char matched_owner[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX] = {0};
    FuriHalMemoryRadioOwner matched_kind = FuriHalMemoryRadioOwnerNone;

    taskENTER_CRITICAL(&s_radio_core_mux);
    for(size_t i = 0; i < FURI_HAL_MEMORY_RADIO_MAX_SESSIONS; i++) {
        FuriHalMemoryRadioLease* slot = &s_radio_core_leases[i];
        if(slot->session == FURI_HAL_MEMORY_RADIO_SESSION_NONE) continue;
        if(owner != FuriHalMemoryRadioOwnerNone && slot->owner != owner) continue;
        if(owner_name && owner_name[0] &&
           (!slot->owner_name || strcmp(slot->owner_name, owner_name) != 0)) {
            continue;
        }
        if(removed_count == 0) {
            if(slot->owner_name) {
                strncpy(matched_owner, slot->owner_name, sizeof(matched_owner) - 1U);
                matched_owner[sizeof(matched_owner) - 1U] = '\0';
            }
            matched_kind = slot->owner;
        }
        radio_core_clear_slot_locked(slot);
        removed_count++;
    }
    if(removed_count) s_radio_core_recovered += removed_count;
    radio_core_sync_locked(psram_present, removed_count == 0, &events);
    remaining = radio_core_count_locked();
    owner_changed = radio_core_track_owner_locked(changed_owner, sizeof(changed_owner));
    taskEXIT_CRITICAL(&s_radio_core_mux);

    if(owner_changed) {
        handover_record_event(FuriHalMemoryHandoverOwnerChanged, changed_owner);
    }
    if(events.heap_latch_recovered) {
        FURI_LOG_W(TAG, "radio core: restored stale heap latch after stale recovery");
    }
    if(removed_count) {
        FURI_LOG_W(
            TAG,
            "radio core: recovered %u stale session(s) '%s' [%s] (%s), remaining=%u",
            (unsigned)removed_count,
            matched_owner,
            radio_core_owner_default_name(matched_kind),
            (reason && reason[0]) ? reason : "stale session",
            (unsigned)remaining);
    }
    return removed_count;
#else
    (void)owner;
    (void)owner_name;
    (void)reason;
    return 0;
#endif
}

FuriHalMemoryRadioSession furi_hal_memory_wifi_core_enter(const char* owner_name) {
    return furi_hal_memory_radio_core_enter(FuriHalMemoryRadioOwnerWifi, owner_name);
}

void furi_hal_memory_wifi_core_leave(FuriHalMemoryRadioSession session) {
    furi_hal_memory_radio_core_leave(session);
}

FuriHalMemoryRadioSession furi_hal_memory_ble_core_enter(const char* owner_name) {
    return furi_hal_memory_radio_core_enter(FuriHalMemoryRadioOwnerBle, owner_name);
}

void furi_hal_memory_ble_core_leave(FuriHalMemoryRadioSession session) {
    furi_hal_memory_radio_core_leave(session);
}

void furi_hal_memory_radio_core_get(FuriHalMemoryRadioCoreReport* report) {
    if(!report) return;
    memset(report, 0, sizeof(*report));
#ifdef ESP_PLATFORM
    const bool psram_present = furi_hal_psram_available();
    RadioCoreSyncEvents events = {0};
    const FuriHalMemoryRadioLease* oldest = NULL;
    uint32_t total = 0;
    uint32_t wifi = 0;
    uint32_t ble = 0;
    FuriHalMemoryRadioOwner owner = FuriHalMemoryRadioOwnerNone;
    char owner_name[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX] = {0};
    uint32_t recovered = 0;
    bool pinned = false;

    taskENTER_CRITICAL(&s_radio_core_mux);
    radio_core_sync_locked(psram_present, true, &events);
    for(size_t i = 0; i < FURI_HAL_MEMORY_RADIO_MAX_SESSIONS; i++) {
        const FuriHalMemoryRadioLease* slot = &s_radio_core_leases[i];
        if(slot->session == FURI_HAL_MEMORY_RADIO_SESSION_NONE) continue;
        total++;
        if(slot->owner == FuriHalMemoryRadioOwnerWifi) wifi++;
        else if(slot->owner == FuriHalMemoryRadioOwnerBle) ble++;
        if(!oldest || slot->sequence < oldest->sequence) oldest = slot;
    }
    if(oldest) {
        owner = oldest->owner;
        radio_core_copy_name(owner_name, oldest->owner_name, oldest->owner);
    }
    pinned = psram_present && total > 0 && s_radio_core_heap_pinned;
    recovered = s_radio_core_recovered;
    taskEXIT_CRITICAL(&s_radio_core_mux);

    report->wifi_core_active = wifi > 0;
    report->ble_core_active = ble > 0;
    report->pins_internal_sram = pinned;
    report->owner = owner;
    memcpy(report->owner_name, owner_name, sizeof(report->owner_name));
    report->refcount = total;
    report->wifi_refcount = wifi;
    report->ble_refcount = ble;
    report->recovered_sessions = recovered;

    if(events.heap_latch_recovered) {
        FURI_LOG_W(TAG, "radio core: restored stale heap latch (memory report)");
    }
    if(events.heap_mode_reapplied) {
        FURI_LOG_W(
            TAG,
            "radio core: re-applied SRAM allocation mode for %u active session(s)",
            (unsigned)total);
    }
#endif
}

void furi_hal_memory_init(void) {
    FuriHalMemoryPolicy policy;
    furi_hal_memory_policy_get(&policy);

    FURI_LOG_I(
        TAG,
        "Memory policy: %s, PSRAM %u KB%s, SRAM budget %u KB, DMA reserve %u KB",
        policy.has_psram ? "PSRAM board" : "no PSRAM",
        (unsigned)(policy.psram_size_bytes / 1024),
        policy.psram_octal ? " (octal)" : "",
        (unsigned)(policy.sram_budget_bytes / 1024),
        (unsigned)(policy.dma_reserve_bytes / 1024));

    furi_hal_memory_report_log("boot");

    if(!furi_hal_memory_reserve_ok()) {
        FURI_LOG_W(
            TAG,
            "boot: SRAM below DMA reserve (%u KB free, need %u KB) - DMA/ISR allocs are at risk",
            (unsigned)(furi_hal_memory_sram_free() / 1024),
            (unsigned)(furi_hal_memory_dma_reserve() / 1024));
    }
}

void* furi_hal_memory_alloc(size_t size) {
    /* ESP32 has no separate pool; use internal SRAM above the DMA reserve. */
    return furi_hal_memory_alloc_internal(size);
}

size_t furi_hal_memory_get_free(void) {
    return furi_hal_memory_sram_free();
}

size_t furi_hal_memory_max_pool_block(void) {
    return furi_hal_memory_sram_largest();
}

void furi_hal_memory_get_report(FuriHalMemoryReport* report) {
    if(!report) return;
    memset(report, 0, sizeof(*report));

    report->sram_free = furi_hal_memory_sram_free();
    report->sram_largest = furi_hal_memory_sram_largest();
    report->sram_total = furi_hal_memory_sram_total();

    report->psram_total = furi_hal_psram_total();
    report->psram_present = report->psram_total > 0;
    if(report->psram_present) {
        report->psram_free = furi_hal_psram_free_size();
        report->psram_largest = furi_hal_psram_largest();
    }

    report->sram_budget = furi_hal_memory_sram_budget();
    report->dma_reserve = furi_hal_memory_dma_reserve();
    report->reserve_ok = report->sram_free >= report->dma_reserve;

    FuriHalMemoryRadioCoreReport radio;
    furi_hal_memory_radio_core_get(&radio);
    memcpy(report->radio_core_owner, radio.owner_name, sizeof(report->radio_core_owner));
    report->radio_core_owner[sizeof(report->radio_core_owner) - 1U] = '\0';
    report->radio_core_refcount = radio.refcount;
}

void furi_hal_memory_report_log(const char* context) {
    FuriHalMemoryReport report;
    furi_hal_memory_get_report(&report);

    FURI_LOG_I(
        TAG,
        "%s: SRAM free=%u B (%u KB) largest=%u B (%u KB); "
        "PSRAM free=%u B (%u KB)%s; reserve=%u KB (%s); radio=%s x%u",
        context ? context : "memory report",
        (unsigned)report.sram_free,
        (unsigned)(report.sram_free / 1024),
        (unsigned)report.sram_largest,
        (unsigned)(report.sram_largest / 1024),
        (unsigned)report.psram_free,
        (unsigned)(report.psram_free / 1024),
        report.psram_present ? "" : " [none]",
        (unsigned)(report.dma_reserve / 1024),
        report.reserve_ok ? "ok" : "low",
        report.radio_core_refcount ? report.radio_core_owner : "off",
        (unsigned)report.radio_core_refcount);
}

const char* furi_hal_memory_footprint_status_text(FuriHalMemoryFootprintStatus status) {
    switch(status) {
    case FuriHalMemoryFootprintOk:
        return "ok";
    case FuriHalMemoryFootprintSramFree:
        return "SRAM free low";
    case FuriHalMemoryFootprintSramFragmented:
        return "SRAM largest block too small";
    case FuriHalMemoryFootprintPsramFree:
        return "PSRAM free low";
    case FuriHalMemoryFootprintPsramFragmented:
        return "PSRAM largest block too small";
    default:
        return "unknown";
    }
}

bool furi_hal_memory_footprint_check(
    const FuriHalMemoryFootprint* footprint,
    FuriHalMemoryFootprintResult* result) {
    FuriHalMemoryFootprintResult local;
    if(!result) result = &local;
    memset(result, 0, sizeof(*result));

    if(!footprint) {
        result->status = FuriHalMemoryFootprintOk;
        result->ok = true;
        s_last_footprint_status = result->status;
        s_last_footprint_result = *result;
        return true;
    }

    const char* name = footprint->name ? footprint->name : "app";
    const size_t sram_raw = furi_hal_memory_sram_free();
    const size_t dma_reserve = furi_hal_memory_dma_reserve();
    result->sram_free = sram_raw > dma_reserve ? sram_raw - dma_reserve : 0;
    result->sram_largest = furi_hal_memory_sram_largest();
    result->sram_required = footprint->sram_bytes;
    result->sram_largest_required = footprint->sram_largest;

    result->psram_present = furi_hal_psram_available();
    if(result->psram_present) {
        result->psram_free = furi_hal_psram_free_size();
        result->psram_largest = furi_hal_psram_largest();
        result->psram_required = footprint->psram_bytes;
        result->psram_largest_required = footprint->psram_largest;
    }

    if(result->sram_required > result->sram_free) {
        result->status = FuriHalMemoryFootprintSramFree;
    } else if(result->sram_largest_required > result->sram_largest) {
        result->status = FuriHalMemoryFootprintSramFragmented;
    } else if(result->psram_present && result->psram_required > result->psram_free) {
        result->status = FuriHalMemoryFootprintPsramFree;
    } else if(result->psram_present && result->psram_largest_required > result->psram_largest) {
        result->status = FuriHalMemoryFootprintPsramFragmented;
    } else {
        result->status = FuriHalMemoryFootprintOk;
    }
    result->ok = result->status == FuriHalMemoryFootprintOk;
    s_last_footprint_status = result->status;
    s_last_footprint_result = *result;
    if(!result->ok) {
        FuriHalMemoryRadioCoreReport radio;
        furi_hal_memory_radio_core_get(&radio);
        char owner_name[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX] = {0};
        if(radio.refcount == 0) {
            handover_copy_owner(owner_name, "off");
        } else if(radio.owner_name[0]) {
            handover_copy_owner(owner_name, radio.owner_name);
        } else if(radio.owner == FuriHalMemoryRadioOwnerWifi) {
            handover_copy_owner(owner_name, "WiFi");
        } else if(radio.owner == FuriHalMemoryRadioOwnerBle) {
            handover_copy_owner(owner_name, "BLE");
        } else {
            handover_copy_owner(owner_name, "?");
        }
        handover_record_event(FuriHalMemoryHandoverGateRefused, owner_name);
    }

    if(result->ok) {
        if(result->psram_present) {
            FURI_LOG_I(
                TAG,
                "%s: RAM gate ok: SRAM %u B free above %u B reserve, largest %u B "
                "(need >= %u / %u B); PSRAM %u B free, largest %u B (need >= %u / %u B)",
                name,
                (unsigned)result->sram_free,
                (unsigned)dma_reserve,
                (unsigned)result->sram_largest,
                (unsigned)result->sram_required,
                (unsigned)result->sram_largest_required,
                (unsigned)result->psram_free,
                (unsigned)result->psram_largest,
                (unsigned)result->psram_required,
                (unsigned)result->psram_largest_required);
        } else {
            FURI_LOG_I(
                TAG,
                "%s: RAM gate ok: SRAM %u B free above %u B reserve, largest %u B "
                "(need >= %u / %u B); PSRAM none",
                name,
                (unsigned)result->sram_free,
                (unsigned)dma_reserve,
                (unsigned)result->sram_largest,
                (unsigned)result->sram_required,
                (unsigned)result->sram_largest_required);
        }
    } else {
        const char* reason = furi_hal_memory_footprint_status_text(result->status);
        if(result->psram_present) {
            FURI_LOG_W(
                TAG,
                "%s: RAM gate refused (%s): SRAM %u B free above %u B reserve, "
                "largest %u B (need >= %u / %u B); PSRAM %u B free, largest %u B "
                "(need >= %u / %u B)",
                name,
                reason,
                (unsigned)result->sram_free,
                (unsigned)dma_reserve,
                (unsigned)result->sram_largest,
                (unsigned)result->sram_required,
                (unsigned)result->sram_largest_required,
                (unsigned)result->psram_free,
                (unsigned)result->psram_largest,
                (unsigned)result->psram_required,
                (unsigned)result->psram_largest_required);
        } else {
            FURI_LOG_W(
                TAG,
                "%s: RAM gate refused (%s): SRAM %u B free above %u B reserve, "
                "largest %u B (need >= %u / %u B); PSRAM none",
                name,
                reason,
                (unsigned)result->sram_free,
                (unsigned)dma_reserve,
                (unsigned)result->sram_largest,
                (unsigned)result->sram_required,
                (unsigned)result->sram_largest_required);
        }
    }
    return result->ok;
}

FuriHalMemoryFootprintStatus furi_hal_memory_footprint_last_status(void) {
    return s_last_footprint_status;
}

void furi_hal_memory_handover_get(FuriHalMemoryHandoverReport* report) {
    if(!report) return;
#ifdef ESP_PLATFORM
    taskENTER_CRITICAL(&s_handover_mux);
#endif
    *report = s_handover_report;
#ifdef ESP_PLATFORM
    taskEXIT_CRITICAL(&s_handover_mux);
#endif
}

void furi_hal_memory_handover_history_snapshot(FuriHalMemoryHandoverHistory* history) {
    if(!history) return;
#ifdef ESP_PLATFORM
    taskENTER_CRITICAL(&s_handover_mux);
#endif
    *history = s_handover_history;
#ifdef ESP_PLATFORM
    taskEXIT_CRITICAL(&s_handover_mux);
#endif
}

void furi_hal_memory_footprint_last_result(FuriHalMemoryFootprintResult* result) {
    if(!result) return;
    *result = s_last_footprint_result;
}

size_t furi_hal_memory_footprint_format_refusal(
    const FuriHalMemoryFootprintResult* result,
    char* out,
    size_t out_size) {
    if(!result || !out || out_size == 0) return 0;

    const bool show_psram = result->psram_present &&
                            (result->psram_required > 0 ||
                             result->psram_largest_required > 0);
    int written;
    if(show_psram) {
        written = snprintf(
            out,
            out_size,
            "Not enough RAM (KB)\nSRAM %u/%u need %u/%u\nPSRAM %u/%u need %u/%u",
            (unsigned)(result->sram_free / 1024),
            (unsigned)(result->sram_largest / 1024),
            (unsigned)(result->sram_required / 1024),
            (unsigned)(result->sram_largest_required / 1024),
            (unsigned)(result->psram_free / 1024),
            (unsigned)(result->psram_largest / 1024),
            (unsigned)(result->psram_required / 1024),
            (unsigned)(result->psram_largest_required / 1024));
    } else {
        written = snprintf(
            out,
            out_size,
            "Not enough RAM\nSRAM %u/%u KB free/max\nneed %u/%u KB",
            (unsigned)(result->sram_free / 1024),
            (unsigned)(result->sram_largest / 1024),
            (unsigned)(result->sram_required / 1024),
            (unsigned)(result->sram_largest_required / 1024));
    }
    if(written < 0) {
        out[0] = '\0';
        return 0;
    }
    return (size_t)written < out_size ? (size_t)written : out_size - 1;
}

static size_t memory_report_append(
    char* out,
    size_t out_size,
    size_t pos,
    const char* text,
    bool newline) {
    if(!out || out_size == 0 || pos >= out_size - 1) return pos;
    const size_t len = strlen(text);
    const size_t avail = out_size - pos - 1;
    const size_t copy = len < avail ? len : avail;
    memcpy(out + pos, text, copy);
    pos += copy;
    if(newline && pos < out_size - 1) out[pos++] = '\n';
    out[pos] = '\0';
    return pos;
}

size_t furi_hal_memory_report_format(
    const FuriHalMemoryReport* report,
    char* out,
    size_t out_size) {
    if(!report || !out || out_size == 0) return 0;

    char sram_free[32];
    char sram_max[32];
    char psram[32];
    char radio[64];

    snprintf(
        sram_free,
        sizeof(sram_free),
        "SRAM free: %u KB",
        (unsigned)(report->sram_free / 1024));
    snprintf(
        sram_max,
        sizeof(sram_max),
        "SRAM max: %u KB",
        (unsigned)(report->sram_largest / 1024));
    if(report->psram_present) {
        snprintf(
            psram,
            sizeof(psram),
            "PSRAM free: %u KB",
            (unsigned)(report->psram_free / 1024));
    } else {
        snprintf(psram, sizeof(psram), "PSRAM: none");
    }
    if(report->radio_core_refcount > 0) {
        snprintf(
            radio,
            sizeof(radio),
            "Radio: %.15s x%u",
            report->radio_core_owner[0] ? report->radio_core_owner : "?",
            (unsigned)report->radio_core_refcount);
    } else {
        snprintf(radio, sizeof(radio), "Radio: off");
    }

    size_t pos = 0;
    pos = memory_report_append(out, out_size, pos, sram_free, true);
    pos = memory_report_append(out, out_size, pos, sram_max, true);
    pos = memory_report_append(out, out_size, pos, psram, true);
    pos = memory_report_append(out, out_size, pos, radio, false);
    return pos;
}
