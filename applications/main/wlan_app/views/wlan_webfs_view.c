#include "wlan_webfs_view.h"

#include <gui/canvas.h>
#include <gui/elements.h>
#include <stdio.h>
#include <string.h>

static void copy_text(char* dst, size_t dst_size, const char* src) {
    if(!dst || dst_size == 0) return;
    if(!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if(n >= dst_size) n = dst_size - 1;
    if(n) memcpy(dst, src, n);
    dst[n] = '\0';
}

static void copy_ssid(char* dst, size_t dst_size, const char* src) {
    if(!dst || dst_size == 0) return;
    if(!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    size_t max = dst_size - 1;
    if(n <= max) {
        memcpy(dst, src, n + 1);
    } else if(max >= 3) {
        memcpy(dst, src, max - 2);
        dst[max - 2] = '.';
        dst[max - 1] = '.';
        dst[max] = '\0';
    } else {
        memcpy(dst, src, max);
        dst[max] = '\0';
    }
}

static void wlan_webfs_view_draw_callback(Canvas* canvas, void* _model) {
    WlanWebFsViewModel* m = _model;
    canvas_clear(canvas);

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 0, AlignCenter, AlignTop, "Web-Filesystem");
    canvas_draw_line(canvas, 0, 9, 127, 9);

    canvas_set_font(canvas, FontSecondary);
    char line[40];
    snprintf(
        line,
        sizeof(line),
        "%s: %s",
        m->ap ? "AP" : "WiFi",
        m->ssid[0] ? m->ssid : "-");
    canvas_draw_str_aligned(canvas, 64, 11, AlignCenter, AlignTop, line);

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(
        canvas, 64, 19, AlignCenter, AlignTop, m->url[0] ? m->url : "http://0.0.0.0");

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(
        canvas, 64, 29, AlignCenter, AlignTop, m->status[0] ? m->status : "");

    if(m->progress_visible) {
        char pbuf[12];
        snprintf(pbuf, sizeof(pbuf), "%u%%", (unsigned)m->percent);
        float p = m->percent > 100 ? 1.0f : (float)m->percent / 100.0f;
        elements_progress_bar_with_text(canvas, 4, 38, 120, p, pbuf);
    } else if(m->error[0]) {
        canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignTop, m->error);
    }

    if(m->ap) {
        snprintf(line, sizeof(line), "Clients: %u", (unsigned)m->clients);
    } else {
        strcpy(line, "WiFi mode");
    }
    canvas_draw_str_aligned(canvas, 2, 55, AlignLeft, AlignTop, line);
    canvas_draw_str_aligned(
        canvas, 126, 55, AlignRight, AlignTop, m->running ? "BACK stop" : "BACK exit");
}

View* wlan_webfs_view_alloc(void) {
    View* view = view_alloc();
    view_allocate_model(view, ViewModelTypeLocking, sizeof(WlanWebFsViewModel));
    view_set_draw_callback(view, wlan_webfs_view_draw_callback);
    with_view_model(view, WlanWebFsViewModel * m, { memset(m, 0, sizeof(*m)); }, true);
    return view;
}

void wlan_webfs_view_free(View* view) {
    if(view) view_free(view);
}

void wlan_webfs_view_update(
    View* view,
    const char* ssid,
    const char* url,
    const char* status,
    const char* error,
    uint8_t percent,
    uint8_t clients,
    bool running,
    bool ap,
    bool progress_visible) {
    if(!view) return;
    with_view_model(
        view,
        WlanWebFsViewModel * m,
        {
            copy_ssid(m->ssid, sizeof(m->ssid), ssid);
            copy_text(m->url, sizeof(m->url), url);
            copy_text(m->status, sizeof(m->status), status);
            copy_text(m->error, sizeof(m->error), error);
            m->percent = percent > 100 ? 100 : percent;
            m->clients = clients;
            m->running = running;
            m->ap = ap;
            m->progress_visible = progress_visible && error && !error[0];
        },
        true);
}
