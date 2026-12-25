#include "streaming.h"
#include "streaming_storage.h"
#include "streaming_audio.h"
#include "streaming_video.h"
#include "streaming_mp4.h"
#include "streaming_cast_ui.h"
#include "../wlan_app/wlan_hal.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <gui/elements.h>
#include <input/input.h>
#include <dialogs/dialogs.h>

#include <furi_hal_memory.h>

#define TAG STREAMING_TAG

#define BROWSER_VISIBLE_ROWS 4
#define BROWSER_ROW_H        13
#define BROWSER_ROW_X_PAD    4
#define BROWSER_ROW_Y_TOP    14
#define QUEUE_VISIBLE_ROWS   4
#define QUEUE_ROW_H          13

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static void app_set_notice(StreamingApp* app, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(app->notice, sizeof(app->notice), fmt, args);
    va_end(args);
}

static void app_clear_notice(StreamingApp* app) {
    app->notice[0] = '\0';
}

static void app_format_mmss(uint32_t ms, char* out, size_t out_size) {
    uint32_t total = ms / 1000;
    snprintf(
        out,
        out_size,
        "%02lu:%02lu",
        (unsigned long)(total / 60),
        (unsigned long)(total % 60));
}

static void app_trim_extension(const char* name, char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    snprintf(out, out_size, "%s", name ? name : "");
    size_t len = strlen(out);
    if(len >= 4 && out[len - 4] == '.') {
        out[len - 4] = '\0';
    }
}

/* Copy at most max_chars bytes into out and append ".." when truncated. */
static void app_clip_text(
    const char* src,
    char* out,
    size_t out_size,
    size_t max_chars) {
    if(!out || out_size == 0) return;
    if(!src) src = "";
    size_t len = strlen(src);
    if(max_chars + 1 >= out_size) max_chars = out_size > 1 ? out_size - 1 : 0;
    if(len <= max_chars) {
        snprintf(out, out_size, "%s", src);
        return;
    }
    size_t copy = max_chars;
    if(copy > 1) copy -= 2;
    memcpy(out, src, copy);
    out[copy] = '.';
    out[copy + 1] = '.';
    out[copy + 2] = '\0';
}

static bool app_have_playback_ram(StreamingApp* app) {
    const FuriHalMemoryFootprint footprint = {
        .name = "streaming-play",
        .sram_bytes = furi_hal_internal_budget(
            STREAMING_PLAY_MIN_FREE_INTERNAL, STREAMING_PLAY_PSRAM_MIN_FREE_INTERNAL),
        .sram_largest = furi_hal_internal_budget(
            STREAMING_PLAY_MIN_LARGEST_INTERNAL, STREAMING_PLAY_PSRAM_MIN_LARGEST_INTERNAL),
    };
    FuriHalMemoryFootprintResult result;
    const bool ok = furi_hal_memory_footprint_check(&footprint, &result);
    if(!ok) {
        app_set_notice(
            app,
            "RAM %u/%u need %u/%u",
            (unsigned)(result.sram_free / 1024),
            (unsigned)(result.sram_largest / 1024),
            (unsigned)(result.sram_required / 1024),
            (unsigned)(result.sram_largest_required / 1024));
    }
    return ok;
}

static const char* app_video_error_text(StreamingVideoError err) {
    switch(err) {
    case StreamingVideoErrorRead:
        return "Video read error";
    case StreamingVideoErrorDecode:
        return "Video decode error";
    case StreamingVideoErrorUnsupported:
        return "Video format unsupported";
    case StreamingVideoErrorNoMemory:
        return "Not enough RAM for video";
    case StreamingVideoErrorLargeNal:
        return "Video frame too large";
    case StreamingVideoErrorNoData:
        return "No video data";
    default:
        return "Video error";
    }
}

/* ------------------------------------------------------------------------- */
/* Browser                                                                   */
/* ------------------------------------------------------------------------- */

static void app_refresh_browser(StreamingApp* app) {
    int count = streaming_storage_scan(
        app->storage, app->dir, app->entries, STREAMING_BROWSER_MAX);
    if(count < 0) {
        if(streaming_storage_is_root(app->dir)) {
            app->entry_count = 0;
            app_set_notice(app, "No SD card");
            return;
        }
        /* The folder disappeared: return to its parent and rescan. */
        char parent[STREAMING_DIR_MAX];
        if(streaming_storage_parent(app->dir, parent, sizeof(parent))) {
            snprintf(app->dir, sizeof(app->dir), "%s", parent);
            app_refresh_browser(app);
            return;
        }
        app->entry_count = 0;
        app_set_notice(app, "Cannot open folder");
        return;
    }

    app->entry_count = count;
    app->entry_selected = 0;
    app->entry_top = 0;
    if(count == 0) {
        if(streaming_storage_is_root(app->dir)) {
            app_set_notice(app, "No .mp3 or .mp4 files on SD");
        } else {
            app_set_notice(app, "No .mp3 or .mp4 files here");
        }
    } else {
        app_clear_notice(app);
    }
}

