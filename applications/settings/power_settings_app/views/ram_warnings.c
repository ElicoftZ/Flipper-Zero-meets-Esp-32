#include "ram_warnings.h"

#include <furi.h>
#include <furi_hal_memory.h>
#include <storage/storage.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define TAG "RamWarnings"

#define RAM_WARNINGS_MAX_ROWS       16U
#define RAM_WARNINGS_ROW_LEN        48U
#define RAM_WARNINGS_LINE_CHARS     24U
#define RAM_WARNINGS_VISIBLE_ROWS   5U
#define RAM_WARNINGS_FIRST_ROW_Y    17
#define RAM_WARNINGS_ROW_HEIGHT     8
#define RAM_WARNINGS_REPORT_PATH    "/ext/ram_warnings.txt"
#define RAM_WARNINGS_SAVE_STATUS_MS 2000U

typedef enum {
    RamWarningsSaveStatusNone = 0,
    RamWarningsSaveStatusSaved,
    RamWarningsSaveStatusFailed,
} RamWarningsSaveStatus;

typedef struct {
    uint8_t scroll;
    uint8_t row_count;
    uint8_t save_status;
    uint32_t save_status_until;
    char rows[RAM_WARNINGS_MAX_ROWS][RAM_WARNINGS_ROW_LEN];
} RamWarningsModel;

struct RamWarnings {
    View* view;
    PowerSramWarningHistory history;
};

static void ram_warnings_format_row(
    const PowerSramWarningEvent* event,
    char* out,
    size_t out_size) {
    snprintf(
        out,
        out_size,
        "%02lu:%02lu %s %uK/%uK",
        (unsigned long)(event->uptime_s / 60U),
        (unsigned long)(event->uptime_s % 60U),
        event->cleared ? "ok" : "low",
        (unsigned)(event->free_sram / 1024U),
        (unsigned)(event->largest_sram / 1024U));
}

static void ram_warnings_draw_callback(Canvas* canvas, void* context) {
    furi_assert(context);
    const RamWarningsModel* model = context;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, "RAM Warnings");

    canvas_set_font(canvas, FontSecondary);
    if(model->row_count == 0) {
        canvas_draw_str(canvas, 2, RAM_WARNINGS_FIRST_ROW_Y, "No warnings yet");
    } else {
        if(model->row_count > RAM_WARNINGS_VISIBLE_ROWS) {
            const uint32_t first = (uint32_t)model->scroll + 1U;
            uint32_t last = (uint32_t)model->scroll + RAM_WARNINGS_VISIBLE_ROWS;
            if(last > model->row_count) last = model->row_count;
            char page_info[16];
            snprintf(
                page_info,
                sizeof(page_info),
                "%lu-%lu/%u",
                (unsigned long)first,
                (unsigned long)last,
                (unsigned)model->row_count);
            canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, page_info);
        }

        for(uint32_t row = 0; row < RAM_WARNINGS_VISIBLE_ROWS; row++) {
            const uint32_t index = (uint32_t)model->scroll + row;
            if(index >= model->row_count) break;
            canvas_draw_str(
                canvas,
                2,
                RAM_WARNINGS_FIRST_ROW_Y + (int32_t)row * RAM_WARNINGS_ROW_HEIGHT,
                model->rows[index]);
        }
    }

    if(model->save_status == RamWarningsSaveStatusSaved) {
        canvas_draw_str(canvas, 2, 60, "Saved");
    } else if(model->save_status == RamWarningsSaveStatusFailed) {
        canvas_draw_str(canvas, 2, 60, "Save failed");
    }
}

static bool ram_warnings_report_line(File* file, const char* format, ...) {
    char line[192];
    va_list args;
    va_start(args, format);
    const int written = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if(written <= 0) return false;
    const size_t length = (size_t)written < sizeof(line) ? (size_t)written : sizeof(line) - 1U;
    return storage_file_write(file, line, length) == length;
}

