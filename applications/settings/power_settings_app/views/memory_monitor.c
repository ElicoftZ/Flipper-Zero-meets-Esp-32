#include "memory_monitor.h"

#include <furi.h>
#include <gui/elements.h>
#include <furi_hal_memory.h>
#include <storage/storage.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define TAG "MemoryMonitor"
#define MEMORY_MONITOR_MAX_TASKS       48U
#define MEMORY_MONITOR_VISIBLE_TASKS   5U
#define MEMORY_MONITOR_TASK_NAME_LEN   18U
#define MEMORY_MONITOR_FIRST_ROW_Y     17
#define MEMORY_MONITOR_ROW_HEIGHT      8
#define MEMORY_MONITOR_HISTORY_LEN     60U
#define MEMORY_MONITOR_GRAPH_X_LEFT    6
#define MEMORY_MONITOR_GRAPH_X_RIGHT   122
#define MEMORY_MONITOR_GRAPH_Y_TOP     18
#define MEMORY_MONITOR_GRAPH_Y_BOTTOM  50
#define MEMORY_MONITOR_GRAPH_WIDTH \
    (MEMORY_MONITOR_GRAPH_X_RIGHT - MEMORY_MONITOR_GRAPH_X_LEFT)
#define MEMORY_MONITOR_GRAPH_HEIGHT \
    (MEMORY_MONITOR_GRAPH_Y_BOTTOM - MEMORY_MONITOR_GRAPH_Y_TOP)
#define MEMORY_MONITOR_SNAPSHOT_PATH   "/ext/memory_report.txt"
#define MEMORY_MONITOR_GRAPH_PATH      "/ext/memory_graph.txt"
#define MEMORY_MONITOR_SAVE_STATUS_MS  2000U
#define MEMORY_MONITOR_EVENT_OWNER     0x01U
#define MEMORY_MONITOR_EVENT_GATE      0x02U

typedef enum {
    MemoryMonitorPageHeap = 0,
    MemoryMonitorPageTasks,
    MemoryMonitorPageGraph,
    MemoryMonitorPageCount,
} MemoryMonitorPage;

typedef enum {
    MemoryMonitorSaveStatusNone = 0,
    MemoryMonitorSaveStatusSaved,
    MemoryMonitorSaveStatusFailed,
} MemoryMonitorSaveStatus;

typedef struct {
    uint8_t page;
    uint8_t scroll;
    uint8_t history_head;
    uint8_t history_count;
    uint8_t save_status;
    uint16_t task_count;
    uint32_t task_total;
    uint32_t save_status_until;
    uint32_t seen_owner_changes;
    uint32_t seen_gate_refusals;
    FuriHalMemoryHandoverEventType last_event_type;
    char last_event_owner[FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX];
    char task_names[MEMORY_MONITOR_MAX_TASKS][MEMORY_MONITOR_TASK_NAME_LEN];
    uint32_t task_stack_free[MEMORY_MONITOR_MAX_TASKS];
    uint16_t history_sram_free[MEMORY_MONITOR_HISTORY_LEN];
    uint16_t history_sram_largest[MEMORY_MONITOR_HISTORY_LEN];
    uint16_t history_psram_free[MEMORY_MONITOR_HISTORY_LEN];
    uint8_t history_event[MEMORY_MONITOR_HISTORY_LEN];
    char history_event_owner[MEMORY_MONITOR_HISTORY_LEN][FURI_HAL_MEMORY_RADIO_OWNER_NAME_MAX];
    FuriHalMemoryReport report;
    FuriHalMemoryRadioCoreReport radio;
} MemoryMonitorModel;

struct MemoryMonitor {
    View* view;
    FuriThreadList* thread_list;
};

static void memory_monitor_format_radio(
    const FuriHalMemoryRadioCoreReport* radio,
    char* out,
    size_t out_size) {
    if(radio->refcount == 0) {
        snprintf(out, out_size, "Radio: off");
        return;
    }

    const char* owner = radio->owner_name[0] ? radio->owner_name : NULL;
    if(!owner) {
        if(radio->owner == FuriHalMemoryRadioOwnerWifi) {
            owner = "WiFi";
        } else if(radio->owner == FuriHalMemoryRadioOwnerBle) {
            owner = "BLE";
        } else {
            owner = "?";
        }
    }
    snprintf(
        out,
        out_size,
        "Radio: %.15s x%u%s",
        owner,
        (unsigned)radio->refcount,
        radio->pins_internal_sram ? " SRAM" : "");
}