/* ------------------------------------------------------------------------- */
/* Playback                                                                  */
/* ------------------------------------------------------------------------- */

static void app_stop_playback(StreamingApp* app) {
    streaming_video_stop();
    streaming_audio_stop();
    if(app->mp4) {
        streaming_mp4_close(app->mp4);
        app->mp4 = NULL;
    }
    app->state = StreamingStateIdle;
    app->has_audio = false;
    app->ended = false;
    app->video_seq = 0;
    wlan_hal_heap_trace(TAG, "Stream", "play stop");
}

static void app_play_queue_index(StreamingApp* app, int32_t index) {
    if(!app->queue || index < 0 || index >= (int32_t)app->queue->count) return;

    app_stop_playback(app);
    app_clear_notice(app);

    app->queue->current = (uint8_t)index;
    char path[STREAMING_PATH_MAX];
    if(!streaming_queue_path(app->queue, (uint8_t)index, path, sizeof(path))) {
        app_set_notice(app, "Cannot build file path");
        return;
    }

    const char* name = app->queue->names[index];
    app_trim_extension(name, app->title, sizeof(app->title));
    app->elapsed_ms = 0;
    app->duration_ms = 0;
    app->video_seq = 0;
    memset(app->video_frame, 0, sizeof(app->video_frame));
    app->state = StreamingStateIdle;
    app->view = StreamingViewPlayer;
    app->ended = false;

    StreamingKind kind = StreamingKindAudio;
    if(!streaming_storage_kind_of(name, &kind)) {
        app_set_notice(app, "Unsupported file type");
        return;
    }
    app->playing_kind = kind;

    if(!app_have_playback_ram(app)) return;

    if(kind == StreamingKindAudio) {
        char reason[48] = {0};
        if(!streaming_audio_start_file(path, reason, sizeof(reason))) {
            app_set_notice(app, "%s", reason[0] ? reason : "Cannot play file");
            return;
        }
        app->has_audio = true;
        streaming_audio_set_volume(app->volume);
        app->state = StreamingStatePlaying;
        wlan_hal_heap_trace(TAG, "Stream", "play start");
        return;
    }

    /* .mp4: open the container and play its H.264 video and/or MP3 audio. */
    char reason[48] = {0};
    StreamingMp4* mp4 = streaming_mp4_open(path, reason, sizeof(reason));
    if(!mp4) {
        app_set_notice(app, "%s", reason[0] ? reason : "Cannot open MP4");
        return;
    }
    app->mp4 = mp4;

    const Mp4Track* at = streaming_mp4_audio(mp4);
    const Mp4Track* vt = streaming_mp4_video(mp4);
    const bool audio_mp3 = at && at->present && at->codec == Mp4CodecMp3;
    const bool audio_present = at && at->present;
    const bool video_h264 = vt && vt->present && vt->codec == Mp4CodecH264;

    app->duration_ms = streaming_mp4_duration_ms(mp4);

    /* Start the MP3 audio first so the video heap gate sees the heap left
     * after the audio buffers (and so a video failure still leaves sound
     * playing when the MP4 has an MP3 track). */
    bool audio_ok = false;
    char audio_reason[48] = {0};
    if(audio_mp3) {
        uint32_t adur = at->duration_ms ? at->duration_ms : app->duration_ms;
        if(streaming_audio_start_mp4(mp4, 0, adur, audio_reason, sizeof(audio_reason))) {
            audio_ok = true;
            app->has_audio = true;
            streaming_audio_set_volume(app->volume);
        }
    }

    bool video_ok = false;
    char video_reason[48] = {0};
    if(video_h264) {
        if(streaming_video_start(mp4, 0, video_reason, sizeof(video_reason))) {
            video_ok = true;
        }
    }

    if(video_ok || audio_ok) {
        app->state = StreamingStatePlaying;
        wlan_hal_heap_trace(TAG, "Stream", "play start");
        if(audio_ok && (!vt || !vt->present)) {
            /* Audio-only MP4: use the music screen (progress + pause). */
            app->playing_kind = StreamingKindAudio;
        }
        if(!video_ok && video_h264) {
            app_set_notice(app, "%s", video_reason[0] ? video_reason : "Video failed");
        } else if(video_ok && audio_present && !audio_ok) {
            if(at && at->codec == Mp4CodecAac) {
                app_set_notice(app, "AAC audio: video is silent");
            } else if(audio_reason[0]) {
                app_set_notice(app, "%s", audio_reason);
            } else {
                app_set_notice(app, "No audio track");
            }
        } else if(!vt || !vt->present) {
            /* Audio-only .mp4 (e.g. .m4a-style): no notice needed. */
        } else if(!video_h264) {
            app_set_notice(app, "Video is not H.264");
        }
        return;
    }

    if(video_h264) {
        app_set_notice(app, "%s", video_reason[0] ? video_reason : "Video failed");
    } else if(audio_present && at && at->codec == Mp4CodecAac) {
        app_set_notice(app, "AAC audio unsupported");
    } else if(vt && vt->present && !video_h264) {
        app_set_notice(app, "Video is not H.264");
    } else if(audio_reason[0]) {
        app_set_notice(app, "%s", audio_reason);
    } else {
        app_set_notice(app, "No playable track");
    }
}

