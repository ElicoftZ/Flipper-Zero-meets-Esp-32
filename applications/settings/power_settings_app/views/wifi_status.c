#include "wifi_status.h"

#include <furi.h>
#include <furi_hal_memory.h>
#include <wlan_hal.h>

#include <stdio.h>
#include <string.h>

#define WIFI_STATUS_MAX_LINES      14U
#define WIFI_STATUS_LINE_LEN       32U
#define WIFI_STATUS_LINE_CHARS     24U
#define WIFI_STATUS_VISIBLE_LINES  5U
#define WIFI_STATUS_FIRST_ROW_Y    17
#define WIFI_STATUS_ROW_HEIGHT     8

typedef struct {
    uint8_t scroll;
    uint8_t line_count;
    char lines[WIFI_STATUS_MAX_LINES][WIFI_STATUS_LINE_LEN];
} WifiStatusModel;

struct WifiStatus {
    View* view;
};

static void wifi_status_add_line(WifiStatusModel* model, const char* text, size_t length) {
    if(model->line_count >= WIFI_STATUS_MAX_LINES) return;
    if(length > WIFI_STATUS_LINE_LEN - 1U) length = WIFI_STATUS_LINE_LEN - 1U;
    memcpy(model->lines[model->line_count], text, length);
    model->lines[model->line_count][length] = '\0';
    model->line_count++;
}

/* Word-wrap one logical status line so every rendered row fits inside the
 * 128 px display (24 secondary-font characters max, including spaces). */
static void wifi_status_add_wrapped(WifiStatusModel* model, const char* text) {
    if(!text || !text[0]) return;
    const size_t length = strlen(text);
    size_t pos = 0;

    while(pos < length && model->line_count < WIFI_STATUS_MAX_LINES) {
        while(pos < length && text[pos] == ' ') pos++;
        if(pos >= length) break;

        size_t end = pos;
        size_t last_space = 0;
        while(end < length && (end - pos) < WIFI_STATUS_LINE_CHARS) {
            if(text[end] == ' ') last_space = end;
            end++;
        }
        if(end < length && text[end] != ' ') {
            end = (last_space > pos) ? last_space : (pos + WIFI_STATUS_LINE_CHARS);
        }
        if(end > length) end = length;

        size_t copy_len = end - pos;
        while(copy_len > 0 && text[pos + copy_len - 1] == ' ') copy_len--;
        if(copy_len > 0) wifi_status_add_line(model, text + pos, copy_len);
        pos = end;
    }
}

