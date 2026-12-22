/* Sub-GHz RF spectrum analyzer view (128x64 Flipper canvas).
 * Ported from Sor3nt's Flipper-Zero-ESP32-Port v2.0.0
 * (applications/main/subghz/views/subghz_spectrum.c), GPL-3.0.
 * The colour-display takeover and PSRAM frame buffer are replaced by a
 * monochrome canvas view so the same UI runs on the no-PSRAM Cardputer and is
 * scaled by the firmware on the T-Embed. */

#include "subghz_spectrum.h"

#include "../subghz_spectrum.h"
#include "../helpers/subghz_spectrum_worker.h"

#include <furi.h>
#include <gui/canvas.h>
#include <gui/elements.h>
#include <input/input.h>
#include <stdio.h>
#include <string.h>

#define RSSI_FLOOR SUBGHZ_SPECTRUM_RSSI_FLOOR
#define RSSI_CEIL  SUBGHZ_SPECTRUM_RSSI_CEIL

static void subghz_spectrum_format_mhz(uint32_t hz, char* out, size_t cap) {
    snprintf(
        out,
        cap,
        "%lu.%02lu",
        (unsigned long)(hz / 1000000UL),
        (unsigned long)((hz % 1000000UL) / 10000UL));
}

static float subghz_spectrum_norm(float rssi) {
    float n = (rssi - RSSI_FLOOR) / (RSSI_CEIL - RSSI_FLOOR);
    if(n < 0.0f) n = 0.0f;
    if(n > 1.0f) n = 1.0f;
    return n;
}

static int subghz_spectrum_draw_token(
    Canvas* canvas,
    int x,
    int y,
    const char* text,
    bool selected) {
    const int width = canvas_string_width(canvas, text);
    if(selected) {
        canvas_draw_box(canvas, x - 1, y - 1, width + 2, 10);
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_str_aligned(canvas, x, y, AlignLeft, AlignTop, text);
        canvas_set_color(canvas, ColorBlack);
    } else {
        canvas_draw_str_aligned(canvas, x, y, AlignLeft, AlignTop, text);
    }
    return x + width;
}

static void subghz_spectrum_draw_error(Canvas* canvas, const char* title, const char* reason) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 14, AlignCenter, AlignTop, title);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 30, AlignCenter, AlignTop, reason);
    elements_button_left(canvas, "Back");
}