static void app_toggle_pause(StreamingApp* app) {
    if(app->state == StreamingStatePlaying) {
        if(app->has_audio) streaming_audio_pause();
        if(streaming_video_is_active()) streaming_video_pause();
        app->state = StreamingStatePaused;
    } else if(app->state == StreamingStatePaused) {
        if(app->has_audio) streaming_audio_resume();
        if(streaming_video_is_active()) streaming_video_resume();
        app->state = StreamingStatePlaying;
    } else {
        /* Replay the current queue entry after an end or a failed start. */
        if(app->queue && app->queue->count > 0) {
            app_play_queue_index(app, app->queue->current);
        }
    }
}

static void app_seek(StreamingApp* app, int32_t delta_ms) {
    if(app->state == StreamingStateIdle) return;
    int64_t target = (int64_t)app->elapsed_ms + delta_ms;
    if(target < 0) target = 0;
    if(app->duration_ms > 0 && target > (int64_t)app->duration_ms) {
        target = app->duration_ms;
    }
    if(app->has_audio) streaming_audio_seek((uint32_t)target);
    if(streaming_video_is_active()) streaming_video_seek((uint32_t)target);
    app->elapsed_ms = (uint32_t)target;
}

static void app_volume_step(StreamingApp* app, int delta) {
    int v = (int)app->volume + delta;
    if(v < 0) v = 0;
    if(v > 100) v = 100;
    app->volume = (uint8_t)v;
    if(app->has_audio) streaming_audio_set_volume(app->volume);
}

/* Called from the 10 Hz tick while the app mutex is held. Returns true when
 * the screen should be repainted. */
static bool app_tick(StreamingApp* app) {
    if(app->view == StreamingViewCast) {
        return streaming_cast_ui_tick(app);
    }
    if(app->view != StreamingViewPlayer) return false;
    bool dirty = false;

    if(app->state == StreamingStateIdle && !streaming_video_is_active() &&
       !streaming_audio_is_active()) {
        return false;
    }

    /* Video frame / async errors. */
    uint8_t frame[STREAM_VIDEO_XBM_BYTES];
    if(streaming_video_take_frame(frame, &app->video_seq)) {
        memcpy(app->video_frame, frame, sizeof(app->video_frame));
        dirty = true;
    }

    StreamingVideoError verr = streaming_video_get_error();
    if(verr != StreamingVideoErrorNone) {
        app_set_notice(app, "%s", app_video_error_text(verr));
        uint32_t vel = 0, vdur = 0;
        streaming_video_get_progress(&vel, &vdur);
        if(vdur > 0) app->duration_ms = vdur;
        if(!app->has_audio) {
            app->elapsed_ms = vel;
            app->state = StreamingStateIdle;
        }
        streaming_video_stop();
        dirty = true;
    }

    /* Progress: the audio clock is the master when an MP3 track is playing. */
    uint32_t prev_elapsed = app->elapsed_ms;
    uint32_t prev_duration = app->duration_ms;
    if(app->has_audio) {
        uint32_t el = 0, dur = 0;
        streaming_audio_get_progress(&el, &dur);
        app->elapsed_ms = el;
        if(dur > 0) app->duration_ms = dur;
    } else if(streaming_video_is_active() || streaming_video_ended()) {
        uint32_t el = 0, dur = 0;
        streaming_video_get_progress(&el, &dur);
        if(app->state != StreamingStateIdle || el == 0) app->elapsed_ms = el;
        if(dur > 0) app->duration_ms = dur;
    }

    bool audio_ended = app->has_audio && streaming_audio_ended();
    bool video_ended = streaming_video_ended();
    bool video_active = streaming_video_is_active();
    bool finished = false;
    if(app->has_audio) {
        /* Wait for the video track to finish too so the last frames of an
         * MP4 are not cut off when its audio track ends a moment first. */
        finished = audio_ended && !streaming_video_is_active();
    } else if(!video_active && video_ended) {
        finished = true;
    }

    if(finished && !app->ended) {
        app->ended = true;
        if(app->queue && app->queue->current + 1 < app->queue->count) {
            app_play_queue_index(app, app->queue->current + 1);
            return true;
        }
        /* Last item: stop the decoders and leave the last video frame /
         * progress bar on screen in the Stopped state. */
        streaming_video_stop();
        streaming_audio_stop();
        if(app->mp4) {
            streaming_mp4_close(app->mp4);
            app->mp4 = NULL;
        }
        app->has_audio = false;
        app->state = StreamingStateIdle;
        if(app->duration_ms > 0) app->elapsed_ms = app->duration_ms;
        dirty = true;
    }

    if(app->elapsed_ms != prev_elapsed || app->duration_ms != prev_duration) dirty = true;
    return dirty;
}