static void memory_monitor_draw_heap(Canvas* canvas, const MemoryMonitorModel* model) {
    char lines[5][40];

    snprintf(
        lines[0],
        sizeof(lines[0]),
        "SRAM %uK free",
        (unsigned)(model->report.sram_free / 1024U));
    snprintf(
        lines[1],
        sizeof(lines[1]),
        "largest %uK total %uK",
        (unsigned)(model->report.sram_largest / 1024U),
        (unsigned)(model->report.sram_total / 1024U));
    if(model->report.psram_present) {
        snprintf(
            lines[2],
            sizeof(lines[2]),
            "PSRAM %uK free/%uK tot",
            (unsigned)(model->report.psram_free / 1024U),
            (unsigned)(model->report.psram_total / 1024U));
    } else {
        snprintf(lines[2], sizeof(lines[2]), "PSRAM: none");
    }
    snprintf(
        lines[3],
        sizeof(lines[3]),
        "DMA res %uK %s",
        (unsigned)(model->report.dma_reserve / 1024U),
        model->report.reserve_ok ? "OK" : "LOW");
    memory_monitor_format_radio(&model->radio, lines[4], sizeof(lines[4]));

    for(size_t i = 0; i < 5U; i++) {
        canvas_draw_str(
            canvas, 2, MEMORY_MONITOR_FIRST_ROW_Y + (int32_t)i * MEMORY_MONITOR_ROW_HEIGHT, lines[i]);
    }

    if(model->save_status == MemoryMonitorSaveStatusSaved) {
        canvas_draw_str(canvas, 2, 60, "Saved");
    }
}

static void memory_monitor_draw_tasks(Canvas* canvas, const MemoryMonitorModel* model) {
    canvas_set_font(canvas, FontSecondary);

    if(model->task_count == 0) {
        canvas_draw_str(canvas, 2, MEMORY_MONITOR_FIRST_ROW_Y, "No tasks");
        return;
    }

    for(uint32_t row = 0; row < MEMORY_MONITOR_VISIBLE_TASKS; row++) {
        uint32_t index = (uint32_t)model->scroll + row;
        if(index >= model->task_count) break;

        const int32_t y = MEMORY_MONITOR_FIRST_ROW_Y + (int32_t)row * MEMORY_MONITOR_ROW_HEIGHT;
        char watermark[16];
        snprintf(watermark, sizeof(watermark), "%luB", (unsigned long)model->task_stack_free[index]);
        const int32_t watermark_width = canvas_string_width(canvas, watermark);

        char name[24];
        strncpy(name, model->task_names[index], sizeof(name) - 1U);
        name[sizeof(name) - 1U] = '\0';
        const int32_t name_max_width = 126 - 2 - watermark_width - 2;
        size_t name_len = strlen(name);
        while(name_len > 0 && (int32_t)canvas_string_width(canvas, name) > name_max_width) {
            name[--name_len] = '\0';
        }

        canvas_draw_str(canvas, 2, y, name);
        canvas_draw_str_aligned(canvas, 126, y, AlignRight, AlignBottom, watermark);
    }
}

static uint16_t memory_monitor_kb_u16(size_t bytes) {
    const size_t kb = bytes / 1024U;
    return kb > 0xFFFFU ? 0xFFFFU : (uint16_t)kb;
}

static uint32_t memory_monitor_history_index(
    const MemoryMonitorModel* model,
    uint32_t chronological_index) {
    return (model->history_head + MEMORY_MONITOR_HISTORY_LEN - model->history_count +
            chronological_index) %
           MEMORY_MONITOR_HISTORY_LEN;
}

static int32_t memory_monitor_graph_x(uint32_t age_seconds) {
    if(age_seconds >= MEMORY_MONITOR_HISTORY_LEN) {
        age_seconds = MEMORY_MONITOR_HISTORY_LEN - 1U;
    }
    return MEMORY_MONITOR_GRAPH_X_RIGHT -
           (int32_t)((age_seconds * MEMORY_MONITOR_GRAPH_WIDTH) /
                     (MEMORY_MONITOR_HISTORY_LEN - 1U));
}

static int32_t memory_monitor_graph_y(uint32_t value_kb, uint32_t scale_kb) {
    if(scale_kb == 0U) return MEMORY_MONITOR_GRAPH_Y_BOTTOM;
    if(value_kb > scale_kb) value_kb = scale_kb;
    return MEMORY_MONITOR_GRAPH_Y_BOTTOM -
           (int32_t)((value_kb * MEMORY_MONITOR_GRAPH_HEIGHT) / scale_kb);
}

static void memory_monitor_draw_dashed_hline(
    Canvas* canvas,
    int32_t x_left,
    int32_t x_right,
    int32_t y) {
    for(int32_t x = x_left; x <= x_right; x += 4) {
        int32_t x_end = x + 1;
        if(x_end > x_right) x_end = x_right;
        canvas_draw_line(canvas, x, y, x_end, y);
    }
}

