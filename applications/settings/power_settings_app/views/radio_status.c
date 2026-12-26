#include "radio_status.h"

#include <furi.h>
#include <furi_hal_memory.h>
#include <btshim.h>
#include <storage/storage.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define TAG "RadioStatus"

#define RADIO_STATUS_MAX_LINES      12U
#define RADIO_STATUS_LINE_LEN       32U
#define RADIO_STATUS_LINE_CHARS     24U
#define RADIO_STATUS_VISIBLE_LINES  5U
#define RADIO_STATUS_FIRST_ROW_Y    17
#define RADIO_STATUS_ROW_HEIGHT     8
#define RADIO_STATUS_REPORT_PATH    "/ext/radio_report.txt"
#define RADIO_STATUS_SAVE_STATUS_MS 2000U

typedef enum {
    RadioStatusSaveStatusNone = 0,
    RadioStatusSaveStatusSaved,
    RadioStatusSaveStatusFailed,
} RadioStatusSaveStatus;

typedef struct {
    uint8_t scroll;
    uint8_t line_count;
    uint8_t save_status;
    uint32_t save_status_until;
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

static void radio_status_owner_line(
    const FuriHalMemoryRadioCoreReport* radio,
    char* out,
    size_t out_size) {
    if(radio->refcount == 0) {
        snprintf(out, out_size, "Radio: off");
    } else {
        snprintf(
            out,
            out_size,
            "Owner: %.15s x%u%s",
            radio_status_owner_name(radio),
            (unsigned)radio->refcount,
            radio->pins_internal_sram ? " SRAM" : "");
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

    if(model->save_status == RadioStatusSaveStatusSaved) {
        canvas_draw_str(canvas, 2, 60, "Saved");
    } else if(model->save_status == RadioStatusSaveStatusFailed) {
        canvas_draw_str(canvas, 2, 60, "Save failed");
    }
}

static bool radio_status_report_line(File* file, const char* format, ...) {
    char line[192];
    va_list args;
    va_start(args, format);
    const int written = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if(written <= 0) return false;
    const size_t length = (size_t)written < sizeof(line) ? (size_t)written : sizeof(line) - 1U;
    return storage_file_write(file, line, length) == length;
}

static bool radio_status_save_report(void) {
    FuriHalMemoryReport report;
    furi_hal_memory_get_report(&report);
    FuriHalMemoryRadioCoreReport radio;
    furi_hal_memory_radio_core_get(&radio);
    FuriHalMemoryFootprintResult gate;
    furi_hal_memory_footprint_last_result(&gate);
    const uint32_t stop_ms = bt_get_last_stop_ms();
    const uint32_t start_ms = bt_get_last_start_ms();
    const bool reclaimed = bt_is_mem_released();

    char owner_line[32];
    radio_status_owner_line(&radio, owner_line, sizeof(owner_line));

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
        file, RADIO_STATUS_REPORT_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS);
    if(!ok) {
        FURI_LOG_W(
            TAG,
            "report open failed: %s: %s",
            RADIO_STATUS_REPORT_PATH,
            storage_file_get_error_desc(file));
        storage_file_close(file);
        storage_file_free(file);
        furi_record_close(RECORD_STORAGE);
        return false;
    }

    if(ok) {
        ok = radio_status_report_line(
            file,
            "Radio handover report\n"
            "========================\n\n"
            "Radio status\n"
            "------------\n"
            "%s\n",
            owner_line);
    }
    if(ok) {
        ok = radio_status_report_line(
            file, "owner_name: %s\n", radio.owner_name[0] ? radio.owner_name : "none");
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "refcount: %u (wifi=%u ble=%u)\n",
            (unsigned)radio.refcount,
            (unsigned)radio.wifi_refcount,
            (unsigned)radio.ble_refcount);
    }
    if(ok) {
        ok = radio_status_report_line(
            file, "pins_internal_sram: %s\n", radio.pins_internal_sram ? "yes" : "no");
    }

    if(ok) ok = radio_status_report_line(file, "\nBLE handover\n------------\n");
    if(ok) {
        ok = radio_status_report_line(file, "BLE stop: %lu ms\n", (unsigned long)stop_ms);
    }
    if(ok) {
        ok = radio_status_report_line(file, "BLE start: %lu ms\n", (unsigned long)start_ms);
    }
    if(ok) {
        ok = radio_status_report_line(
            file, "Reclaimed for WiFi: %s\n", reclaimed ? "yes" : "no");
    }

    if(ok) ok = radio_status_report_line(file, "\nLast footprint gate\n-------------------\n");
    if(ok) {
        ok = radio_status_report_line(
            file, "status: %s\n", furi_hal_memory_footprint_status_text(gate.status));
    }
    if(ok) {
        ok = radio_status_report_line(
            file, "psram_present: %s\n", gate.psram_present ? "yes" : "no");
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "sram actual free/largest: %u B (%u KB) / %u B (%u KB)\n",
            (unsigned)gate.sram_free,
            (unsigned)(gate.sram_free / 1024U),
            (unsigned)gate.sram_largest,
            (unsigned)(gate.sram_largest / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "sram required free/largest: %u B (%u KB) / %u B (%u KB)\n",
            (unsigned)gate.sram_required,
            (unsigned)(gate.sram_required / 1024U),
            (unsigned)gate.sram_largest_required,
            (unsigned)(gate.sram_largest_required / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "psram actual free/largest: %u B (%u KB) / %u B (%u KB)\n",
            (unsigned)gate.psram_free,
            (unsigned)(gate.psram_free / 1024U),
            (unsigned)gate.psram_largest,
            (unsigned)(gate.psram_largest / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "psram required free/largest: %u B (%u KB) / %u B (%u KB)\n",
            (unsigned)gate.psram_required,
            (unsigned)(gate.psram_required / 1024U),
            (unsigned)gate.psram_largest_required,
            (unsigned)(gate.psram_largest_required / 1024U));
    }

    if(ok) ok = radio_status_report_line(file, "\nMemory report\n-------------\n");
    if(ok) {
        char formatted[192];
        furi_hal_memory_report_format(&report, formatted, sizeof(formatted));
        ok = radio_status_report_line(file, "%s\n", formatted);
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "SRAM free: %u B (%u KB)\n",
            (unsigned)report.sram_free,
            (unsigned)(report.sram_free / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "SRAM largest: %u B (%u KB)\n",
            (unsigned)report.sram_largest,
            (unsigned)(report.sram_largest / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "SRAM total: %u B (%u KB)\n",
            (unsigned)report.sram_total,
            (unsigned)(report.sram_total / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "SRAM budget: %u B (%u KB)\n",
            (unsigned)report.sram_budget,
            (unsigned)(report.sram_budget / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "DMA reserve: %u B (%u KB)\n",
            (unsigned)report.dma_reserve,
            (unsigned)(report.dma_reserve / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file, "Reserve ok: %s\n", report.reserve_ok ? "yes" : "no");
    }
    if(ok) {
        ok = radio_status_report_line(
            file, "PSRAM present: %s\n", report.psram_present ? "yes" : "no");
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "PSRAM free: %u B (%u KB)\n",
            (unsigned)report.psram_free,
            (unsigned)(report.psram_free / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "PSRAM largest: %u B (%u KB)\n",
            (unsigned)report.psram_largest,
            (unsigned)(report.psram_largest / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "PSRAM total: %u B (%u KB)\n",
            (unsigned)report.psram_total,
            (unsigned)(report.psram_total / 1024U));
    }
    if(ok) {
        ok = radio_status_report_line(
            file,
            "radio_core_owner: %s\n",
            report.radio_core_owner[0] ? report.radio_core_owner : "none");
    }
    if(ok) {
        ok = radio_status_report_line(
            file, "radio_core_refcount: %u\n", (unsigned)report.radio_core_refcount);
    }

    if(!ok) {
        FURI_LOG_W(
            TAG,
            "report write failed: %s: %s",
            RADIO_STATUS_REPORT_PATH,
            storage_file_get_error_desc(file));
    } else if(!storage_file_sync(file)) {
        ok = false;
        FURI_LOG_W(
            TAG,
            "report sync failed: %s: %s",
            RADIO_STATUS_REPORT_PATH,
            storage_file_get_error_desc(file));
    }
    if(!storage_file_close(file) && ok) {
        ok = false;
        FURI_LOG_W(
            TAG,
            "report close failed: %s: %s",
            RADIO_STATUS_REPORT_PATH,
            storage_file_get_error_desc(file));
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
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

    if(event->type == InputTypeShort && event->key == InputKeyOk) {
        const bool saved = radio_status_save_report();
        with_view_model(
            radio_status->view,
            RadioStatusModel * model,
            {
                model->save_status =
                    saved ? RadioStatusSaveStatusSaved : RadioStatusSaveStatusFailed;
                model->save_status_until =
                    furi_get_tick() + furi_ms_to_ticks(RADIO_STATUS_SAVE_STATUS_MS);
            },
            true);
        return true;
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
            model->save_status = RadioStatusSaveStatusNone;
            model->save_status_until = 0;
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
    const uint32_t now_tick = furi_get_tick();

    char owner_line[32];
    radio_status_owner_line(&radio, owner_line, sizeof(owner_line));

    with_view_model(
        radio_status->view,
        RadioStatusModel * model,
        {
            if(model->save_status != RadioStatusSaveStatusNone &&
               (int32_t)(now_tick - model->save_status_until) >= 0) {
                model->save_status = RadioStatusSaveStatusNone;
                model->save_status_until = 0;
            }

            model->line_count = 0;
            char line[64];

            radio_status_add_wrapped(model, owner_line);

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
