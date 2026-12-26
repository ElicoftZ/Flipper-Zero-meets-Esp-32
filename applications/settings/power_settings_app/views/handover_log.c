#include "handover_log.h"

#include <furi.h>
#include <furi_hal_memory.h>

#include <stdio.h>
#include <string.h>

#define HANDOVER_LOG_MAX_ROWS      16U
#define HANDOVER_LOG_ROW_LEN       32U
#define HANDOVER_LOG_VISIBLE_ROWS  5U
#define HANDOVER_LOG_FIRST_ROW_Y   17
#define HANDOVER_LOG_ROW_HEIGHT    8

typedef struct {
    uint8_t scroll;
    uint8_t row_count;
    char rows[HANDOVER_LOG_MAX_ROWS][HANDOVER_LOG_ROW_LEN];
} HandoverLogModel;

struct HandoverLog {
    View* view;
    FuriHalMemoryHandoverHistory history;
};

static void handover_log_format_row(
    const FuriHalMemoryHandoverEvent* event,
    char* out,
    size_t out_size) {
    const char* owner = event->owner_name[0] ? event->owner_name : "off";
    if(event->type == FuriHalMemoryHandoverGateRefused) {
        snprintf(
            out,
            out_size,
            "%02lu:%02lu gate %.13s",
            (unsigned long)(event->uptime_s / 60U),
            (unsigned long)(event->uptime_s % 60U),
            owner);
    } else {
        snprintf(
            out,
            out_size,
            "%02lu:%02lu %.18s",
            (unsigned long)(event->uptime_s / 60U),
            (unsigned long)(event->uptime_s % 60U),
            owner);
    }
}

static void handover_log_draw_callback(Canvas* canvas, void* context) {
    furi_assert(context);
    const HandoverLogModel* model = context;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, "Handover Log");

    canvas_set_font(canvas, FontSecondary);
    if(model->row_count == 0) {
        canvas_draw_str(canvas, 2, HANDOVER_LOG_FIRST_ROW_Y, "No handover events yet");
        return;
    }

    if(model->row_count > HANDOVER_LOG_VISIBLE_ROWS) {
        const uint32_t first = (uint32_t)model->scroll + 1U;
        uint32_t last = (uint32_t)model->scroll + HANDOVER_LOG_VISIBLE_ROWS;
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

    for(uint32_t row = 0; row < HANDOVER_LOG_VISIBLE_ROWS; row++) {
        const uint32_t index = (uint32_t)model->scroll + row;
        if(index >= model->row_count) break;
        canvas_draw_str(
            canvas,
            2,
            HANDOVER_LOG_FIRST_ROW_Y + (int32_t)row * HANDOVER_LOG_ROW_HEIGHT,
            model->rows[index]);
    }
}

static bool handover_log_input_callback(InputEvent* event, void* context) {
    furi_assert(context);
    HandoverLog* handover_log = context;
    bool consumed = false;

    if((event->type == InputTypeShort || event->type == InputTypeRepeat) &&
       (event->key == InputKeyUp || event->key == InputKeyDown)) {
        with_view_model(
            handover_log->view,
            HandoverLogModel * model,
            {
                if(model->row_count > HANDOVER_LOG_VISIBLE_ROWS) {
                    const uint8_t max_scroll =
                        (uint8_t)(model->row_count - HANDOVER_LOG_VISIBLE_ROWS);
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

HandoverLog* handover_log_alloc(void) {
    HandoverLog* handover_log = malloc(sizeof(HandoverLog));
    handover_log->view = view_alloc();
    memset(&handover_log->history, 0, sizeof(handover_log->history));
    view_set_context(handover_log->view, handover_log);
    view_allocate_model(handover_log->view, ViewModelTypeLocking, sizeof(HandoverLogModel));
    view_set_draw_callback(handover_log->view, handover_log_draw_callback);
    view_set_input_callback(handover_log->view, handover_log_input_callback);
    view_set_input_mode(handover_log->view, ViewInputModeRaw);

    with_view_model(
        handover_log->view,
        HandoverLogModel * model,
        {
            memset(model, 0, sizeof(HandoverLogModel));
        },
        false);

    return handover_log;
}

void handover_log_free(HandoverLog* handover_log) {
    furi_assert(handover_log);
    view_free(handover_log->view);
    free(handover_log);
}

View* handover_log_get_view(HandoverLog* handover_log) {
    furi_assert(handover_log);
    return handover_log->view;
}

void handover_log_reset(HandoverLog* handover_log) {
    furi_assert(handover_log);
    with_view_model(
        handover_log->view,
        HandoverLogModel * model,
        {
            model->scroll = 0;
        },
        true);
}

void handover_log_update(HandoverLog* handover_log) {
    furi_assert(handover_log);
    furi_hal_memory_handover_history_snapshot(&handover_log->history);
    const size_t count = furi_hal_memory_handover_history_count(&handover_log->history);
    const size_t stored = count > HANDOVER_LOG_MAX_ROWS ? HANDOVER_LOG_MAX_ROWS : count;

    with_view_model(
        handover_log->view,
        HandoverLogModel * model,
        {
            model->row_count = 0;
            for(size_t i = 0; i < stored; i++) {
                const FuriHalMemoryHandoverEvent* event =
                    furi_hal_memory_handover_history_get(&handover_log->history, i);
                if(!event) break;
                char row[HANDOVER_LOG_ROW_LEN];
                handover_log_format_row(event, row, sizeof(row));
                snprintf(model->rows[model->row_count], HANDOVER_LOG_ROW_LEN, "%s", row);
                model->row_count++;
            }

            uint8_t max_scroll = 0;
            if(model->row_count > HANDOVER_LOG_VISIBLE_ROWS) {
                max_scroll = (uint8_t)(model->row_count - HANDOVER_LOG_VISIBLE_ROWS);
            }
            if(model->scroll > max_scroll) model->scroll = max_scroll;
        },
        true);
}
