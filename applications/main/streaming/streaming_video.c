#include "streaming_video.h"
#include "streaming.h"

#include <string.h>
#include <stdio.h>

#include <esp_heap_caps.h>

#define TAG STREAMING_TAG

/* Must match H264_MAX_NAL_SIZE in the TinyH264 private lib cdefines. */
#define STREAM_VIDEO_NAL_MAX 16384

struct StreamingVideo {
    StreamingMp4* mp4;
    const Mp4Track* track;
    Mp4Reader reader;
    StreamH264* h264;
    uint8_t* nal_buf;
    size_t nal_cap;
    FuriMutex* lock;

    FuriThread* thread;
    volatile bool running;
    volatile bool stop_req;
    volatile bool paused;
    volatile bool seek_req;
    volatile uint32_t seek_target_ms;
    volatile bool ended;
    volatile int error;

    uint32_t start_sample;
    uint32_t start_ms;
    uint32_t duration_ms;

    uint32_t elapsed_ms;
    uint32_t frame_seq;
    bool frame_new;
    uint8_t frame[STREAM_VIDEO_XBM_BYTES];
};

static StreamingVideo* g_video = NULL;

static uint32_t video_ticks_to_ms(uint32_t ticks) {
    uint32_t hz = furi_kernel_get_tick_frequency();
    if(hz == 0) return 0;
    return (uint32_t)(((uint64_t)ticks * 1000) / hz);
}

/* ------------------------------------------------------------------------- */
/* Memory gate                                                               */
/* ------------------------------------------------------------------------- */

static uint32_t video_round_dim(uint16_t v) {
    uint32_t r = ((uint32_t)v + 15u) & ~15u;
    if(r < 16u) r = 16u;
    return r;
}

static size_t video_picture_bytes(uint16_t width, uint16_t height) {
    /* TinyH264 keeps the current picture plus one reference frame (the
     * compile-time H264_MAX_REF_FRAMES is 1), plus the parent-macroblock
     * metadata table (~0.516 bytes/pixel). */
    uint32_t w = video_round_dim(width);
    uint32_t h = video_round_dim(height);
    uint32_t pixels = w * h;
    return (size_t)pixels * 3 + (size_t)pixels / 2 + 2048;
}

