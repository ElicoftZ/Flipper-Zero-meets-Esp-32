#include "radio_status.h"

#include <furi.h>
#include <furi_hal_memory.h>
#include <btshim.h>

#include <stdio.h>
#include <string.h>

#define RADIO_STATUS_MAX_LINES       12U
#define RADIO_STATUS_LINE_LEN        32U
#define RADIO_STATUS_LINE_CHARS      24U
#define RADIO_STATUS_VISIBLE_LINES   5U
#define RADIO_STATUS_FIRST_ROW_Y     17
#define RADIO_STATUS_ROW_HEIGHT      8

typedef struct {
    uint8_t scroll;
    uint8_t line_count;
    char lines[RADIO_STATUS_MAX_LINES][RADIO_STATUS_LINE_LEN];
} RadioStatusModel;

struct RadioStatus {
    View* view;
};

static void radio_status_add_line(RadioStatusModel* model, const char* text, size_t length) {
    if(model->line_count >= RADIO_STATUS_MAX_LINES) return;
    if(length > RADIO_STATUS_LINE_LEN - 1U) length = RADIO_STATUS_LINE_LEN - 1U;
    memcpy(model->lines[model->line_count], text, length);
    model->lines[model->line_count][length] = '\0';
    model->line_count++;
}

/* Word-wrap one logical status line so every rendered row fits inside the
 * 128 px display (24 secondary-font characters max, including spaces). */
static void radio_status_add_wrapped(RadioStatusModel* model, const char* text) {
    if(!text || !text[0]) return;
    const size_t length = strlen(text);
    size_t pos = 0;

    while(pos < length && model->line_count < RADIO_STATUS_MAX_LINES) {
        while(pos < length && text[pos] == ' ') pos++;
        if(pos >= length) break;

        size_t end = pos;
        size_t last_space = 0;
        while(end < length && (end - pos) < RADIO_STATUS_LINE_CHARS) {
            if(text[end] == ' ') last_space = end;
            end++;
        }
        if(end < length && text[end] != ' ') {
            end = (last_space > pos) ? last_space : (pos + RADIO_STATUS_LINE_CHARS);
        }
        if(end > length) end = length;

        size_t copy_len = end - pos;
        while(copy_len > 0 && text[pos + copy_len - 1] == ' ') copy_len--;
        if(copy_len > 0) radio_status_add_line(model, text + pos, copy_len);
        pos = end;
    }
}

static const char* radio_status_owner_name(const FuriHalMemoryRadioCoreReport* radio) {
    if(radio->owner_name[0]) return radio->owner_name;
    switch(radio->owner) {
    case FuriHalMemoryRadioOwnerWifi:
        return "WiFi";
    case FuriHalMemoryRadioOwnerBle:
        return "BLE";
    default:
        return "?";
    }
}

static void radio_status_draw_callback(Canvas* canvas, void* context) {
    furi_assert(context);
    const RadioStatusModel* model = context;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, "Radio Status");

    canvas_set_font(canvas, FontSecondary);
    if(model->line_count > RADIO_STATUS_VISIBLE_LINES) {
        const uint32_t first = (uint32_t)model->scroll + 1U;
        uint32_t last = (uint32_t)model->scroll + RADIO_STATUS_VISIBLE_LINES;
        if(last > model->line_count) last = model->line_count;
        char page_info[16];
        snprintf(
            page_info,
            sizeof(page_info),
            "%lu-%lu/%u",
            (unsigned long)first,
            (unsigned long)last,
            (unsigned)model->line_count);
        canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, page_info);
    }

    for(uint32_t row = 0; row < RADIO_STATUS_VISIBLE_LINES; row++) {
        const uint32_t index = (uint32_t)model->scroll + row;
        if(index >= model->line_count) break;
        canvas_draw_str(
            canvas,
            2,
            RADIO_STATUS_FIRST_ROW_Y + (int32_t)row * RADIO_STATUS_ROW_HEIGHT,
            model->lines[index]);
    }
}

static bool radio_status_input_callback(InputEvent* event, void* context) {
    furi_assert(context);
    RadioStatus* radio_status = context;
    bool consumed = false;

    if((event->type == InputTypeShort || event->type == InputTypeRepeat) &&
       (event->key == InputKeyUp || event->key == InputKeyDown)) {
        with_view_model(
            radio_status->view,
            RadioStatusModel * model,
            {
                if(model->line_count > RADIO_STATUS_VISIBLE_LINES) {
                    const uint8_t max_scroll =
                        (uint8_t)(model->line_count - RADIO_STATUS_VISIBLE_LINES);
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

RadioStatus* radio_status_alloc(void) {
    RadioStatus* radio_status = malloc(sizeof(RadioStatus));
    radio_status->view = view_alloc();
    view_set_context(radio_status->view, radio_status);
    view_allocate_model(radio_status->view, ViewModelTypeLocking, sizeof(RadioStatusModel));
    view_set_draw_callback(radio_status->view, radio_status_draw_callback);
    view_set_input_callback(radio_status->view, radio_status_input_callback);
    view_set_input_mode(radio_status->view, ViewInputModeRaw);

    with_view_model(
        radio_status->view,
        RadioStatusModel * model,
        {
            memset(model, 0, sizeof(RadioStatusModel));
        },
        false);

    return radio_status;
}

void radio_status_free(RadioStatus* radio_status) {
    furi_assert(radio_status);
    view_free(radio_status->view);
    free(radio_status);
}

View* radio_status_get_view(RadioStatus* radio_status) {
    furi_assert(radio_status);
    return radio_status->view;
}

void radio_status_reset(RadioStatus* radio_status) {
    furi_assert(radio_status);
    with_view_model(
        radio_status->view,
        RadioStatusModel * model,
        {
            model->scroll = 0;
        },
        true);
}

void radio_status_update(RadioStatus* radio_status) {
    furi_assert(radio_status);

    FuriHalMemoryRadioCoreReport radio;
    furi_hal_memory_radio_core_get(&radio);

    const uint32_t stop_ms = bt_get_last_stop_ms();
    const uint32_t start_ms = bt_get_last_start_ms();
    const bool reclaimed = bt_is_mem_released();
    const FuriHalMemoryFootprintStatus gate = furi_hal_memory_footprint_last_status();

    with_view_model(
        radio_status->view,
        RadioStatusModel * model,
        {
            model->line_count = 0;
            char line[64];

            if(radio.refcount == 0) {
                radio_status_add_wrapped(model, "Radio: off");
            } else {
                snprintf(
                    line,
                    sizeof(line),
                    "Owner: %.15s x%u%s",
                    radio_status_owner_name(&radio),
                    (unsigned)radio.refcount,
                    radio.pins_internal_sram ? " SRAM" : "");
                radio_status_add_wrapped(model, line);
            }

            snprintf(
                line,
                sizeof(line),
                "BLE stop %lums / start %lums",
                (unsigned long)stop_ms,
                (unsigned long)start_ms);
            radio_status_add_wrapped(model, line);

            snprintf(line, sizeof(line), "Reclaimed for WiFi: %s", reclaimed ? "yes" : "no");
            radio_status_add_wrapped(model, line);

            snprintf(
                line,
                sizeof(line),
                "Last gate: %s",
                furi_hal_memory_footprint_status_text(gate));
            radio_status_add_wrapped(model, line);

            uint8_t max_scroll = 0;
            if(model->line_count > RADIO_STATUS_VISIBLE_LINES) {
                max_scroll = (uint8_t)(model->line_count - RADIO_STATUS_VISIBLE_LINES);
            }
            if(model->scroll > max_scroll) model->scroll = max_scroll;
        },
        true);
}