static void memory_monitor_draw_event_marker(Canvas* canvas, int32_t x, uint8_t flags) {
    const int32_t top = MEMORY_MONITOR_GRAPH_Y_TOP + 1;
    if(flags & MEMORY_MONITOR_EVENT_OWNER) {
        const int32_t dir = (x + 4 <= MEMORY_MONITOR_GRAPH_X_RIGHT) ? 1 : -1;
        canvas_draw_line(canvas, x, top, x, top + 7);
        canvas_draw_line(canvas, x, top, x + 3 * dir, top + 2);
        canvas_draw_line(canvas, x + 3 * dir, top + 2, x, top + 4);
    }
    if(flags & MEMORY_MONITOR_EVENT_GATE) {
        canvas_draw_line(canvas, x - 2, top, x + 2, top + 4);
        canvas_draw_line(canvas, x - 2, top + 4, x + 2, top);
    }
}

static uint32_t memory_monitor_graph_scale_kb(const MemoryMonitorModel* model) {
    /* Auto-scale the SRAM traces to the recent peak (in 8 KB steps, at least
     * 16 KB) so both the free and the largest-block line stay readable. */
    uint32_t max_kb = (uint32_t)(model->report.dma_reserve / 1024U);
    for(uint32_t i = 0; i < model->history_count; i++) {
        const uint32_t idx = memory_monitor_history_index(model, i);
        if(model->history_sram_free[idx] > max_kb) max_kb = model->history_sram_free[idx];
        if(model->history_sram_largest[idx] > max_kb) max_kb = model->history_sram_largest[idx];
    }
    uint32_t scale_kb = ((max_kb + 7U) / 8U) * 8U;
    if(scale_kb < 16U) scale_kb = 16U;
    return scale_kb;
}

static void memory_monitor_draw_graph(Canvas* canvas, const MemoryMonitorModel* model) {
    const FuriHalMemoryReport* report = &model->report;
    canvas_set_font(canvas, FontSecondary);

    char header[40];
    snprintf(
        header,
        sizeof(header),
        "SRAM %uK / max %uK",
        (unsigned)(report->sram_free / 1024U),
        (unsigned)(report->sram_largest / 1024U));
    canvas_draw_str(canvas, 2, 9, header);

    canvas_draw_frame(
        canvas,
        MEMORY_MONITOR_GRAPH_X_LEFT,
        MEMORY_MONITOR_GRAPH_Y_TOP,
        MEMORY_MONITOR_GRAPH_WIDTH + 1U,
        MEMORY_MONITOR_GRAPH_HEIGHT + 1U);

    const uint32_t scale_kb = memory_monitor_graph_scale_kb(model);

    const uint32_t reserve_kb = (uint32_t)(report->dma_reserve / 1024U);
    const int32_t reserve_y = memory_monitor_graph_y(reserve_kb, scale_kb);
    memory_monitor_draw_dashed_hline(
        canvas,
        MEMORY_MONITOR_GRAPH_X_LEFT + 1,
        MEMORY_MONITOR_GRAPH_X_RIGHT - 1,
        reserve_y);

    if(model->history_count > 0) {
        /* Solid free-SRAM trace, oldest to newest. */
        bool have_prev = false;
        int32_t prev_x = 0;
        int32_t prev_y = 0;
        for(uint32_t i = 0; i < model->history_count; i++) {
            const uint32_t idx = memory_monitor_history_index(model, i);
            const uint32_t age = model->history_count - 1U - i;
            const int32_t x = memory_monitor_graph_x(age);
            const int32_t y = memory_monitor_graph_y(model->history_sram_free[idx], scale_kb);
            if(have_prev) {
                canvas_draw_line(canvas, prev_x, prev_y, x, y);
            } else {
                canvas_draw_dot(canvas, x, y);
            }
            prev_x = x;
            prev_y = y;
            have_prev = true;
        }

        /* Dotted largest-block trace. */
        for(uint32_t i = 0; i < model->history_count; i++) {
            const uint32_t idx = memory_monitor_history_index(model, i);
            const uint32_t age = model->history_count - 1U - i;
            const int32_t x = memory_monitor_graph_x(age);
            const int32_t y = memory_monitor_graph_y(model->history_sram_largest[idx], scale_kb);
            canvas_draw_dot(canvas, x, y);
        }

        /* Sparse PSRAM trace: rendered as every other sample so it reads dimmer
         * than the SRAM lines on a monochrome display. */
        const uint32_t psram_total_kb = (uint32_t)(report->psram_total / 1024U);
        if(report->psram_present && psram_total_kb > 0U) {
            for(uint32_t i = 0; i < model->history_count; i += 2U) {
                const uint32_t idx = memory_monitor_history_index(model, i);
                const uint32_t age = model->history_count - 1U - i;
                const int32_t x = memory_monitor_graph_x(age);
                const int32_t y =
                    memory_monitor_graph_y(model->history_psram_free[idx], psram_total_kb);
                canvas_draw_dot(canvas, x, y);
            }
        }
    }

    /* Handover markers: owner changes and footprint-gate refusals. */
    for(uint32_t i = 0; i < model->history_count; i++) {
        const uint32_t idx = memory_monitor_history_index(model, i);
        const uint8_t flags = model->history_event[idx];
        if(!flags) continue;
        const uint32_t age = model->history_count - 1U - i;
        memory_monitor_draw_event_marker(canvas, memory_monitor_graph_x(age), flags);
    }

    char reserve_label[12];
    snprintf(reserve_label, sizeof(reserve_label), "%uK", (unsigned)reserve_kb);
    int32_t label_y = reserve_y - 2;
    if(label_y < MEMORY_MONITOR_GRAPH_Y_TOP + 7) {
        label_y = reserve_y + 9;
    }
    if(label_y > MEMORY_MONITOR_GRAPH_Y_BOTTOM) {
        label_y = MEMORY_MONITOR_GRAPH_Y_BOTTOM;
    }
    canvas_draw_str_aligned(
        canvas,
        MEMORY_MONITOR_GRAPH_X_RIGHT - 1,
        label_y,
        AlignRight,
        AlignBottom,
        reserve_label);

    int32_t latest_event_age = -1;
    for(uint32_t i = 0; i < model->history_count; i++) {
        const uint32_t idx = memory_monitor_history_index(model, i);
        if(model->history_event[idx]) {
            latest_event_age = (int32_t)(model->history_count - 1U - i);
        }
    }
    if(latest_event_age >= 0) {
        char event_line[48];
        const char* owner = model->last_event_owner[0] ? model->last_event_owner : "off";
        if(model->last_event_type == FuriHalMemoryHandoverGateRefused) {
            snprintf(
                event_line,
                sizeof(event_line),
                "%lds ago gate %s",
                (long)latest_event_age,
                owner);
        } else {
            snprintf(event_line, sizeof(event_line), "%lds ago %s", (long)latest_event_age, owner);
        }
        size_t len = strlen(event_line);
        while(len > 0 && canvas_string_width(canvas, event_line) > 124) {
            event_line[--len] = '\0';
        }
        canvas_draw_str(canvas, 2, 16, event_line);
    }

    if(model->save_status == MemoryMonitorSaveStatusSaved) {
        canvas_draw_str(canvas, 2, 60, "Saved");
    } else if(model->save_status == MemoryMonitorSaveStatusFailed) {
        canvas_draw_str(canvas, 2, 60, "Save failed");
    } else {
        char footer[24];
        snprintf(footer, sizeof(footer), "Graph 3/%u", (unsigned)MemoryMonitorPageCount);
        canvas_draw_str(canvas, 2, 60, footer);
        canvas_draw_str_aligned(canvas, 126, 60, AlignRight, AlignBottom, "L/R  Back");
    }
}