static void subghz_spectrum_draw_callback(Canvas* canvas, void* _model) {
    SubGhzSpectrumModel* model = _model;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);

    if(!model->ram_ok) {
        subghz_spectrum_draw_error(
            canvas, "Not enough RAM", model->notice[0] ? model->notice : "Close apps, reopen");
        return;
    }

    if(!model->radio_ok) {
        subghz_spectrum_draw_error(
            canvas, "No CC1101", model->notice[0] ? model->notice : "No Sub-GHz module");
        return;
    }

    /* --- title row: name, peak level and live/paused badge --- */
    canvas_draw_str_aligned(canvas, 2, 0, AlignLeft, AlignTop, "RF SPEC");

    const char* badge = model->paused ? "PAUSE" : "LIVE";
    const int badge_w = canvas_string_width(canvas, badge) + 8;
    const int badge_x = 127 - badge_w;
    if(model->paused) {
        canvas_draw_rframe(canvas, badge_x, 0, badge_w, 9, 2);
        canvas_draw_str_aligned(
            canvas, badge_x + badge_w / 2, 1, AlignCenter, AlignTop, badge);
    } else {
        canvas_draw_box(canvas, badge_x, 0, badge_w, 9);
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_str_aligned(
            canvas, badge_x + badge_w / 2, 1, AlignCenter, AlignTop, badge);
        canvas_set_color(canvas, ColorBlack);
    }

    char peak_buf[16];
    bool has_level = false;
    float max_rssi = -127.0f;
    if(model->has_data && model->rssi && model->active_bins > 0) {
        for(uint8_t i = 0; i < model->active_bins; i++) {
            if(!has_level || model->rssi[i] > max_rssi) {
                max_rssi = model->rssi[i];
                has_level = true;
            }
        }
    }
    if(has_level && max_rssi > -120.0f) {
        snprintf(peak_buf, sizeof(peak_buf), "%ddB", (int)max_rssi);
    } else {
        snprintf(peak_buf, sizeof(peak_buf), "--dB");
    }
    const int peak_w = canvas_string_width(canvas, peak_buf);
    const int peak_x = badge_x - peak_w - 3;
    const int title_end = 2 + canvas_string_width(canvas, "RF SPEC") + 2;
    if(peak_x > title_end) {
        canvas_draw_str_aligned(canvas, peak_x, 0, AlignLeft, AlignTop, peak_buf);
    }

    /* --- settings row: selected field is inverted --- */
    char freq[32];
    char span[32];
    char step[32];
    snprintf(
        freq,
        sizeof(freq),
        "F%lu.%02lu",
        (unsigned long)(model->center / 1000000UL),
        (unsigned long)((model->center % 1000000UL) / 10000UL));
    snprintf(
        span,
        sizeof(span),
        "S%lu.%luM",
        (unsigned long)(model->span / 1000000UL),
        (unsigned long)((model->span % 1000000UL) / 100000UL));
    snprintf(
        step,
        sizeof(step),
        "St%luk",
        (unsigned long)((model->step + 500UL) / 1000UL));

    const int wf = canvas_string_width(canvas, freq);
    const int ws = canvas_string_width(canvas, span);
    const int wt = canvas_string_width(canvas, step);
    int gap = 4;
    int total = wf + ws + wt + gap * 2;
    if(total > 124) {
        gap = 2;
        total = wf + ws + wt + gap * 2;
    }
    if(total > 126) {
        gap = 1;
        total = wf + ws + wt + gap * 2;
    }
    int x = (total < 128) ? ((128 - total) / 2) : 1;
    x = subghz_spectrum_draw_token(
        canvas, x, 9, freq, model->field == SubGhzSpectrumFieldFreq);
    x += gap;
    x = subghz_spectrum_draw_token(
        canvas, x, 9, span, model->field == SubGhzSpectrumFieldSpan);
    x += gap;
    subghz_spectrum_draw_token(
        canvas, x, 9, step, model->field == SubGhzSpectrumFieldStep);

    /* --- spectrum plot with live trace and dotted peak-hold trace --- */
    canvas_draw_frame(canvas, 0, 18, 128, 24);

    if(model->has_data && model->rssi && model->peak && model->active_bins >= 2 &&
       model->active_bins <= SUBGHZ_SPECTRUM_MAX_BINS) {
        const int plot_x0 = 1;
        const int plot_x1 = 126;
        const int plot_top = 19;
        const int plot_bottom = 40;
        const int plot_w = plot_x1 - plot_x0;
        const int plot_h = plot_bottom - plot_top;
        const int bins = (int)model->active_bins;

        for(int i = 0; i < bins; i++) {
            const int px = plot_x0 + (i * plot_w) / (bins - 1);
            int y = plot_bottom - (int)(subghz_spectrum_norm(model->peak[i]) * plot_h);
            if(y < plot_top) y = plot_top;
            if(y > plot_bottom) y = plot_bottom;
            canvas_draw_dot(canvas, px, y);
        }

        int prev_x = plot_x0;
        int prev_y = plot_bottom;
        for(int i = 0; i < bins; i++) {
            const int px = plot_x0 + (i * plot_w) / (bins - 1);
            int y = plot_bottom - (int)(subghz_spectrum_norm(model->rssi[i]) * plot_h);
            if(y < plot_top) y = plot_top;
            if(y > plot_bottom) y = plot_bottom;
            if(i > 0) canvas_draw_line(canvas, prev_x, prev_y, px, y);
            prev_x = px;
            prev_y = y;
        }
    }

    /* --- frequency ticks along the baseline --- */
    char left[32];
    char middle[32];
    char right[32];
    subghz_spectrum_format_mhz(model->f_start, left, sizeof(left));
    subghz_spectrum_format_mhz(model->f_start + model->f_span / 2UL, middle, sizeof(middle));
    subghz_spectrum_format_mhz(model->f_start + model->f_span, right, sizeof(right));
    canvas_draw_str_aligned(canvas, 1, 42, AlignLeft, AlignTop, left);
    canvas_draw_str_aligned(canvas, 64, 42, AlignCenter, AlignTop, middle);
    canvas_draw_str_aligned(canvas, 127, 42, AlignRight, AlignTop, right);

    /* --- controls --- */
    canvas_set_font(canvas, FontSecondary);
    elements_button_left(canvas, "Field");
    elements_button_center(canvas, model->paused ? "Restart" : "Pause");
    elements_button_right(canvas, "Value");
}

static bool subghz_spectrum_input_callback(InputEvent* event, void* context) {
    SubGhzSpectrum* instance = context;
    furi_assert(instance);

    // Back is left to the ViewDispatcher/SceneManager so the scene closes.
    if(event->key == InputKeyBack) return false;

    if(event->key == InputKeyOk) {
        if(event->type == InputTypeShort) {
            subghz_spectrum_toggle_pause(instance);
            return true;
        }
        return false;
    }

    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return false;

    if(event->key == InputKeyLeft || event->key == InputKeyRight) {
        subghz_spectrum_next_field(instance, event->key == InputKeyRight ? 1 : -1);
        return true;
    }

    if(event->key == InputKeyUp || event->key == InputKeyDown) {
        subghz_spectrum_change_value(instance, event->key == InputKeyUp ? 1 : -1);
        return true;
    }

    return false;
}

View* subghz_spectrum_view_alloc(void) {
    View* view = view_alloc();
    view_allocate_model(view, ViewModelTypeLocking, sizeof(SubGhzSpectrumModel));
    view_set_draw_callback(view, subghz_spectrum_draw_callback);
    view_set_input_callback(view, subghz_spectrum_input_callback);
    return view;
}

void subghz_spectrum_view_free(View* view) {
    furi_assert(view);
    view_free(view);
}
