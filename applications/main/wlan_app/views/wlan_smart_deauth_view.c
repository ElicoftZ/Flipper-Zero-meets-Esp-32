#include "wlan_smart_deauth_view.h"
#include "../wlan_smart_deauth.h"
#include "wlan_view_common.h"
#include "wlan_view_events.h"

#include <gui/canvas.h>
#include <gui/elements.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>
#include <stdio.h>
#include <string.h>

/*
 * Live Smart Deauth screen.
 * Ported from Sor3nt v2.0.0's Smart Deauth, extended with the selected
 * AP/clients, reason code and burst/continuous timing (GPL-3.0).
 */

static void sd_view_fit(
    Canvas* canvas,
    char* out,
    size_t out_size,
    const char* in,
    uint8_t max_width) {
    if(!in) in = "";
    size_t len = strlen(in);
    if(len >= out_size) len = out_size - 1;
    memcpy(out, in, len);
    out[len] = '\0';
    while(len > 0 && canvas_string_width(canvas, out) > max_width) {
        out[--len] = '\0';
    }
}

static void wlan_smart_deauth_view_draw_callback(Canvas* canvas, void* _model) {
    WlanSmartDeauthViewModel* m = _model;
    canvas_clear(canvas);
    wlan_view_draw_header(canvas, "Smart Deauth");

    canvas_set_font(canvas, FontSecondary);
    char src[64];
    char buf[64];

    const char* ssid = m->ssid[0] ? m->ssid : "(no AP)";
    snprintf(src, sizeof(src), "%s  ch%u", ssid, (unsigned)m->channel);
    sd_view_fit(canvas, buf, sizeof(buf), src, 124);
    canvas_draw_str_aligned(canvas, 64, 20, AlignCenter, AlignBottom, buf);

    if(m->mode == WlanSmartDeauthModeTargeted) {
        snprintf(
            src,
            sizeof(src),
            "Targeted %uc  r%u",
            (unsigned)m->clients,
            (unsigned)m->reason_code);
    } else {
        snprintf(src, sizeof(src), "Broadcast  r%u", (unsigned)m->reason_code);
    }
    sd_view_fit(canvas, buf, sizeof(buf), src, 124);
    canvas_draw_str_aligned(canvas, 64, 29, AlignCenter, AlignBottom, buf);

    snprintf(
        src,
        sizeof(src),
        "%s  F:%lu",
        (m->timing == WlanSmartDeauthTimingBurst) ? "Burst" : "Continuous",
        (unsigned long)m->frames);
    sd_view_fit(canvas, buf, sizeof(buf), src, 124);
    canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignBottom, buf);

    const char* status = wlan_smart_deauth_status_name(m->status);
    if(m->status == WlanSmartDeauthStatusIdle && m->running) {
        status = "Running";
    } else if(m->status == WlanSmartDeauthStatusRunning && !m->running) {
        status = "Stopped";
    }
    sd_view_fit(canvas, buf, sizeof(buf), status, 124);
    canvas_draw_str_aligned(canvas, 64, 48, AlignCenter, AlignBottom, buf);

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, 62, "BACK");
    elements_button_center(canvas, m->running ? "Stop" : "Start");
}

static bool wlan_smart_deauth_view_input_callback(InputEvent* event, void* context) {
    ViewDispatcher* vd = context;
    if(event->type == InputTypeShort && event->key == InputKeyOk) {
        view_dispatcher_send_custom_event(vd, WlanAppCustomEventSmartDeauthToggle);
        return true;
    }
    return false;
}

View* wlan_smart_deauth_view_alloc(void) {
    View* view = view_alloc();
    view_allocate_model(view, ViewModelTypeLocking, sizeof(WlanSmartDeauthViewModel));
    view_set_draw_callback(view, wlan_smart_deauth_view_draw_callback);
    view_set_input_callback(view, wlan_smart_deauth_view_input_callback);
    return view;
}

void wlan_smart_deauth_view_free(View* view) {
    view_free(view);
}