/* ------------------------------------------------------------------------- */
/* Rendering                                                                 */
/* ------------------------------------------------------------------------- */

static void app_render_browser(Canvas* canvas, StreamingApp* app) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "Streaming");
    canvas_draw_line(canvas, 0, 12, 127, 12);
    if(app->entry_count > 0) {
        /* Hold OK on a file opens the network cast flow. */
        canvas_set_font(canvas, FontKeyboard);
        canvas_draw_str_aligned(canvas, 126, 10, AlignRight, AlignBottom, "hold OK: cast");
    }

    canvas_set_font(canvas, FontSecondary);
    if(app->entry_count <= 0) {
        if(app->notice[0]) {
            char line[32];
            app_clip_text(app->notice, line, sizeof(line), 21);
            canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignCenter, line);
        } else {
            canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignCenter, "No tracks");
        }
        if(streaming_storage_is_root(app->dir)) {
            canvas_draw_str_aligned(canvas, 64, 44, AlignCenter, AlignCenter, STREAMING_ROOT);
        }
        elements_button_left(canvas, "Back");
        return;
    }

    int32_t top = app->entry_top;
    if(app->entry_selected < top) top = app->entry_selected;
    if(app->entry_selected >= top + BROWSER_VISIBLE_ROWS) {
        top = app->entry_selected - BROWSER_VISIBLE_ROWS + 1;
    }
    if(top < 0) top = 0;
    int32_t max_top = app->entry_count - BROWSER_VISIBLE_ROWS;
    if(max_top < 0) max_top = 0;
    if(top > max_top) top = max_top;
    app->entry_top = top;

    int32_t end = top + BROWSER_VISIBLE_ROWS;
    if(end > app->entry_count) end = app->entry_count;

    for(int32_t i = top; i < end; i++) {
        int32_t row = i - top;
        int32_t y = BROWSER_ROW_Y_TOP + row * BROWSER_ROW_H;
        bool selected = (i == app->entry_selected);
        if(selected) {
            canvas_draw_box(canvas, 0, y - 1, 128, BROWSER_ROW_H);
            canvas_invert_color(canvas);
        }
        char text[STREAMING_NAME_MAX + 8];
        const StreamingEntry* e = &app->entries[i];
        if(e->is_dir) {
            snprintf(text, sizeof(text), "%s/", e->name);
        } else {
            snprintf(text, sizeof(text), "%s", e->name);
        }
        char clipped[32];
        app_clip_text(text, clipped, sizeof(clipped), 20);
        canvas_draw_str(canvas, BROWSER_ROW_X_PAD, y + 9, clipped);
        if(selected) canvas_invert_color(canvas);
    }
}

