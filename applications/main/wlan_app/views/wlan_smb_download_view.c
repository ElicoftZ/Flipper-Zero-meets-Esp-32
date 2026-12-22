#include "wlan_smb_download_view.h"

#include <gui/canvas.h>
#include <gui/elements.h>
#include <stdio.h>
#include <string.h>

static const char* smb_dl_tail_for_width(Canvas* canvas, const char* text, uint16_t max_w) {
    if(!text || !text[0]) return "";
    while(*text && canvas_string_width(canvas, text) > max_w) text++;
    return text;
}

static void smb_dl_fmt_bytes(uint64_t b, char* out, size_t sz) {
    if(b >= 1024ULL * 1024ULL) {
        uint64_t whole = b / (1024ULL * 1024ULL);
        uint64_t frac = ((b % (1024ULL * 1024ULL)) * 10ULL) / (1024ULL * 1024ULL);
        snprintf(out, sz, "%lu.%lu MB", (unsigned long)whole, (unsigned long)frac);
    } else if(b >= 1024ULL) {
        snprintf(out, sz, "%lu KB", (unsigned long)(b / 1024ULL));
    } else {
        snprintf(out, sz, "%lu B", (unsigned long)b);
    }
}

static void wlan_smb_download_view_draw_callback(Canvas* canvas, void* _model) {
    WlanSmbDownloadViewModel* m = _model;
    canvas_clear(canvas);

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 10, AlignCenter, AlignBottom, "SMB DOWNLOAD");
    canvas_draw_line(canvas, 0, 13, 127, 13);

    canvas_set_font(canvas, FontSecondary);

    // Destination: show the tail so the path stays visible on 128 px.
    canvas_draw_str(canvas, 2, 23, "To");
    const char* dest = smb_dl_tail_for_width(canvas, m->dest, 110);
    canvas_draw_str(canvas, 16, 23, dest);

    // Current remote file.
    const char* file = m->file[0] ? smb_dl_tail_for_width(canvas, m->file, 124) : " ";
    canvas_draw_str(canvas, 2, 34, file);

    // Progress: files + bytes (total bytes are not known for recursive trees).
    char bytes[24];
    smb_dl_fmt_bytes(m->bytes_done, bytes, sizeof(bytes));
    char line[48];
    snprintf(
        line,
        sizeof(line),
        "%lu file%s  %s",
        (unsigned long)m->files_done,
        m->files_done == 1 ? "" : "s",
        bytes);
    canvas_draw_str(canvas, 2, 45, line);

    const char* status = m->status[0] ? smb_dl_tail_for_width(canvas, m->status, 124) : "";
    canvas_draw_str(canvas, 2, 55, status);

    canvas_draw_str_aligned(
        canvas, 64, 63, AlignCenter, AlignBottom, m->running ? "BACK: cancel" : "BACK: return");
}

View* wlan_smb_download_view_alloc(void) {
    View* view = view_alloc();
    view_allocate_model(view, ViewModelTypeLocking, sizeof(WlanSmbDownloadViewModel));
    view_set_draw_callback(view, wlan_smb_download_view_draw_callback);
    return view;
}

void wlan_smb_download_view_free(View* view) {
    view_free(view);
}

void wlan_smb_download_view_update(
    View* view,
    const char* dest,
    const char* file,
    const char* status,
    uint32_t files_done,
    uint64_t bytes_done,
    bool running) {
    WlanSmbDownloadViewModel* m = view_get_model(view);
    strncpy(m->dest, dest ? dest : "", sizeof(m->dest) - 1);
    m->dest[sizeof(m->dest) - 1] = '\0';
    strncpy(m->file, file ? file : "", sizeof(m->file) - 1);
    m->file[sizeof(m->file) - 1] = '\0';
    strncpy(m->status, status ? status : "", sizeof(m->status) - 1);
    m->status[sizeof(m->status) - 1] = '\0';
    m->files_done = files_done;
    m->bytes_done = bytes_done;
    m->running = running;
    view_commit_model(view, true);
}
