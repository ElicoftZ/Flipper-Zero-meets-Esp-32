#include "memory_monitor.h"

#include <furi.h>
#include <gui/elements.h>
#include <furi_hal_memory.h>

#include <stdio.h>
#include <string.h>

#define MEMORY_MONITOR_MAX_TASKS       48U
#define MEMORY_MONITOR_VISIBLE_TASKS   5U
#define MEMORY_MONITOR_TASK_NAME_LEN   18U
#define MEMORY_MONITOR_FIRST_ROW_Y     17
#define MEMORY_MONITOR_ROW_HEIGHT      8

typedef enum {
    MemoryMonitorPageHeap = 0,
    MemoryMonitorPageTasks,
    MemoryMonitorPageCount,
} MemoryMonitorPage;

typedef struct {
    uint8_t page;
    uint8_t scroll;
    uint16_t task_count;
    uint32_t task_total;
    char task_names[MEMORY_MONITOR_MAX_TASKS][MEMORY_MONITOR_TASK_NAME_LEN];
    uint32_t task_stack_free[MEMORY_MONITOR_MAX_TASKS];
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

static void memory_monitor_draw_callback(Canvas* canvas, void* context) {
    furi_assert(context);
    const MemoryMonitorModel* model = context;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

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

    elements_button_center(canvas, model->page == MemoryMonitorPageHeap ? "Tasks" : "Heap");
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

    if(event->type == InputTypeShort &&
       (event->key == InputKeyLeft || event->key == InputKeyRight || event->key == InputKeyOk)) {
        with_view_model(
            monitor->view,
            MemoryMonitorModel * model,
            {
                model->page = (uint8_t)((model->page + 1U) % MemoryMonitorPageCount);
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
    with_view_model(
        monitor->view,
        MemoryMonitorModel * model,
        {
            model->page = MemoryMonitorPageHeap;
            model->scroll = 0;
        },
        true);
}

void memory_monitor_update(MemoryMonitor* monitor) {
    furi_assert(monitor);

    FuriHalMemoryReport report;
    furi_hal_memory_get_report(&report);

    FuriHalMemoryRadioCoreReport radio;
    furi_hal_memory_radio_core_get(&radio);

    const bool tasks_ok = furi_thread_enumerate(monitor->thread_list);

    with_view_model(
        monitor->view,
        MemoryMonitorModel * model,
        {
            model->report = report;
            model->radio = radio;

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