static void app_render_queue(Canvas* canvas, StreamingApp* app) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "Playlist");
    canvas_draw_line(canvas, 0, 12, 127, 12);

    canvas_set_font(canvas, FontSecondary);
    if(!app->queue || app->queue->count == 0) {
        canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignCenter, "Queue empty");
        elements_button_left(canvas, "Back");
        return;
    }

    int32_t selected = app->queue_selected;
    int32_t top = app->queue_top;
    if(selected < top) top = selected;
    if(selected >= top + QUEUE_VISIBLE_ROWS) top = selected - QUEUE_VISIBLE_ROWS + 1;
    if(top < 0) top = 0;
    int32_t max_top = (int32_t)app->queue->count - QUEUE_VISIBLE_ROWS;
    if(max_top < 0) max_top = 0;
    if(top > max_top) top = max_top;
    app->queue_top = top;

    int32_t end = top + QUEUE_VISIBLE_ROWS;
    if(end > app->queue->count) end = app->queue->count;

    for(int32_t i = top; i < end; i++) {
        int32_t row = i - top;
        int32_t y = BROWSER_ROW_Y_TOP + row * QUEUE_ROW_H;
        bool current = (i == app->queue->current);
        bool sel = (i == selected);
        if(sel) {
            canvas_draw_box(canvas, 0, y - 1, 128, QUEUE_ROW_H);
            canvas_invert_color(canvas);
        }
        char base[STREAMING_NAME_MAX];
        app_trim_extension(app->queue->names[i], base, sizeof(base));
        char clipped_base[24];
        app_clip_text(base, clipped_base, sizeof(clipped_base), 18);
        char text[48];
        snprintf(
            text,
            sizeof(text),
            "%c%u %s",
            current ? '>' : ' ',
            (unsigned)(i + 1),
            clipped_base);
        char clipped[32];
        app_clip_text(text, clipped, sizeof(clipped), 20);
        canvas_draw_str(canvas, BROWSER_ROW_X_PAD, y + 9, clipped);
        if(sel) canvas_invert_color(canvas);
    }
}

static void app_render_music(Canvas* canvas, StreamingApp* app) {
    canvas_set_font(canvas, FontPrimary);
    char title[32];
    app_clip_text(app->title[0] ? app->title : "-", title, sizeof(title), 21);
    canvas_draw_str(canvas, 2, 10, title);
    canvas_draw_line(canvas, 0, 12, 127, 12);

    canvas_set_font(canvas, FontSecondary);
    char elapsed[12], total[12];
    app_format_mmss(app->elapsed_ms, elapsed, sizeof(elapsed));
    if(app->duration_ms > 0) {
        app_format_mmss(app->duration_ms, total, sizeof(total));
    } else {
        snprintf(total, sizeof(total), "--:--");
    }
    canvas_draw_str(canvas, 2, 25, elapsed);
    canvas_draw_str_aligned(canvas, 126, 25, AlignRight, AlignBottom, total);

    int32_t bar_y = 28;
    int32_t bar_w = 124;
    canvas_draw_frame(canvas, 2, bar_y, bar_w, 6);
    if(app->duration_ms > 0) {
        uint32_t fill =
            (uint32_t)(((uint64_t)app->elapsed_ms * (uint32_t)(bar_w - 2)) / app->duration_ms);
        if(fill > (uint32_t)(bar_w - 2)) fill = bar_w - 2;
        canvas_draw_box(canvas, 3, bar_y + 1, (int32_t)fill, 4);
    }

    const char* status = (app->state == StreamingStatePlaying) ? "Playing" :
                         (app->state == StreamingStatePaused)  ? "Paused" :
                                                                 "Stopped";
    if(app->notice[0]) {
        char line[32];
        app_clip_text(app->notice, line, sizeof(line), 21);
        canvas_draw_str_aligned(canvas, 64, 42, AlignCenter, AlignCenter, line);
    } else {
        canvas_draw_str(canvas, 2, 43, status);
        char vol[20];
        snprintf(vol, sizeof(vol), "Vol %u%%", (unsigned)app->volume);
        canvas_draw_str_aligned(canvas, 126, 43, AlignRight, AlignBottom, vol);
        if(app->queue && app->queue->count > 1) {
            char pos[24];
            snprintf(
                pos,
                sizeof(pos),
                "%u/%u",
                (unsigned)(app->queue->current + 1),
                (unsigned)app->queue->count);
            canvas_draw_str_aligned(canvas, 64, 43, AlignCenter, AlignBottom, pos);
        }
    }

    elements_button_left(canvas, "<5s");
    elements_button_center(canvas, app->state == StreamingStatePlaying ? "Pause" : "Play");
    elements_button_right(canvas, "+5s");
}