static bool ram_warnings_save_report(const PowerSramWarningHistory* history) {
    FuriHalMemoryReport report;
    furi_hal_memory_get_report(&report);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    if(!storage) {
        FURI_LOG_W(TAG, "report failed: storage record unavailable");
        return false;
    }
    File* file = storage_file_alloc(storage);
    if(!file) {
        FURI_LOG_W(TAG, "report failed: file allocation failed");
        furi_record_close(RECORD_STORAGE);
        return false;
    }

    bool ok = storage_file_open(
        file, RAM_WARNINGS_REPORT_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS);
    if(!ok) {
        FURI_LOG_W(
            TAG,
            "report open failed: %s: %s",
            RAM_WARNINGS_REPORT_PATH,
            storage_file_get_error_desc(file));
        storage_file_close(file);
        storage_file_free(file);
        furi_record_close(RECORD_STORAGE);
        return false;
    }

    const size_t count = power_sram_warning_history_count(history);
    if(ok) {
        ok = ram_warnings_report_line(
            file,
            "RAM warnings report\n"
            "===================\n\n"
            "Transitions (newest first): %u\n",
            (unsigned)count);
    }
    if(ok && count == 0U) {
        ok = ram_warnings_report_line(file, "(none)\n");
    }
    for(size_t i = 0; ok && i < count; i++) {
        const PowerSramWarningEvent* event = power_sram_warning_history_get(history, i);
        if(!event) break;
        ok = ram_warnings_report_line(
            file,
            "%02lu:%02lu (%lus) %s free=%u B (%u KB) largest=%u B (%u KB)\n",
            (unsigned long)(event->uptime_s / 60U),
            (unsigned long)(event->uptime_s % 60U),
            (unsigned long)event->uptime_s,
            event->cleared ? "ok" : "low",
            (unsigned)event->free_sram,
            (unsigned)(event->free_sram / 1024U),
            (unsigned)event->largest_sram,
            (unsigned)(event->largest_sram / 1024U));
    }

    if(ok) ok = ram_warnings_report_line(file, "\nMemory report\n-------------\n");
    if(ok) {
        char formatted[192];
        furi_hal_memory_report_format(&report, formatted, sizeof(formatted));
        ok = ram_warnings_report_line(file, "%s\n", formatted);
    }

    if(!ok) {
        FURI_LOG_W(
            TAG,
            "report write failed: %s: %s",
            RAM_WARNINGS_REPORT_PATH,
            storage_file_get_error_desc(file));
    } else if(!storage_file_sync(file)) {
        ok = false;
        FURI_LOG_W(
            TAG,
            "report sync failed: %s: %s",
            RAM_WARNINGS_REPORT_PATH,
            storage_file_get_error_desc(file));
    }
    if(!storage_file_close(file) && ok) {
        ok = false;
        FURI_LOG_W(
            TAG,
            "report close failed: %s: %s",
            RAM_WARNINGS_REPORT_PATH,
            storage_file_get_error_desc(file));
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static bool ram_warnings_input_callback(InputEvent* event, void* context) {
    furi_assert(context);
    RamWarnings* ram_warnings = context;
    bool consumed = false;

    if((event->type == InputTypeShort || event->type == InputTypeRepeat) &&
       (event->key == InputKeyUp || event->key == InputKeyDown)) {
        with_view_model(
            ram_warnings->view,
            RamWarningsModel * model,
            {
                if(model->row_count > RAM_WARNINGS_VISIBLE_ROWS) {
                    const uint8_t max_scroll =
                        (uint8_t)(model->row_count - RAM_WARNINGS_VISIBLE_ROWS);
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
        const bool saved = ram_warnings_save_report(&ram_warnings->history);
        with_view_model(
            ram_warnings->view,
            RamWarningsModel * model,
            {
                model->save_status =
                    saved ? RamWarningsSaveStatusSaved : RamWarningsSaveStatusFailed;
                model->save_status_until =
                    furi_get_tick() + furi_ms_to_ticks(RAM_WARNINGS_SAVE_STATUS_MS);
            },
            true);
        return true;
    }

    return false;
}

RamWarnings* ram_warnings_alloc(void) {
    RamWarnings* ram_warnings = malloc(sizeof(RamWarnings));
    ram_warnings->view = view_alloc();
    power_sram_warning_history_reset(&ram_warnings->history);
    view_set_context(ram_warnings->view, ram_warnings);
    view_allocate_model(ram_warnings->view, ViewModelTypeLocking, sizeof(RamWarningsModel));
    view_set_draw_callback(ram_warnings->view, ram_warnings_draw_callback);
    view_set_input_callback(ram_warnings->view, ram_warnings_input_callback);
    view_set_input_mode(ram_warnings->view, ViewInputModeRaw);

    with_view_model(
        ram_warnings->view,
        RamWarningsModel * model,
        {
            memset(model, 0, sizeof(RamWarningsModel));
        },
        false);

    return ram_warnings;
}

void ram_warnings_free(RamWarnings* ram_warnings) {
    furi_assert(ram_warnings);
    view_free(ram_warnings->view);
    free(ram_warnings);
}

View* ram_warnings_get_view(RamWarnings* ram_warnings) {
    furi_assert(ram_warnings);
    return ram_warnings->view;
}

void ram_warnings_reset(RamWarnings* ram_warnings) {
    furi_assert(ram_warnings);
    with_view_model(
        ram_warnings->view,
        RamWarningsModel * model,
        {
            model->scroll = 0;
            model->save_status = RamWarningsSaveStatusNone;
            model->save_status_until = 0;
        },
        true);
}

void ram_warnings_update(
    RamWarnings* ram_warnings,
    const PowerSramWarningHistory* history) {
    furi_assert(ram_warnings);
    if(history) {
        ram_warnings->history = *history;
    } else {
        power_sram_warning_history_reset(&ram_warnings->history);
    }
    const uint32_t now_tick = furi_get_tick();
    const size_t count = power_sram_warning_history_count(history);
    const size_t stored = count > RAM_WARNINGS_MAX_ROWS ? RAM_WARNINGS_MAX_ROWS : count;

    with_view_model(
        ram_warnings->view,
        RamWarningsModel * model,
        {
            if(model->save_status != RamWarningsSaveStatusNone &&
               (int32_t)(now_tick - model->save_status_until) >= 0) {
                model->save_status = RamWarningsSaveStatusNone;
                model->save_status_until = 0;
            }

            model->row_count = 0;
            for(size_t i = 0; i < stored; i++) {
                const PowerSramWarningEvent* event = power_sram_warning_history_get(history, i);
                if(!event) break;

                char row[RAM_WARNINGS_ROW_LEN];
                ram_warnings_format_row(event, row, sizeof(row));
                if(strlen(row) > RAM_WARNINGS_LINE_CHARS) {
                    row[RAM_WARNINGS_LINE_CHARS] = '\0';
                }
                snprintf(model->rows[model->row_count], RAM_WARNINGS_ROW_LEN, "%s", row);
                model->row_count++;
            }

            uint8_t max_scroll = 0;
            if(model->row_count > RAM_WARNINGS_VISIBLE_ROWS) {
                max_scroll = (uint8_t)(model->row_count - RAM_WARNINGS_VISIBLE_ROWS);
            }
            if(model->scroll > max_scroll) model->scroll = max_scroll;
        },
        true);
}