bool streaming_video_have_ram(uint16_t width, uint16_t height) {
    if(width == 0 || height == 0) return false;
    const size_t pic = video_picture_bytes(width, height);
    const size_t internal_need = 40 * 1024;
    const bool has_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    if(has_psram) {
        /* StreamH264 (including its 16 KB NAL scratch) and the picture planes
         * live in PSRAM on PSRAM boards; internal RAM only holds
         * StreamingVideo, the MP4 reader and small UI/DMA blocks. */
        const size_t psram_internal_need = 14 * 1024;
        const size_t psram_internal_largest = 6 * 1024;
        size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        size_t largest_psram =
            heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        const size_t largest_plane = (size_t)video_round_dim(width) * video_round_dim(height);
        const bool ok = free_psram >= pic && largest_psram >= largest_plane &&
                        free_internal >= psram_internal_need &&
                        largest_internal >= psram_internal_largest;
        FURI_LOG_I(
            TAG,
            "video gate: psram %u/%u need %u, internal %u/%u need %u -> %s",
            (unsigned)free_psram,
            (unsigned)largest_psram,
            (unsigned)pic,
            (unsigned)free_internal,
            (unsigned)largest_internal,
            (unsigned)psram_internal_need,
            ok ? "ok" : "refuse");
        return ok;
    }

    const bool ok =
        free_internal >= pic + internal_need && largest_internal >= 16 * 1024;
    FURI_LOG_I(
        TAG,
        "video gate (no PSRAM): %u/%u need %u -> %s",
        (unsigned)free_internal,
        (unsigned)largest_internal,
        (unsigned)(pic + internal_need),
        ok ? "ok" : "refuse");
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Decoder thread                                                            */
/* ------------------------------------------------------------------------- */

static bool video_feed_parameter_sets(StreamingVideo* v) {
    const Mp4Track* t = v->track;
    uint8_t buf[4 + 512];
    if(t->sps_len == 0 || t->sps_len > 512) return false;
    buf[0] = 0;
    buf[1] = 0;
    buf[2] = 0;
    buf[3] = 1;
    memcpy(buf + 4, t->sps, t->sps_len);
    stream_h264_write(v->h264, buf, 4 + t->sps_len);

    if(t->pps_len == 0 || t->pps_len > 256) return false;
    buf[0] = 0;
    buf[1] = 0;
    buf[2] = 0;
    buf[3] = 1;
    memcpy(buf + 4, t->pps, t->pps_len);
    stream_h264_write(v->h264, buf, 4 + t->pps_len);
    return true;
}

static void video_set_error(StreamingVideo* v, StreamingVideoError err) {
    v->error = (int)err;
}

static int32_t video_task(void* context) {
    StreamingVideo* v = context;
    const Mp4Track* t = v->track;
    uint32_t sample = v->start_sample;
    uint32_t start_tick = furi_get_tick();
    uint32_t base_ms = v->start_ms;
    uint32_t skip_until = v->start_ms;
    bool natural_end = false;

    if(!video_feed_parameter_sets(v)) {
        video_set_error(v, StreamingVideoErrorUnsupported);
        v->running = false;
        return 0;
    }

    while(v->running && !v->stop_req && v->error == StreamingVideoErrorNone) {
        if(v->seek_req) {
            v->seek_req = false;
            uint32_t target = v->seek_target_ms;
            if(v->duration_ms > 0 && target > v->duration_ms) target = v->duration_ms;
            uint32_t target_sample = streaming_mp4_sample_for_time_ms(&v->reader, target);
            uint32_t sync = streaming_mp4_sync_sample_before(&v->reader, target_sample);
            stream_h264_reset(v->h264);
            if(!video_feed_parameter_sets(v)) {
                video_set_error(v, StreamingVideoErrorUnsupported);
                break;
            }
            sample = sync;
            base_ms = target;
            skip_until = target;
            start_tick = furi_get_tick();
            if(v->lock) {
                furi_mutex_acquire(v->lock, FuriWaitForever);
                v->elapsed_ms = target;
                furi_mutex_release(v->lock);
            }
            continue;
        }

        if(v->paused) {
            uint32_t p0 = furi_get_tick();
            while(v->paused && v->running && !v->stop_req && !v->seek_req) {
                furi_delay_ms(20);
            }
            start_tick += furi_get_tick() - p0;
            continue;
        }

        if(sample >= t->sample_count) {
            natural_end = true;
            break;
        }

        uint64_t offset = 0;
        uint32_t size = 0;
        if(!streaming_mp4_reader_sample_info(&v->reader, sample, &offset, &size)) {
            video_set_error(v, StreamingVideoErrorRead);
            break;
        }
        (void)offset;

        uint32_t pos = 0;
        uint32_t frame_time_ms = streaming_mp4_sample_time_ms(&v->reader, sample);

        while(pos < size && v->running && !v->stop_req && !v->seek_req) {
            const uint8_t nl = t->nal_length_size;
            if(nl < 1 || nl > 4) {
                video_set_error(v, StreamingVideoErrorUnsupported);
                break;
            }
            if(pos + nl > size) break;
            uint8_t lenbuf[4];
            if(!streaming_mp4_reader_read_at(&v->reader, sample, pos, lenbuf, nl)) {
                video_set_error(v, StreamingVideoErrorRead);
                break;
            }
            uint32_t nal_len = 0;
            for(uint8_t i = 0; i < nl; i++) nal_len = (nal_len << 8) | lenbuf[i];
            pos += nl;
            if(nal_len == 0) continue;
            if(nal_len > size - pos) nal_len = size - pos;
            if(nal_len > v->nal_cap) {
                video_set_error(v, StreamingVideoErrorLargeNal);
                break;
            }
            v->nal_buf[0] = 0;
            v->nal_buf[1] = 0;
            v->nal_buf[2] = 0;
            v->nal_buf[3] = 1;
            if(!streaming_mp4_reader_read_at(
                   &v->reader, sample, pos, v->nal_buf + 4, nal_len)) {
                video_set_error(v, StreamingVideoErrorRead);
                break;
            }
            pos += nal_len;

            int st = stream_h264_write(v->h264, v->nal_buf, 4 + nal_len);
            if(st == StreamH264StatusFrame) {
                /* Wait for the playback clock to reach this frame (frames
                 * decoded before a seek target are skipped without waiting). */
                while(v->running && !v->stop_req && !v->seek_req && !v->paused) {
                    uint32_t elapsed =
                        base_ms + video_ticks_to_ms(furi_get_tick() - start_tick);
                    uint32_t target = frame_time_ms;
                    if(skip_until > target) target = skip_until;
                    if(elapsed >= target) break;
                    uint32_t remain = target - elapsed;
                    furi_delay_ms(remain > 10 ? 10 : (remain ? remain : 1));
                }
                if(v->running && !v->stop_req && !v->seek_req && !v->paused) {
                    if(frame_time_ms >= skip_until && v->lock) {
                        const uint8_t* xbm = stream_h264_xbm(v->h264);
                        furi_mutex_acquire(v->lock, FuriWaitForever);
                        if(xbm) memcpy(v->frame, xbm, sizeof(v->frame));
                        v->frame_seq++;
                        v->frame_new = true;
                        v->elapsed_ms = frame_time_ms;
                        furi_mutex_release(v->lock);
                    }
                }
            } else if(st < 0) {
                if(st == StreamH264StatusNoMemory) {
                    video_set_error(v, StreamingVideoErrorNoMemory);
                } else if(st == StreamH264StatusUnsupported) {
                    video_set_error(v, StreamingVideoErrorUnsupported);
                } else {
                    video_set_error(v, StreamingVideoErrorDecode);
                }
                break;
            }
        }
        if(v->error != StreamingVideoErrorNone || v->stop_req || v->seek_req) break;
        sample++;
    }

    v->running = false;
    if(!v->stop_req && !v->seek_req && v->error == StreamingVideoErrorNone && natural_end) {
        if(v->lock) {
            furi_mutex_acquire(v->lock, FuriWaitForever);
            if(v->duration_ms > 0) v->elapsed_ms = v->duration_ms;
            furi_mutex_release(v->lock);
        }
        v->ended = true;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

bool streaming_video_start(
    StreamingMp4* mp4,
    uint32_t start_ms,
    char* reason,
    size_t reason_size) {
    if(reason && reason_size) reason[0] = '\0';
    if(!mp4) return false;
    streaming_video_stop();
    const Mp4Track* track = streaming_mp4_video(mp4);
    if(!track || !track->present) {
        if(reason) snprintf(reason, reason_size, "No video track");
        return false;
    }
    if(track->codec != Mp4CodecH264) {
        if(reason) snprintf(reason, reason_size, "Video is not H.264");
        return false;
    }
    if(track->sps_len == 0 || track->pps_len == 0) {
        if(reason) snprintf(reason, reason_size, "Video needs SPS/PPS");
        return false;
    }
    if(track->width == 0 || track->height == 0) {
        if(reason) snprintf(reason, reason_size, "Video has no size");
        return false;
    }
    if(!streaming_video_have_ram(track->width, track->height)) {
        if(reason) snprintf(reason, reason_size, "Not enough RAM for video");
        return false;
    }

    StreamingVideo* v = heap_caps_calloc(
        1, sizeof(StreamingVideo), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if(!v) {
        if(reason) snprintf(reason, reason_size, "Not enough RAM for video");
        return false;
    }
    v->mp4 = mp4;
    v->track = track;
    v->lock = furi_mutex_alloc(FuriMutexTypeNormal);
    if(!v->lock) {
        heap_caps_free(v);
        if(reason) snprintf(reason, reason_size, "Not enough RAM for video");
        return false;
    }

    if(!streaming_mp4_reader_init(&v->reader, mp4, track)) {
        furi_mutex_free(v->lock);
        heap_caps_free(v);
        if(reason) snprintf(reason, reason_size, "Cannot open file");
        return false;
    }

    v->nal_cap = STREAM_VIDEO_NAL_MAX;
    v->nal_buf = heap_caps_malloc(4 + v->nal_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if(!v->nal_buf) {
        v->nal_buf = heap_caps_malloc(4 + v->nal_cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }

    v->h264 = stream_h264_alloc();
    if(!v->nal_buf || !v->h264 || !stream_h264_prepare(v->h264, track->width, track->height)) {
        if(v->h264) stream_h264_free(v->h264);
        if(v->nal_buf) heap_caps_free(v->nal_buf);
        streaming_mp4_reader_close(&v->reader);
        furi_mutex_free(v->lock);
        heap_caps_free(v);
        if(reason) snprintf(reason, reason_size, "Not enough RAM for video");
        return false;
    }

    v->duration_ms = track->duration_ms ? track->duration_ms : streaming_mp4_duration_ms(mp4);
    v->start_ms = start_ms;
    if(start_ms > 0) {
        uint32_t target_sample = streaming_mp4_sample_for_time_ms(&v->reader, start_ms);
        v->start_sample = streaming_mp4_sync_sample_before(&v->reader, target_sample);
        v->elapsed_ms = start_ms;
    } else {
        v->start_sample = 0;
    }

    v->running = true;
    v->thread = furi_thread_alloc_ex_psram("StreamVideo", 12 * 1024, video_task, v);
    if(!v->thread) {
        stream_h264_free(v->h264);
        heap_caps_free(v->nal_buf);
        streaming_mp4_reader_close(&v->reader);
        furi_mutex_free(v->lock);
        heap_caps_free(v);
        if(reason) snprintf(reason, reason_size, "Not enough RAM for video");
        return false;
    }
    furi_thread_set_priority(v->thread, FuriThreadPriorityNormal);
    furi_thread_start(v->thread);
    g_video = v;
    return true;
}

void streaming_video_pause(void) {
    if(g_video) g_video->paused = true;
}

void streaming_video_resume(void) {
    if(g_video) g_video->paused = false;
}

void streaming_video_seek(uint32_t target_ms) {
    if(!g_video || !g_video->running) return;
    if(g_video->duration_ms > 0 && target_ms > g_video->duration_ms) {
        target_ms = g_video->duration_ms;
    }
    g_video->seek_target_ms = target_ms;
    g_video->seek_req = true;
}

void streaming_video_stop(void) {
    StreamingVideo* v = g_video;
    if(!v) return;
    g_video = NULL;
    v->stop_req = true;
    v->running = false;
    if(v->thread) {
        furi_thread_join(v->thread);
        furi_thread_free(v->thread);
        v->thread = NULL;
    }
    if(v->h264) stream_h264_free(v->h264);
    if(v->nal_buf) heap_caps_free(v->nal_buf);
    streaming_mp4_reader_close(&v->reader);
    if(v->lock) furi_mutex_free(v->lock);
    heap_caps_free(v);
}

bool streaming_video_is_active(void) {
    return g_video && g_video->running;
}

bool streaming_video_ended(void) {
    return g_video && g_video->ended;
}

StreamingVideoError streaming_video_get_error(void) {
    if(!g_video) return StreamingVideoErrorNone;
    return (StreamingVideoError)g_video->error;
}

void streaming_video_get_progress(uint32_t* elapsed_ms, uint32_t* duration_ms) {
    if(!g_video) {
        if(elapsed_ms) *elapsed_ms = 0;
        if(duration_ms) *duration_ms = 0;
        return;
    }
    furi_mutex_acquire(g_video->lock, FuriWaitForever);
    if(elapsed_ms) *elapsed_ms = g_video->elapsed_ms;
    if(duration_ms) *duration_ms = g_video->duration_ms;
    furi_mutex_release(g_video->lock);
}

bool streaming_video_take_frame(uint8_t* out_xbm, uint32_t* out_seq) {
    if(!g_video || !out_xbm) return false;
    bool taken = false;
    furi_mutex_acquire(g_video->lock, FuriWaitForever);
    if(g_video->frame_new) {
        memcpy(out_xbm, g_video->frame, STREAM_VIDEO_XBM_BYTES);
        if(out_seq) *out_seq = g_video->frame_seq;
        g_video->frame_new = false;
        taken = true;
    }
    furi_mutex_release(g_video->lock);
    return taken;
}