static void app_render_video(Canvas* canvas, StreamingApp* app) {
    /* 128x50 video area at the top; the 14 px strip below shows the
     * progress bar and status. */
    bool have_frame = app->video_seq > 0;
    if(have_frame) {
        canvas_draw_xbm(canvas, 0, 0, STREAM_VIDEO_W, STREAM_VIDEO_H, app->video_frame);
    } else {
        canvas_set_font(canvas, FontSecondary);
        char title[32];
        app_clip_text(app->title[0] ? app->title : "Video", title, sizeof(title), 21);
        canvas_draw_str_aligned(canvas, 64, 16, AlignCenter, AlignCenter, title);
        if(app->notice[0]) {
            char line[32];
            app_clip_text(app->notice, line, sizeof(line), 21);
            canvas_draw_str_aligned(canvas, 64, 31, AlignCenter, AlignCenter, line);
        } else {
            canvas_draw_str_aligned(canvas, 64, 31, AlignCenter, AlignCenter, "Starting video...");
        }
    }

    canvas_set_font(canvas, FontSecondary);
    int32_t bar_y = STREAM_VIDEO_H + 1;
    int32_t bar_w = 124;
    canvas_draw_frame(canvas, 2, bar_y, bar_w, 4);
    if(app->duration_ms > 0) {
        uint32_t fill =
            (uint32_t)(((uint64_t)app->elapsed_ms * (uint32_t)(bar_w - 2)) / app->duration_ms);
        if(fill > (uint32_t)(bar_w - 2)) fill = bar_w - 2;
        canvas_draw_box(canvas, 3, bar_y + 1, (int32_t)fill, 2);
    }

    char elapsed[12], total[12];
    app_format_mmss(app->elapsed_ms, elapsed, sizeof(elapsed));
    if(app->duration_ms > 0) {
        app_format_mmss(app->duration_ms, total, sizeof(total));
    } else {
        snprintf(total, sizeof(total), "--:--");
    }
    char time_text[28];
    snprintf(time_text, sizeof(time_text), "%s/%s", elapsed, total);
    canvas_draw_str(canvas, 2, 62, time_text);

    if(app->notice[0] && have_frame) {
        char line[32];
        app_clip_text(app->notice, line, sizeof(line), 15);
        canvas_draw_str_aligned(canvas, 126, 62, AlignRight, AlignBottom, line);
    } else {
        const char* status = (app->state == StreamingStatePlaying) ? "Playing" :
                             (app->state == StreamingStatePaused)  ? "Paused" :
                                                                     "Stopped";
        canvas_draw_str_aligned(canvas, 126, 62, AlignRight, AlignBottom, status);
    }
}

static void app_render_callback(Canvas* canvas, void* context) {
    StreamingApp* app = context;
    if(furi_mutex_acquire(app->mutex, 100) != FuriStatusOk) return;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    switch(app->view) {
    case StreamingViewBrowser:
        app_render_browser(canvas, app);
        break;
    case StreamingViewQueue:
        app_render_queue(canvas, app);
        break;
    case StreamingViewCast:
        streaming_cast_ui_render(canvas, app);
        break;
    case StreamingViewPlayer:
    default:
        if(app->playing_kind == StreamingKindVideo) {
            app_render_video(canvas, app);
        } else {
            app_render_music(canvas, app);
        }
        break;
    }
    furi_mutex_release(app->mutex);
}

/* ------------------------------------------------------------------------- */
/* Input                                                                     */
/* ------------------------------------------------------------------------- */

static void app_open_queue(StreamingApp* app, StreamingView return_view) {
    if(!app->queue) return;
    app->queue_return = return_view;
    app->queue_selected = app->queue->current;
    app->queue_top = 0;
    app->view = StreamingViewQueue;
}

static bool app_handle_browser_input(StreamingApp* app, const InputEvent* in) {
    if(in->type != InputTypeShort && in->type != InputTypeRepeat &&
       in->type != InputTypeLong) {
        return true;
    }
    if(in->type == InputTypeLong) {
        if(in->key == InputKeyOk && app->entry_count > 0 &&
           app->entry_selected >= 0 && app->entry_selected < app->entry_count) {
            const StreamingEntry* e = &app->entries[app->entry_selected];
            if(!e->is_dir) {
                streaming_cast_ui_start(app);
            }
        }
        return true;
    }

    switch(in->key) {
    case InputKeyUp:
        if(app->entry_count > 0) {
            app->entry_selected = (app->entry_selected - 1 + app->entry_count) % app->entry_count;
        }
        break;
    case InputKeyDown:
        if(app->entry_count > 0) {
            app->entry_selected = (app->entry_selected + 1) % app->entry_count;
        }
        break;
    case InputKeyOk:
        if(app->entry_count > 0) {
            const StreamingEntry* e = &app->entries[app->entry_selected];
            if(e->is_dir) {
                char next[STREAMING_DIR_MAX];
                streaming_storage_join(app->dir, e->name, next, sizeof(next));
                snprintf(app->dir, sizeof(app->dir), "%s", next);
                app_refresh_browser(app);
            } else {
                streaming_queue_build(
                    app->queue, app->dir, app->entries, (size_t)app->entry_count, e->name);
                if(app->queue->count > 0) {
                    app_play_queue_index(app, app->queue->current);
                }
            }
        }
        break;
    case InputKeyBack:
        if(streaming_storage_is_root(app->dir)) {
            return false;
        } else {
            char parent[STREAMING_DIR_MAX];
            if(streaming_storage_parent(app->dir, parent, sizeof(parent))) {
                snprintf(app->dir, sizeof(app->dir), "%s", parent);
                app_refresh_browser(app);
            }
        }
        break;
    default:
        break;
    }
    return true;
}