static const char* wifi_status_owner_name(const FuriHalMemoryRadioCoreReport* radio) {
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

static void wifi_status_draw_callback(Canvas* canvas, void* context) {
    furi_assert(context);
    const WifiStatusModel* model = context;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, "WiFi Status");

    canvas_set_font(canvas, FontSecondary);
    if(model->line_count > WIFI_STATUS_VISIBLE_LINES) {
        const uint32_t first = (uint32_t)model->scroll + 1U;
        uint32_t last = (uint32_t)model->scroll + WIFI_STATUS_VISIBLE_LINES;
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

    for(uint32_t row = 0; row < WIFI_STATUS_VISIBLE_LINES; row++) {
        const uint32_t index = (uint32_t)model->scroll + row;
        if(index >= model->line_count) break;
        canvas_draw_str(
            canvas,
            2,
            WIFI_STATUS_FIRST_ROW_Y + (int32_t)row * WIFI_STATUS_ROW_HEIGHT,
            model->lines[index]);
    }
}

static bool wifi_status_input_callback(InputEvent* event, void* context) {
    furi_assert(context);
    WifiStatus* wifi_status = context;
    bool consumed = false;

    if((event->type == InputTypeShort || event->type == InputTypeRepeat) &&
       (event->key == InputKeyUp || event->key == InputKeyDown)) {
        with_view_model(
            wifi_status->view,
            WifiStatusModel * model,
            {
                if(model->line_count > WIFI_STATUS_VISIBLE_LINES) {
                    const uint8_t max_scroll =
                        (uint8_t)(model->line_count - WIFI_STATUS_VISIBLE_LINES);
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

WifiStatus* wifi_status_alloc(void) {
    WifiStatus* wifi_status = malloc(sizeof(WifiStatus));
    wifi_status->view = view_alloc();
    view_set_context(wifi_status->view, wifi_status);
    view_allocate_model(wifi_status->view, ViewModelTypeLocking, sizeof(WifiStatusModel));
    view_set_draw_callback(wifi_status->view, wifi_status_draw_callback);
    view_set_input_callback(wifi_status->view, wifi_status_input_callback);
    view_set_input_mode(wifi_status->view, ViewInputModeRaw);

    with_view_model(
        wifi_status->view,
        WifiStatusModel * model,
        {
            memset(model, 0, sizeof(WifiStatusModel));
        },
        false);

    return wifi_status;
}

void wifi_status_free(WifiStatus* wifi_status) {
    furi_assert(wifi_status);
    view_free(wifi_status->view);
    free(wifi_status);
}

View* wifi_status_get_view(WifiStatus* wifi_status) {
    furi_assert(wifi_status);
    return wifi_status->view;
}

void wifi_status_reset(WifiStatus* wifi_status) {
    furi_assert(wifi_status);
    with_view_model(
        wifi_status->view,
        WifiStatusModel * model,
        {
            model->scroll = 0;
        },
        true);
}

void wifi_status_update(WifiStatus* wifi_status) {
    furi_assert(wifi_status);

    FuriHalMemoryRadioCoreReport radio;
    furi_hal_memory_radio_core_get(&radio);

    const uint32_t stop_ms = wlan_hal_get_last_stop_ms();
    const uint32_t start_ms = wlan_hal_get_last_start_ms();
    const bool ble_handed = wlan_hal_ble_handed_over();
    const FuriHalMemoryFootprintStatus gate = furi_hal_memory_footprint_last_status();

    with_view_model(
        wifi_status->view,
        WifiStatusModel * model,
        {
            model->line_count = 0;
            char line[64];

            if(radio.wifi_refcount > 0 || radio.wifi_core_active) {
                snprintf(
                    line,
                    sizeof(line),
                    "WiFi: on x%u%s",
                    (unsigned)radio.wifi_refcount,
                    radio.pins_internal_sram ? " SRAM" : "");
            } else {
                snprintf(line, sizeof(line), "WiFi: off");
            }
            wifi_status_add_wrapped(model, line);

            snprintf(line, sizeof(line), "Last stop %lums", (unsigned long)stop_ms);
            wifi_status_add_wrapped(model, line);

            snprintf(line, sizeof(line), "Start %lums", (unsigned long)start_ms);
            wifi_status_add_wrapped(model, line);

            snprintf(
                line, sizeof(line), "BLE handed over: %s", ble_handed ? "yes" : "no");
            wifi_status_add_wrapped(model, line);

            snprintf(
                line,
                sizeof(line),
                "Last gate: %s",
                furi_hal_memory_footprint_status_text(gate));
            wifi_status_add_wrapped(model, line);

            if(radio.refcount == 0) {
                snprintf(line, sizeof(line), "Owner: none");
            } else {
                snprintf(
                    line,
                    sizeof(line),
                    "Owner: %.15s x%u",
                    wifi_status_owner_name(&radio),
                    (unsigned)radio.refcount);
            }
            wifi_status_add_wrapped(model, line);

            snprintf(
                line,
                sizeof(line),
                "Leases: WiFi=%u BLE=%u",
                (unsigned)radio.wifi_refcount,
                (unsigned)radio.ble_refcount);
            wifi_status_add_wrapped(model, line);

            snprintf(
                line,
                sizeof(line),
                "WiFi holds SRAM: %s",
                (radio.pins_internal_sram && radio.wifi_core_active) ? "yes" : "no");
            wifi_status_add_wrapped(model, line);

            snprintf(
                line,
                sizeof(line),
                "BLE holds SRAM: %s",
                (radio.pins_internal_sram && radio.ble_core_active) ? "yes" : "no");
            wifi_status_add_wrapped(model, line);

            uint8_t max_scroll = 0;
            if(model->line_count > WIFI_STATUS_VISIBLE_LINES) {
                max_scroll = (uint8_t)(model->line_count - WIFI_STATUS_VISIBLE_LINES);
            }
            if(model->scroll > max_scroll) model->scroll = max_scroll;
        },
        true);
}
