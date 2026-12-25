#include "furi_hal_memory.h"
#include <furi.h>
#include <stdio.h>

#if defined(ESP_PLATFORM)
#include <sdkconfig.h>
#endif

#define TAG "FuriHalMemory"

/* WiFi and BLE radio sessions are serialized by the single radio owner, and
 * both need plain malloc() to prefer internal SRAM for their session lifetime.
 * A plain refcount is enough to keep the default-allocation policy balanced. */
#ifdef ESP_PLATFORM
static int s_radio_core_refs = 0;
static int s_radio_core_wifi_refs = 0;
static int s_radio_core_ble_refs = 0;

static void memory_radio_core_heap_enter(void) {
    if(!furi_hal_psram_available()) return;
    if(s_radio_core_refs++ == 0) {
        size_t limit = furi_hal_memory_sram_budget();
        if(limit < FURI_HAL_MEMORY_WIFI_CORE_MIN_FREE_INTERNAL) {
            limit = FURI_HAL_MEMORY_WIFI_CORE_MIN_FREE_INTERNAL;
        }
        heap_caps_malloc_extmem_enable(limit);
    }
}

static void memory_radio_core_heap_leave(void) {
    if(!furi_hal_psram_available()) return;
    if(s_radio_core_refs <= 0) return;
    if(--s_radio_core_refs == 0) {
        size_t restore = 0;
#if defined(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL)
        restore = CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL;
#endif
        heap_caps_malloc_extmem_enable(restore);
    }
}
#endif

void furi_hal_memory_wifi_core_enter(void) {
#ifdef ESP_PLATFORM
    s_radio_core_wifi_refs++;
    memory_radio_core_heap_enter();
#endif
}

void furi_hal_memory_wifi_core_leave(void) {
#ifdef ESP_PLATFORM
    if(s_radio_core_wifi_refs > 0) s_radio_core_wifi_refs--;
    memory_radio_core_heap_leave();
#endif
}

void furi_hal_memory_ble_core_enter(void) {
#ifdef ESP_PLATFORM
    s_radio_core_ble_refs++;
    memory_radio_core_heap_enter();
#endif
}

void furi_hal_memory_ble_core_leave(void) {
#ifdef ESP_PLATFORM
    if(s_radio_core_ble_refs > 0) s_radio_core_ble_refs--;
    memory_radio_core_heap_leave();
#endif
}

void furi_hal_memory_radio_core_get(FuriHalMemoryRadioCoreReport* report) {
    if(!report) return;
    memset(report, 0, sizeof(*report));
#ifdef ESP_PLATFORM
    report->wifi_core_active = s_radio_core_wifi_refs > 0;
    report->ble_core_active = s_radio_core_ble_refs > 0;
    report->pins_internal_sram = furi_hal_psram_available() && s_radio_core_refs > 0;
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
}

void furi_hal_memory_report_log(const char* context) {
    FuriHalMemoryReport report;
    furi_hal_memory_get_report(&report);

    FURI_LOG_I(
        TAG,
        "%s: SRAM free=%u B (%u KB) largest=%u B (%u KB); "
        "PSRAM free=%u B (%u KB)%s; reserve=%u KB (%s)",
        context ? context : "memory report",
        (unsigned)report.sram_free,
        (unsigned)(report.sram_free / 1024),
        (unsigned)report.sram_largest,
        (unsigned)(report.sram_largest / 1024),
        (unsigned)report.psram_free,
        (unsigned)(report.psram_free / 1024),
        report.psram_present ? "" : " [none]",
        (unsigned)(report.dma_reserve / 1024),
        report.reserve_ok ? "ok" : "low");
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

    size_t pos = 0;
    pos = memory_report_append(out, out_size, pos, sram_free, true);
    pos = memory_report_append(out, out_size, pos, sram_max, true);
    pos = memory_report_append(out, out_size, pos, psram, false);
    return pos;
}