static bool app_handle_player_input(StreamingApp* app, const InputEvent* in) {
    if(in->type == InputTypeRelease || in->type == InputTypePress) return true;

    if(in->type == InputTypeLong) {
        switch(in->key) {
        case InputKeyOk:
            app_open_queue(app, StreamingViewPlayer);
            break;
        case InputKeyLeft:
            if(app->queue && app->queue->count > 1) {
                int prev = (int)app->queue->current - 1;
                if(prev < 0) prev = app->queue->count - 1;
                app_play_queue_index(app, prev);
            }
            break;
        case InputKeyRight:
            if(app->queue && app->queue->count > 1) {
                int next = (int)app->queue->current + 1;
                if(next >= app->queue->count) next = 0;
                app_play_queue_index(app, next);
            }
            break;
        case InputKeyBack:
            app_stop_playback(app);
            return false;
        default:
            break;
        }
        return true;
    }

    if(in->type != InputTypeShort && in->type != InputTypeRepeat) return true;

    switch(in->key) {
    case InputKeyOk:
        if(in->type == InputTypeShort) app_toggle_pause(app);
        break;
    case InputKeyUp:
        app_volume_step(app, +5);
        break;
    case InputKeyDown:
        app_volume_step(app, -5);
        break;
    case InputKeyLeft:
        if(in->type == InputTypeShort || in->type == InputTypeRepeat) app_seek(app, -5000);
        break;
    case InputKeyRight:
        if(in->type == InputTypeShort || in->type == InputTypeRepeat) app_seek(app, +5000);
        break;
    case InputKeyBack:
        if(in->type == InputTypeShort) {
            app_stop_playback(app);
            app_clear_notice(app);
            app->view = StreamingViewBrowser;
        }
        break;
    default:
        break;
    }
    return true;
}

static bool app_handle_queue_input(StreamingApp* app, const InputEvent* in) {
    if(in->type != InputTypeShort && in->type != InputTypeRepeat) return true;
    if(!app->queue) return true;

    switch(in->key) {
    case InputKeyUp:
        if(app->queue->count > 0) {
            app->queue_selected =
                (app->queue_selected - 1 + app->queue->count) % app->queue->count;
        }
        break;
    case InputKeyDown:
        if(app->queue->count > 0) {
            app->queue_selected = (app->queue_selected + 1) % app->queue->count;
        }
        break;
    case InputKeyOk:
        if(app->queue->count > 0) {
            app_play_queue_index(app, app->queue_selected);
        }
        break;
    case InputKeyBack:
        app->view = app->queue_return;
        break;
    default:
        break;
    }
    return true;
}

static bool app_handle_input(StreamingApp* app, const InputEvent* in) {
    switch(app->view) {
    case StreamingViewBrowser:
        return app_handle_browser_input(app, in);
    case StreamingViewQueue:
        return app_handle_queue_input(app, in);
    case StreamingViewCast:
        return streaming_cast_ui_handle_input(app, in);
    case StreamingViewPlayer:
    default:
        return app_handle_player_input(app, in);
    }
}

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */

static void app_show_low_ram(const char* text) {
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogMessage* message = dialog_message_alloc();
    dialog_message_set_header(message, "Streaming Unavailable", 64, 8, AlignCenter, AlignTop);
    dialog_message_set_text(
        message,
        text ? text :
               "Not enough free RAM or\nPSRAM to start the player\non this board.",
        64,
        34,
        AlignCenter,
        AlignCenter);
    dialog_message_set_buttons(message, NULL, NULL, "OK");
    dialog_message_show(dialogs, message);
    dialog_message_free(message);
    furi_record_close(RECORD_DIALOGS);
}

static void app_input_callback(InputEvent* input_event, void* context) {
    StreamingApp* app = context;
    StreamingEvent ev = {.type = StreamingEventTypeKey, .input = *input_event};
    furi_message_queue_put(app->events, &ev, FuriWaitForever);
}

static void app_tick_callback(void* context) {
    StreamingApp* app = context;
    StreamingEvent ev = {.type = StreamingEventTypeTick};
    furi_message_queue_put(app->events, &ev, 0);
}

