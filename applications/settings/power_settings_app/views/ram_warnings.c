#include "ram_warnings.h"

#include <furi.h>

#include <stdio.h>
#include <string.h>

#define RAM_WARNINGS_MAX_ROWS      16U
#define RAM_WARNINGS_ROW_LEN       32U
#define RAM_WARNINGS_LINE_CHARS    24U
#define RAM_WARNINGS_VISIBLE_ROWS  5U
#define RAM_WARNINGS_FIRST_ROW_Y   17
#define RAM_WARNINGS_ROW_HEIGHT    8

typedef struct {
    uint8_t scroll;
    uint8_t row_count;
    char rows[RAM_WARNINGS_MAX_ROWS][RAM_WARNINGS_ROW_LEN];
} RamWarningsModel;

struct RamWarnings {
    View* view;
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
        return;
    }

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

    return false;
}

RamWarnings* ram_warnings_alloc(void) {
    RamWarnings* ram_warnings = malloc(sizeof(RamWarnings));
    ram_warnings->view = view_alloc();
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
        },
        true);
}

void ram_warnings_update(
    RamWarnings* ram_warnings,
    const PowerSramWarningHistory* history) {
    furi_assert(ram_warnings);
    const size_t count = power_sram_warning_history_count(history);
    const size_t stored = count > RAM_WARNINGS_MAX_ROWS ? RAM_WARNINGS_MAX_ROWS : count;

    with_view_model(
        ram_warnings->view,
        RamWarningsModel * model,
        {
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