static void memory_monitor_draw_callback(Canvas* canvas, void* context) {
    furi_assert(context);
    const MemoryMonitorModel* model = context;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    if(model->page == MemoryMonitorPageGraph) {
        memory_monitor_draw_graph(canvas, model);
        return;
    }

    char header[24];
    canvas_set_font(canvas, FontPrimary);
    if(model->page == MemoryMonitorPageHeap) {
        snprintf(header, sizeof(header), "Memory Info");
    } else {
        snprintf(header, sizeof(header), "Tasks: %lu", (unsigned long)model->task_total);
    }
    canvas_draw_str(canvas, 2, 9, header);

    char page_info[24];
    if(model->page == MemoryMonitorPageHeap) {
        snprintf(page_info, sizeof(page_info), "1/%u", (unsigned)MemoryMonitorPageCount);
    } else if(model->task_count > MEMORY_MONITOR_VISIBLE_TASKS) {
        const uint32_t first = (uint32_t)model->scroll + 1U;
        uint32_t last = (uint32_t)model->scroll + MEMORY_MONITOR_VISIBLE_TASKS;
        if(last > model->task_count) last = model->task_count;
        snprintf(
            page_info,
            sizeof(page_info),
            "2/%u %lu-%lu",
            (unsigned)MemoryMonitorPageCount,
            (unsigned long)first,
            (unsigned long)last);
    } else {
        snprintf(page_info, sizeof(page_info), "2/%u", (unsigned)MemoryMonitorPageCount);
    }

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, page_info);

    if(model->page == MemoryMonitorPageHeap) {
        memory_monitor_draw_heap(canvas, model);
    } else {
        memory_monitor_draw_tasks(canvas, model);
    }

    elements_button_center(canvas, model->page == MemoryMonitorPageHeap ? "Save" : "Graph");
}

static const char* memory_monitor_radio_kind_text(FuriHalMemoryRadioOwner owner) {
    switch(owner) {
    case FuriHalMemoryRadioOwnerWifi:
        return "WiFi";
    case FuriHalMemoryRadioOwnerBle:
        return "BLE";
    default:
        return "none";
    }
}