int32_t streaming_app(void* p) {
    UNUSED(p);
    FURI_LOG_I(TAG, "starting");
    wlan_hal_heap_trace(TAG, "Stream", "open");

    const FuriHalMemoryFootprint footprint = {
        .name = "streaming-app",
        .sram_bytes = furi_hal_internal_budget(
            STREAMING_APP_MIN_FREE_INTERNAL, STREAMING_APP_PSRAM_MIN_FREE_INTERNAL),
        .sram_largest = furi_hal_internal_budget(
            STREAMING_APP_MIN_LARGEST_INTERNAL, STREAMING_APP_PSRAM_MIN_LARGEST_INTERNAL),
    };
    FuriHalMemoryFootprintResult footprint_result;
    char refusal[128];
    if(!furi_hal_memory_footprint_check(&footprint, &footprint_result)) {
        furi_hal_memory_footprint_format_refusal(
            &footprint_result, refusal, sizeof(refusal));
        FURI_LOG_W(
            TAG,
            "launch refused by memory gate: %s",
            furi_hal_memory_footprint_status_text(footprint_result.status));
        app_show_low_ram(refusal);
        return 0;
    }

    FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
    bool used_psram = false;
    size_t actual_bytes = 0;
    StreamingApp* app = furi_hal_psram_calloc_gate(
        1, sizeof(StreamingApp), 1, &used_psram, &actual_bytes, &psram_status);
    if(!app) {
        furi_hal_memory_footprint_format_refusal(
            &footprint_result, refusal, sizeof(refusal));
        FURI_LOG_W(TAG, "app allocation failed after RAM gate passed");
        app_show_low_ram(refusal);
        return 0;
    }
    app->entries = furi_hal_psram_calloc_gate(
        STREAMING_BROWSER_MAX,
        sizeof(StreamingEntry),
        STREAMING_BROWSER_MAX,
        &used_psram,
        &actual_bytes,
        &psram_status);
    app->queue = furi_hal_psram_calloc_gate(
        1, sizeof(StreamingQueue), 1, &used_psram, &actual_bytes, &psram_status);
    if(!app->entries || !app->queue) {
        if(app->entries) furi_hal_psram_free(app->entries);
        if(app->queue) furi_hal_psram_free(app->queue);
        furi_hal_psram_free(app);
        furi_hal_memory_footprint_format_refusal(
            &footprint_result, refusal, sizeof(refusal));
        FURI_LOG_W(TAG, "browser/queue allocation failed after RAM gate passed");
        app_show_low_ram(refusal);
        return 0;
    }

    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->events = furi_message_queue_alloc(16, sizeof(StreamingEvent));
    app->storage = furi_record_open(RECORD_STORAGE);
    app->volume = 80;
    app->view = StreamingViewBrowser;
    app->entry_selected = 0;
    app->entry_top = 0;
    app->queue_selected = 0;
    app->queue_top = 0;
    app->playing_kind = StreamingKindAudio;
    app->state = StreamingStateIdle;
    snprintf(app->dir, sizeof(app->dir), "%s", STREAMING_ROOT);

    streaming_audio_init();
    app_refresh_browser(app);

    ViewPort* view_port = view_port_alloc();
    view_port_draw_callback_set(view_port, app_render_callback, app);
    view_port_input_callback_set(view_port, app_input_callback, app);

    Gui* gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(gui, view_port, GuiLayerFullscreen);

    FuriTimer* timer = furi_timer_alloc(app_tick_callback, FuriTimerTypePeriodic, app);
    furi_timer_start(timer, furi_kernel_get_tick_frequency() / STREAMING_UI_TICK_HZ);

    bool running = true;
    while(running) {
        StreamingEvent ev;
        if(furi_message_queue_get(app->events, &ev, 200) != FuriStatusOk) continue;

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        bool dirty = false;
        if(ev.type == StreamingEventTypeKey) {
            running = app_handle_input(app, &ev.input);
            dirty = true;
        } else if(ev.type == StreamingEventTypeTick) {
            dirty = app_tick(app);
        }
        furi_mutex_release(app->mutex);

        if(dirty) view_port_update(view_port);
    }

    furi_timer_stop(timer);
    furi_timer_free(timer);
    view_port_enabled_set(view_port, false);
    gui_remove_view_port(gui, view_port);
    view_port_free(view_port);
    furi_record_close(RECORD_GUI);

    app_stop_playback(app);
    streaming_cast_ui_deinit(app);
    streaming_audio_deinit();

    furi_record_close(RECORD_STORAGE);
    furi_message_queue_free(app->events);
    furi_mutex_free(app->mutex);
    furi_hal_psram_free(app->entries);
    furi_hal_psram_free(app->queue);
    furi_hal_psram_free(app);
    wlan_hal_heap_trace(TAG, "Stream", "close");
    FURI_LOG_I(TAG, "exit");
    return 0;
}