static bool memory_monitor_snapshot_line(File* file, const char* format, ...) {
    char line[192];
    va_list args;
    va_start(args, format);
    const int written = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if(written <= 0) return false;
    const size_t length = (size_t)written < sizeof(line) ? (size_t)written : sizeof(line) - 1U;
    return storage_file_write(file, line, length) == length;
}

static bool memory_monitor_save_snapshot(MemoryMonitor* monitor) {
    FuriHalMemoryReport report;
    furi_hal_memory_get_report(&report);
    FuriHalMemoryRadioCoreReport radio;
    furi_hal_memory_radio_core_get(&radio);
    const bool threads_ok = furi_thread_enumerate(monitor->thread_list);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    if(!storage) {
        FURI_LOG_W(TAG, "snapshot failed: storage record unavailable");
        return false;
    }
    File* file = storage_file_alloc(storage);
    if(!file) {
        FURI_LOG_W(TAG, "snapshot failed: file allocation failed");
        furi_record_close(RECORD_STORAGE);
        return false;
    }

    bool ok = storage_file_open(
        file, MEMORY_MONITOR_SNAPSHOT_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS);
    if(!ok) {
        FURI_LOG_W(
            TAG,
            "snapshot open failed: %s: %s",
            MEMORY_MONITOR_SNAPSHOT_PATH,
            storage_file_get_error_desc(file));
        storage_file_close(file);
        storage_file_free(file);
        furi_record_close(RECORD_STORAGE);
        return false;
    }

    char formatted[192];
    furi_hal_memory_report_format(&report, formatted, sizeof(formatted));
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file, "Memory report snapshot\n========================\n%s\n", formatted);
    }

    if(ok) ok = memory_monitor_snapshot_line(file, "\nMemory report values\n");
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "SRAM free: %u B (%u KB)\n",
            (unsigned)report.sram_free,
            (unsigned)(report.sram_free / 1024U));
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "SRAM largest: %u B (%u KB)\n",
            (unsigned)report.sram_largest,
            (unsigned)(report.sram_largest / 1024U));
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "SRAM total: %u B (%u KB)\n",
            (unsigned)report.sram_total,
            (unsigned)(report.sram_total / 1024U));
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "SRAM budget: %u B (%u KB)\n",
            (unsigned)report.sram_budget,
            (unsigned)(report.sram_budget / 1024U));
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "DMA reserve: %u B (%u KB)\n",
            (unsigned)report.dma_reserve,
            (unsigned)(report.dma_reserve / 1024U));
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file, "Reserve ok: %s\n", report.reserve_ok ? "yes" : "no");
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file, "PSRAM present: %s\n", report.psram_present ? "yes" : "no");
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "PSRAM free: %u B (%u KB)\n",
            (unsigned)report.psram_free,
            (unsigned)(report.psram_free / 1024U));
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "PSRAM largest: %u B (%u KB)\n",
            (unsigned)report.psram_largest,
            (unsigned)(report.psram_largest / 1024U));
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "PSRAM total: %u B (%u KB)\n",
            (unsigned)report.psram_total,
            (unsigned)(report.psram_total / 1024U));
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "radio_core_owner: %s\n",
            report.radio_core_owner[0] ? report.radio_core_owner : "none");
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file, "radio_core_refcount: %u\n", (unsigned)report.radio_core_refcount);
    }

    if(ok) ok = memory_monitor_snapshot_line(file, "\nRadio core\n");
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "owner: %s (%s)\n",
            radio.owner_name[0] ? radio.owner_name : "none",
            memory_monitor_radio_kind_text(radio.owner));
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "refcount: %u (wifi=%u ble=%u)\n",
            (unsigned)radio.refcount,
            (unsigned)radio.wifi_refcount,
            (unsigned)radio.ble_refcount);
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "pins_internal_sram: %s\n",
            radio.pins_internal_sram ? "yes" : "no");
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file,
            "wifi_core_active: %s, ble_core_active: %s\n",
            radio.wifi_core_active ? "yes" : "no",
            radio.ble_core_active ? "yes" : "no");
    }
    if(ok) {
        ok = memory_monitor_snapshot_line(
            file, "recovered_sessions: %u\n", (unsigned)radio.recovered_sessions);
    }

    if(ok) {
        if(threads_ok) {
            const size_t count = furi_thread_list_size(monitor->thread_list);
            ok = memory_monitor_snapshot_line(file, "\nThreads: %u\n", (unsigned)count);
            for(size_t i = 0; ok && i < count; i++) {
                const FuriThreadListItem* item =
                    furi_thread_list_get_at(monitor->thread_list, i);
                const char* name = (item && item->name) ? item->name : "?";
                const char* state = (item && item->state) ? item->state : "?";
                ok = memory_monitor_snapshot_line(
                    file,
                    "  %-18.18s min_free=%lu stack=%lu state=%.12s prio=%d\n",
                    name,
                    (unsigned long)(item ? item->stack_min_free : 0U),
                    (unsigned long)(item ? item->stack_size : 0U),
                    state,
                    item ? (int)item->priority : -1);
            }
        } else {
            FURI_LOG_W(TAG, "snapshot: thread enumeration failed");
            ok = memory_monitor_snapshot_line(file, "\nThreads: unavailable\n");
        }
    }

    if(!ok) {
        FURI_LOG_W(
            TAG,
            "snapshot write failed: %s: %s",
            MEMORY_MONITOR_SNAPSHOT_PATH,
            storage_file_get_error_desc(file));
    } else if(!storage_file_sync(file)) {
        ok = false;
        FURI_LOG_W(
            TAG,
            "snapshot sync failed: %s: %s",
            MEMORY_MONITOR_SNAPSHOT_PATH,
            storage_file_get_error_desc(file));
    }
    if(!storage_file_close(file) && ok) {
        ok = false;
        FURI_LOG_W(
            TAG,
            "snapshot close failed: %s: %s",
            MEMORY_MONITOR_SNAPSHOT_PATH,
            storage_file_get_error_desc(file));
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static bool memory_monitor_save_graph(MemoryMonitor* monitor) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    if(!storage) {
        FURI_LOG_W(TAG, "graph failed: storage record unavailable");
        return false;
    }
    File* file = storage_file_alloc(storage);
    if(!file) {
        FURI_LOG_W(TAG, "graph failed: file allocation failed");
        furi_record_close(RECORD_STORAGE);
        return false;
    }

    bool ok = storage_file_open(
        file, MEMORY_MONITOR_GRAPH_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS);
    if(!ok) {
        FURI_LOG_W(
            TAG,
            "graph open failed: %s: %s",
            MEMORY_MONITOR_GRAPH_PATH,
            storage_file_get_error_desc(file));
        storage_file_close(file);
        storage_file_free(file);
        furi_record_close(RECORD_STORAGE);
        return false;
    }

    with_view_model(
        monitor->view,
        MemoryMonitorModel * model,
        {
            const uint32_t scale_kb = memory_monitor_graph_scale_kb(model);
            const uint32_t reserve_kb = (uint32_t)(model->report.dma_reserve / 1024U);
            if(ok) {
                ok = memory_monitor_snapshot_line(
                    file,
                    "Memory graph history\n"
                    "====================\n"
                    "auto_scale_kb=%u\n"
                    "reserve_kb=%u\n"
                    "samples=%u (newest first)\n",
                    (unsigned)scale_kb,
                    (unsigned)reserve_kb,
                    (unsigned)model->history_count);
            }
            for(uint32_t age = 0; ok && age < model->history_count; age++) {
                const uint32_t chronological = model->history_count - 1U - age;
                const uint32_t idx = memory_monitor_history_index(model, chronological);
                ok = memory_monitor_snapshot_line(
                    file,
                    "age=%lus sram_free_kb=%u sram_largest_kb=%u psram_free_kb=%u\n",
                    (unsigned long)age,
                    (unsigned)model->history_sram_free[idx],
                    (unsigned)model->history_sram_largest[idx],
                    (unsigned)model->history_psram_free[idx]);
            }

            uint32_t marker_total = 0;
            for(uint32_t i = 0; i < model->history_count; i++) {
                const uint32_t idx = memory_monitor_history_index(model, i);
                if(model->history_event[idx] & MEMORY_MONITOR_EVENT_OWNER) marker_total++;
                if(model->history_event[idx] & MEMORY_MONITOR_EVENT_GATE) marker_total++;
            }
            if(ok) {
                ok = memory_monitor_snapshot_line(
                    file, "\nHandover markers: %lu\n", (unsigned long)marker_total);
            }
            if(ok && marker_total == 0U) {
                ok = memory_monitor_snapshot_line(file, "(none)\n");
            }
            for(uint32_t age = 0; ok && age < model->history_count; age++) {
                const uint32_t chronological = model->history_count - 1U - age;
                const uint32_t idx = memory_monitor_history_index(model, chronological);
                const uint8_t flags = model->history_event[idx];
                if(!flags) continue;
                const char* owner = model->history_event_owner[idx][0] ?
                                        model->history_event_owner[idx] :
                                        "off";
                if(flags & MEMORY_MONITOR_EVENT_OWNER) {
                    ok = memory_monitor_snapshot_line(
                        file,
                        "age=%lus type=owner owner=%s\n",
                        (unsigned long)age,
                        owner);
                }
                if(ok && (flags & MEMORY_MONITOR_EVENT_GATE)) {
                    ok = memory_monitor_snapshot_line(
                        file,
                        "age=%lus type=gate owner=%s\n",
                        (unsigned long)age,
                        owner);
                }
            }
        },
        false);

    if(!ok) {
        FURI_LOG_W(
            TAG,
            "graph write failed: %s: %s",
            MEMORY_MONITOR_GRAPH_PATH,
            storage_file_get_error_desc(file));
    } else if(!storage_file_sync(file)) {
        ok = false;
        FURI_LOG_W(
            TAG,
            "graph sync failed: %s: %s",
            MEMORY_MONITOR_GRAPH_PATH,
            storage_file_get_error_desc(file));
    }
    if(!storage_file_close(file) && ok) {
        ok = false;
        FURI_LOG_W(
            TAG,
            "graph close failed: %s: %s",
            MEMORY_MONITOR_GRAPH_PATH,
            storage_file_get_error_desc(file));
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static bool memory_monitor_input_callback(InputEvent* event, void* context) {
    furi_assert(context);
    MemoryMonitor* monitor = context;
    bool consumed = false;

    if((event->type == InputTypeShort || event->type == InputTypeRepeat) &&
       (event->key == InputKeyUp || event->key == InputKeyDown)) {
        with_view_model(
            monitor->view,
            MemoryMonitorModel * model,
            {
                if(model->page == MemoryMonitorPageTasks && model->task_count > MEMORY_MONITOR_VISIBLE_TASKS) {
                    const uint8_t max_scroll =
                        (uint8_t)(model->task_count - MEMORY_MONITOR_VISIBLE_TASKS);
                    if(event->key == InputKeyUp) {
                        if(model->scroll > 0) {
                            model->scroll--;
                            consumed = true;
                        }
                    } else if(model->scroll < max_scroll) {
                        model->scroll++;
                        consumed = true;
                    }
                }
            },
            true);
        return consumed;
    }

    if(event->type == InputTypeShort && event->key == InputKeyOk) {
        uint8_t page = MemoryMonitorPageCount;
        with_view_model(
            monitor->view,
            MemoryMonitorModel * model,
            {
                page = model->page;
            },
            false);
        if(page == MemoryMonitorPageHeap) {
            const bool saved = memory_monitor_save_snapshot(monitor);
            with_view_model(
                monitor->view,
                MemoryMonitorModel * model,
                {
                    if(saved) {
                        model->save_status = MemoryMonitorSaveStatusSaved;
                        model->save_status_until =
                            furi_get_tick() + furi_ms_to_ticks(MEMORY_MONITOR_SAVE_STATUS_MS);
                    } else {
                        model->save_status = MemoryMonitorSaveStatusNone;
                        model->save_status_until = 0;
                    }
                },
                true);
            return true;
        }
        if(page == MemoryMonitorPageGraph) {
            const bool saved = memory_monitor_save_graph(monitor);
            with_view_model(
                monitor->view,
                MemoryMonitorModel * model,
                {
                    model->save_status =
                        saved ? MemoryMonitorSaveStatusSaved : MemoryMonitorSaveStatusFailed;
                    model->save_status_until =
                        furi_get_tick() + furi_ms_to_ticks(MEMORY_MONITOR_SAVE_STATUS_MS);
                },
                true);
            return true;
        }
    }

    if(event->type == InputTypeShort &&
       (event->key == InputKeyLeft || event->key == InputKeyRight || event->key == InputKeyOk)) {
        with_view_model(
            monitor->view,
            MemoryMonitorModel * model,
            {
                if(event->key == InputKeyLeft) {
                    model->page = (uint8_t)((model->page + MemoryMonitorPageCount - 1U) %
                                            MemoryMonitorPageCount);
                } else {
                    model->page = (uint8_t)((model->page + 1U) % MemoryMonitorPageCount);
                }
            },
            true);
        return true;
    }

    return false;
}

MemoryMonitor* memory_monitor_alloc(void) {
    MemoryMonitor* monitor = malloc(sizeof(MemoryMonitor));
    monitor->view = view_alloc();
    monitor->thread_list = furi_thread_list_alloc();
    view_set_context(monitor->view, monitor);
    view_allocate_model(monitor->view, ViewModelTypeLocking, sizeof(MemoryMonitorModel));
    view_set_draw_callback(monitor->view, memory_monitor_draw_callback);
    view_set_input_callback(monitor->view, memory_monitor_input_callback);
    view_set_input_mode(monitor->view, ViewInputModeRaw);

    with_view_model(
        monitor->view,
        MemoryMonitorModel * model,
        {
            memset(model, 0, sizeof(MemoryMonitorModel));
            model->page = MemoryMonitorPageHeap;
        },
        false);

    return monitor;
}

void memory_monitor_free(MemoryMonitor* monitor) {
    furi_assert(monitor);
    furi_thread_list_free(monitor->thread_list);
    view_free(monitor->view);
    free(monitor);
}

View* memory_monitor_get_view(MemoryMonitor* monitor) {
    furi_assert(monitor);
    return monitor->view;
}

void memory_monitor_reset(MemoryMonitor* monitor) {
    furi_assert(monitor);
    FuriHalMemoryHandoverReport handover;
    furi_hal_memory_handover_get(&handover);
    with_view_model(
        monitor->view,
        MemoryMonitorModel * model,
        {
            model->page = MemoryMonitorPageHeap;
            model->scroll = 0;
            model->history_head = 0;
            model->history_count = 0;
            model->save_status = MemoryMonitorSaveStatusNone;
            model->save_status_until = 0;
            model->seen_owner_changes = handover.owner_changes;
            model->seen_gate_refusals = handover.gate_refusals;
            model->last_event_type = handover.last_event_type;
            model->last_event_owner[0] = '\0';
            memset(model->history_event, 0, sizeof(model->history_event));
            memset(model->history_event_owner, 0, sizeof(model->history_event_owner));
        },
        true);
}

void memory_monitor_update(MemoryMonitor* monitor) {
    furi_assert(monitor);

    FuriHalMemoryReport report;
    furi_hal_memory_get_report(&report);

    FuriHalMemoryRadioCoreReport radio;
    furi_hal_memory_radio_core_get(&radio);

    FuriHalMemoryHandoverReport handover;
    furi_hal_memory_handover_get(&handover);

    const bool tasks_ok = furi_thread_enumerate(monitor->thread_list);
    const uint32_t now_tick = furi_get_tick();
    const uint16_t sample_sram_free = memory_monitor_kb_u16(report.sram_free);
    const uint16_t sample_sram_largest = memory_monitor_kb_u16(report.sram_largest);
    const uint16_t sample_psram_free =
        report.psram_present ? memory_monitor_kb_u16(report.psram_free) : 0U;

    with_view_model(
        monitor->view,
        MemoryMonitorModel * model,
        {
            model->report = report;
            model->radio = radio;

            if(model->save_status != MemoryMonitorSaveStatusNone &&
               (int32_t)(now_tick - model->save_status_until) >= 0) {
                model->save_status = MemoryMonitorSaveStatusNone;
                model->save_status_until = 0;
            }

            const uint8_t sample_index = model->history_head;
            uint8_t event_flags = 0;
            if(handover.owner_changes != model->seen_owner_changes) {
                event_flags |= MEMORY_MONITOR_EVENT_OWNER;
            }
            if(handover.gate_refusals != model->seen_gate_refusals) {
                event_flags |= MEMORY_MONITOR_EVENT_GATE;
            }
            model->seen_owner_changes = handover.owner_changes;
            model->seen_gate_refusals = handover.gate_refusals;
            if(event_flags) {
                model->last_event_type = handover.last_event_type;
                snprintf(
                    model->last_event_owner,
                    sizeof(model->last_event_owner),
                    "%.*s",
                    (int)(sizeof(model->last_event_owner) - 1U),
                    handover.last_owner_name[0] ? handover.last_owner_name : "off");
                snprintf(
                    model->history_event_owner[sample_index],
                    sizeof(model->history_event_owner[sample_index]),
                    "%.*s",
                    (int)(sizeof(model->history_event_owner[sample_index]) - 1U),
                    handover.last_owner_name[0] ? handover.last_owner_name : "off");
            } else {
                model->history_event_owner[sample_index][0] = '\0';
            }
            model->history_event[sample_index] = event_flags;
            model->history_sram_free[sample_index] = sample_sram_free;
            model->history_sram_largest[sample_index] = sample_sram_largest;
            model->history_psram_free[sample_index] = sample_psram_free;
            model->history_head =
                (uint8_t)((sample_index + 1U) % MEMORY_MONITOR_HISTORY_LEN);
            if(model->history_count < MEMORY_MONITOR_HISTORY_LEN) {
                model->history_count++;
            }

            if(tasks_ok) {
                size_t total = furi_thread_list_size(monitor->thread_list);
                model->task_total = (uint32_t)total;
                size_t stored = total > MEMORY_MONITOR_MAX_TASKS ? MEMORY_MONITOR_MAX_TASKS : total;
                model->task_count = (uint16_t)stored;
                for(size_t i = 0; i < stored; i++) {
                    const FuriThreadListItem* item =
                        furi_thread_list_get_at(monitor->thread_list, i);
                    const char* name = (item && item->name) ? item->name : "?";
                    snprintf(
                        model->task_names[i],
                        sizeof(model->task_names[i]),
                        "%.*s",
                        (int)(MEMORY_MONITOR_TASK_NAME_LEN - 1U),
                        name);
                    model->task_stack_free[i] = item ? item->stack_min_free : 0U;
                }

                uint32_t max_scroll = 0;
                if(stored > MEMORY_MONITOR_VISIBLE_TASKS) {
                    max_scroll = (uint32_t)(stored - MEMORY_MONITOR_VISIBLE_TASKS);
                }
                if(model->scroll > max_scroll) model->scroll = (uint8_t)max_scroll;
            }
        },
        true);
}
