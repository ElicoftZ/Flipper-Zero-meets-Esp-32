#include "streaming_audio.h"
#include "streaming.h"
#include "streaming_mp4.h"

#include <string.h>
#include <stdio.h>

#include <storage/storage.h>
#include <esp_heap_caps.h>

#include <furi_hal_speaker.h>

#include "lib/helix/mp3dec.h"

#define TAG STREAMING_TAG

/* Raw input buffer holding bytes read from the source. Helix searches for
 * the sync word inside this window; 4 KB is comfortably larger than the
 * largest possible MP3 frame (1441 bytes for 320 kbps @ 32 kHz layer 3). */
#define READ_BUF_SIZE  4096
#define READ_CHUNK     2048
/* Largest Helix output frame: 1152 stereo samples = 4608 bytes. */
#define PCM_FRAMES_MAX 1152

typedef struct {
    /* Source callbacks. `ctx` is the concrete source below. */
    size_t (*read)(void* ctx, uint8_t* buf, size_t len);
    bool (*seek)(void* ctx, uint32_t ms);
    void (*close)(void* ctx);
    void* ctx;
    uint64_t size; /* total bytes (0 when unknown / MP4) */
    uint32_t duration_ms; /* 0 when unknown */
    bool is_file;
} StreamingAudioSource;

typedef struct StreamingAudio {
    HMP3Decoder hmp3;
    Storage* storage;
    File* file; /* plain .mp3 source */
    StreamingAudioSource src;

    /* plain file source state */
    uint64_t file_size;

    /* MP4 source state */
    StreamingMp4* mp4;
    Mp4Reader mp4_reader;
    bool mp4_source;

    uint8_t* read_buf; /* DRAM, fed from the source */
    uint8_t* read_ptr; /* current position inside read_buf */
    int read_left; /* bytes still in read_buf at read_ptr */
    bool eof;

    int16_t* pcm; /* holds one decoded frame (prefer PSRAM) */
    uint32_t sample_rate;
    uint8_t channels;

    uint32_t elapsed_ms;
    uint32_t duration_ms;

    FuriThread* thread;
    volatile bool playing;
    volatile bool paused;
    volatile bool pause_req;
    volatile bool resume_req;
    volatile bool seek_req;
    volatile uint32_t seek_target_ms;
    volatile bool ended;

    StreamingAudioEndedCallback ended_cb;
    void* ended_ctx;
} StreamingAudio;

static StreamingAudio* g_audio = NULL;

/* ------------------------------------------------------------------------- */
/* Sources                                                                   */
/* ------------------------------------------------------------------------- */

static size_t audio_file_read_cb(void* ctx, uint8_t* buf, size_t len) {
    StreamingAudio* a = ctx;
    if(!a->file) return 0;
    return storage_file_read(a->file, buf, len);
}

static bool audio_file_seek_cb(void* ctx, uint32_t ms) {
    StreamingAudio* a = ctx;
    if(!a->file) return false;
    if(a->duration_ms == 0 || a->file_size == 0) return false;
    uint64_t byte = (uint64_t)a->file_size * ms / a->duration_ms;
    if(byte >= a->file_size) byte = a->file_size > 0 ? a->file_size - 1 : 0;
    if(!storage_file_seek(a->file, (uint32_t)byte, true)) return false;
    return true;
}

static void audio_file_close_cb(void* ctx) {
    StreamingAudio* a = ctx;
    if(a->file) {
        storage_file_close(a->file);
        storage_file_free(a->file);
        a->file = NULL;
    }
}

static size_t audio_mp4_read_cb(void* ctx, uint8_t* buf, size_t len) {
    StreamingAudio* a = ctx;
    if(!a->mp4_source) return 0;
    return streaming_mp4_audio_read(&a->mp4_reader, buf, len);
}

static bool audio_mp4_seek_cb(void* ctx, uint32_t ms) {
    StreamingAudio* a = ctx;
    if(!a->mp4_source) return false;
    return streaming_mp4_audio_seek_ms(&a->mp4_reader, ms);
}

static void audio_mp4_close_cb(void* ctx) {
    StreamingAudio* a = ctx;
    if(a->mp4_source) {
        streaming_mp4_reader_close(&a->mp4_reader);
        a->mp4_source = false;
    }
}

static size_t audio_source_read(StreamingAudio* a, uint8_t* buf, size_t len) {
    if(!a->src.read) return 0;
    return a->src.read(a->src.ctx, buf, len);
}

/* ------------------------------------------------------------------------- */
/* Helix decoder helpers                                                     */
/* ------------------------------------------------------------------------- */

static int audio_refill(StreamingAudio* a) {
    /* Move remaining bytes to the start of the buffer, then read more. */
    if(a->read_left > 0 && a->read_ptr != a->read_buf) {
        memmove(a->read_buf, a->read_ptr, a->read_left);
    }
    a->read_ptr = a->read_buf;

    if(a->eof) return a->read_left;

    size_t want = READ_BUF_SIZE - a->read_left;
    if(want < READ_CHUNK) return a->read_left;

    size_t got = audio_source_read(a, a->read_buf + a->read_left, want);
    if(got == 0) {
        a->eof = true;
    } else {
        a->read_left += (int)got;
    }
    return a->read_left;
}

/* Skip an ID3v2 header at the start of the file if present. ID3v2 layout:
 *   "ID3" + ver(2) + flags(1) + size(4, 7-bit-per-byte) + data...
 * Helix MP3FindSyncWord wouldn't find a frame inside the tag bytes anyway,
 * but for big tags (album art) the search would scan a lot of garbage. */
static void audio_skip_id3v2(StreamingAudio* a) {
    if(!a->src.is_file) return;
    if(a->read_left < 10) return;
    const uint8_t* b = a->read_ptr;
    if(b[0] != 'I' || b[1] != 'D' || b[2] != '3') return;
    uint32_t tag_size = ((uint32_t)(b[6] & 0x7F) << 21) |
                        ((uint32_t)(b[7] & 0x7F) << 14) |
                        ((uint32_t)(b[8] & 0x7F) << 7) | ((uint32_t)(b[9] & 0x7F));
    uint32_t total = tag_size + 10;
    if(total <= (uint32_t)a->read_left) {
        a->read_ptr += total;
        a->read_left -= (int)total;
    } else {
        a->read_left = 0;
        a->read_ptr = a->read_buf;
        storage_file_seek(a->file, total, true);
    }
}

static void audio_estimate_duration(StreamingAudio* a, const MP3FrameInfo* fi) {
    if(a->duration_ms != 0) return;
    if(a->src.duration_ms > 0) {
        a->duration_ms = a->src.duration_ms;
        return;
    }
    /* Crude CBR-based estimate: file size / bitrate. VBR files will be off,
     * but accurate enough for a progress bar. Computed on the first valid
     * frame. */
    if(a->src.size == 0 || fi->bitrate <= 0) return;
    uint64_t bits = a->src.size * 8;
    uint64_t millis = (bits * 1000) / (uint64_t)fi->bitrate;
    a->duration_ms = (uint32_t)millis;
}

/* ------------------------------------------------------------------------- */
/* Decoder thread                                                            */
/* ------------------------------------------------------------------------- */

static int32_t audio_decoder_task(void* context) {
    StreamingAudio* a = context;
    bool first_frame = true;
    bool natural_end = false;

    /* Pre-read happens here (in the worker thread) so the UI thread does not
     * stall on SD-card IO while holding the app mutex. */
    audio_refill(a);
    audio_skip_id3v2(a);

    while(a->playing) {
        if(a->pause_req) {
            a->paused = true;
            a->pause_req = false;
        }
        if(a->resume_req) {
            a->paused = false;
            a->resume_req = false;
        }

        /* Seek: reset the source to the target time and flush the speaker
         * queue so buffered audio from the old spot is dropped. Handled
         * even while paused so the position updates immediately. */
        if(a->seek_req) {
            a->seek_req = false;
            uint32_t target = a->seek_target_ms;
            if(a->duration_ms > 0 && target > a->duration_ms) target = a->duration_ms;
            if(a->src.seek && a->src.seek(a->src.ctx, target)) {
                a->read_left = 0;
                a->read_ptr = a->read_buf;
                a->eof = false;
                a->elapsed_ms = target;
                furi_hal_speaker_pcm_flush();
            }
            continue;
        }

        if(a->paused) {
            furi_delay_ms(50);
            continue;
        }

        /* Make sure we have enough bytes for a full frame. */
        audio_refill(a);
        if(a->read_left < 4) {
            if(a->eof) {
                /* True EOF — wait for the speaker queue to drain, then
                 * notify. */
                while(furi_hal_speaker_pcm_has_pending() && a->playing) {
                    furi_delay_ms(50);
                }
                natural_end = a->playing;
                break;
            }
            continue;
        }

        int sync = MP3FindSyncWord(a->read_ptr, a->read_left);
        if(sync < 0) {
            /* Discard everything we scanned and try again. */
            a->read_left = 0;
            a->read_ptr = a->read_buf;
            continue;
        }
        a->read_ptr += sync;
        a->read_left -= sync;

        unsigned char* in_ptr = a->read_ptr;
        int bytes_left = a->read_left;
        int err = MP3Decode(a->hmp3, &in_ptr, &bytes_left, (short*)a->pcm, 0);
        if(err != ERR_MP3_NONE) {
            if(err == ERR_MP3_INDATA_UNDERFLOW || err == ERR_MP3_MAINDATA_UNDERFLOW) {
                if(a->eof) {
                    /* No more bytes can arrive; stop spinning on a truncated tail. */
                    break;
                }
                /* Not enough bytes — refill and retry without advancing. */
                continue;
            }
            FURI_LOG_W(TAG, "MP3Decode err=%d, skipping byte", err);
            a->read_ptr++;
            a->read_left--;
            continue;
        }
        a->read_ptr = in_ptr;
        a->read_left = bytes_left;

        MP3FrameInfo fi;
        MP3GetLastFrameInfo(a->hmp3, &fi);

        if(first_frame) {
            a->sample_rate = (uint32_t)fi.samprate;
            a->channels = (uint8_t)fi.nChans;
            furi_hal_speaker_pcm_set_sample_rate((uint32_t)fi.samprate);
            audio_estimate_duration(a, &fi);
            first_frame = false;
            FURI_LOG_I(
                TAG,
                "first frame: %d Hz, %d ch, %d kbps",
                fi.samprate,
                fi.nChans,
                fi.bitrate / 1000);
        } else if((uint32_t)fi.samprate != a->sample_rate) {
            a->sample_rate = (uint32_t)fi.samprate;
            furi_hal_speaker_pcm_set_sample_rate((uint32_t)fi.samprate);
        }

        /* Convert / push to the speaker path. fi.outputSamps is total int16
         * samples in pcm, i.e. nChans * frame_samples (1152 for layer 3). */
        if(fi.nChans <= 0 || fi.outputSamps <= 0) continue;
        size_t frames = (size_t)fi.outputSamps / (size_t)fi.nChans;
        if(fi.nChans == 1) {
            /* Helix wrote mono into pcm[0..frames). Expand to stereo in
             * place by walking back-to-front. */
            for(int i = (int)frames - 1; i >= 0; i--) {
                int16_t s = a->pcm[i];
                a->pcm[i * 2 + 0] = s;
                a->pcm[i * 2 + 1] = s;
            }
        }
        furi_hal_speaker_pcm_push(a->pcm, frames, 1000);

        /* Update progress. */
        if(fi.samprate > 0) {
            a->elapsed_ms += (uint32_t)((uint64_t)frames * 1000 / (uint32_t)fi.samprate);
        }
        if(a->duration_ms > 0 && a->elapsed_ms > a->duration_ms) {
            a->elapsed_ms = a->duration_ms;
        }
    }

    /* Cleanup of per-track state — release the source and any queued
     * audio. */
    a->playing = false;
    a->paused = false;
    if(a->src.close) a->src.close(a->src.ctx);
    furi_hal_speaker_pcm_flush();

    if(natural_end) {
        a->ended = true;
        if(a->ended_cb) a->ended_cb(a->ended_ctx);
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

bool streaming_audio_init(void) {
    /* The decoder state is allocated lazily in start() and freed in stop()
     * so the browser holds no audio buffers while nothing is playing. */
    return true;
}

static void audio_free(StreamingAudio* a) {
    if(!a) return;
    if(a->thread) {
        a->playing = false;
        furi_thread_join(a->thread);
        furi_thread_free(a->thread);
        a->thread = NULL;
    }
    if(a->src.close) {
        a->src.close(a->src.ctx);
        a->src.close = NULL;
    }
    if(a->file) {
        storage_file_close(a->file);
        storage_file_free(a->file);
        a->file = NULL;
    }
    if(a->storage) {
        furi_record_close(RECORD_STORAGE);
        a->storage = NULL;
    }
    if(a->hmp3) {
        MP3FreeDecoder(a->hmp3);
        a->hmp3 = NULL;
    }
    if(a->read_buf) {
        heap_caps_free(a->read_buf);
        a->read_buf = NULL;
    }
    if(a->pcm) {
        heap_caps_free(a->pcm);
        a->pcm = NULL;
    }
    free(a);
}

void streaming_audio_deinit(void) {
    streaming_audio_stop();
    g_audio = NULL;
}

static bool audio_acquire_speaker(char* reason, size_t reason_size) {
    if(!furi_hal_speaker_acquire(1000)) {
        if(reason) snprintf(reason, reason_size, "Audio busy");
        return false;
    }
    if(!furi_hal_speaker_pcm_start(44100)) {
        furi_hal_speaker_release();
        if(reason) snprintf(reason, reason_size, "Not enough RAM for audio");
        return false;
    }
    return true;
}

static StreamingAudio* audio_alloc(
    bool is_mp4,
    char* reason,
    size_t reason_size) {
    const uint32_t pref_caps =
        heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0 ?
            (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) :
            (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    StreamingAudio* a = heap_caps_calloc(1, sizeof(StreamingAudio), pref_caps);
    if(!a && pref_caps != (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) {
        a = heap_caps_calloc(1, sizeof(StreamingAudio), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if(!a) {
        if(reason) snprintf(reason, reason_size, "Not enough RAM for audio");
        return NULL;
    }

    /* Prefer PSRAM for the decoder frame buffer; fall back to internal RAM
     * on the no-PSRAM boards (it is only 4.6 KB). */
    a->pcm = heap_caps_malloc(
        PCM_FRAMES_MAX * 2 * sizeof(int16_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if(!a->pcm) {
        a->pcm = heap_caps_malloc(
            PCM_FRAMES_MAX * 2 * sizeof(int16_t),
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    a->read_buf = heap_caps_malloc(READ_BUF_SIZE, pref_caps);
    if(!a->read_buf && pref_caps != (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) {
        a->read_buf = heap_caps_malloc(READ_BUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if(!a->pcm || !a->read_buf) {
        audio_free(a);
        if(reason) snprintf(reason, reason_size, "Not enough RAM for audio");
        return NULL;
    }

    a->hmp3 = MP3InitDecoder();
    if(!a->hmp3) {
        audio_free(a);
        if(reason) snprintf(reason, reason_size, "Not enough RAM for audio");
        return NULL;
    }
    (void)is_mp4;
    return a;
}

static bool audio_start_common(StreamingAudio* a, char* reason, size_t reason_size) {
    if(!audio_acquire_speaker(reason, reason_size)) {
        audio_free(a);
        return false;
    }

    a->read_ptr = a->read_buf;
    a->read_left = 0;
    a->eof = false;
    a->channels = 2;
    a->playing = true;
    a->paused = false;
    a->ended = false;

    a->thread = furi_thread_alloc_ex_psram(
        "StreamAudio", 8 * 1024, audio_decoder_task, a);
    if(!a->thread) {
        furi_hal_speaker_pcm_stop();
        furi_hal_speaker_release();
        audio_free(a);
        if(reason) snprintf(reason, reason_size, "Not enough RAM for audio");
        return false;
    }
    furi_thread_set_priority(a->thread, FuriThreadPriorityNormal);
    furi_thread_start(a->thread);
    g_audio = a;
    return true;
}

bool streaming_audio_start_file(const char* path, char* reason, size_t reason_size) {
    if(!path) return false;
    streaming_audio_stop();

    StreamingAudio* a = audio_alloc(false, reason, reason_size);
    if(!a) return false;

    a->storage = furi_record_open(RECORD_STORAGE);
    a->file = storage_file_alloc(a->storage);
    if(!storage_file_open(a->file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        FURI_LOG_E(TAG, "open failed: %s", path);
        audio_free(a);
        if(reason) snprintf(reason, reason_size, "Cannot open file");
        return false;
    }
    a->file_size = storage_file_size(a->file);
    a->src.read = audio_file_read_cb;
    a->src.seek = audio_file_seek_cb;
    a->src.close = audio_file_close_cb;
    a->src.ctx = a;
    a->src.size = a->file_size;
    a->src.duration_ms = 0;
    a->src.is_file = true;

    return audio_start_common(a, reason, reason_size);
}

bool streaming_audio_start_mp4(
    StreamingMp4* mp4,
    uint32_t start_ms,
    uint32_t duration_ms,
    char* reason,
    size_t reason_size) {
    if(!mp4) return false;
    const Mp4Track* track = streaming_mp4_audio(mp4);
    if(!track || !track->present || track->codec != Mp4CodecMp3) {
        if(reason) snprintf(reason, reason_size, "No MP3 audio track");
        return false;
    }
    streaming_audio_stop();

    StreamingAudio* a = audio_alloc(true, reason, reason_size);
    if(!a) return false;
    a->mp4 = mp4;
    if(!streaming_mp4_reader_init(&a->mp4_reader, mp4, track)) {
        audio_free(a);
        if(reason) snprintf(reason, reason_size, "Cannot open file");
        return false;
    }
    a->mp4_source = true;
    a->src.read = audio_mp4_read_cb;
    a->src.seek = audio_mp4_seek_cb;
    a->src.close = audio_mp4_close_cb;
    a->src.ctx = a;
    a->src.size = 0;
    a->src.duration_ms = duration_ms ? duration_ms : track->duration_ms;
    a->src.is_file = false;
    a->duration_ms = a->src.duration_ms;

    if(start_ms) {
        a->src.seek(a->src.ctx, start_ms);
        a->elapsed_ms = start_ms;
    }
    return audio_start_common(a, reason, reason_size);
}

void streaming_audio_pause(void) {
    if(g_audio) g_audio->pause_req = true;
}

void streaming_audio_resume(void) {
    if(g_audio) g_audio->resume_req = true;
}

void streaming_audio_seek(uint32_t target_ms) {
    if(!g_audio || !g_audio->playing) return;
    if(g_audio->duration_ms == 0) return;
    if(target_ms > g_audio->duration_ms) target_ms = g_audio->duration_ms;
    g_audio->seek_target_ms = target_ms;
    g_audio->seek_req = true;
}

void streaming_audio_stop(void) {
    StreamingAudio* a = g_audio;
    if(!a) return;
    g_audio = NULL;
    a->playing = false;
    if(a->thread) {
        furi_thread_join(a->thread);
        furi_thread_free(a->thread);
        a->thread = NULL;
    }
    furi_hal_speaker_pcm_stop();
    furi_hal_speaker_release();
    audio_free(a);
}

bool streaming_audio_is_playing(void) {
    return g_audio && g_audio->playing && !g_audio->paused;
}

bool streaming_audio_is_paused(void) {
    return g_audio && g_audio->paused;
}

bool streaming_audio_is_active(void) {
    return g_audio != NULL && g_audio->playing;
}

bool streaming_audio_ended(void) {
    return g_audio && g_audio->ended;
}

void streaming_audio_set_ended_callback(StreamingAudioEndedCallback cb, void* context) {
    if(!g_audio) return;
    g_audio->ended_cb = cb;
    g_audio->ended_ctx = context;
}

void streaming_audio_get_progress(uint32_t* elapsed_ms, uint32_t* duration_ms) {
    if(!g_audio) {
        if(elapsed_ms) *elapsed_ms = 0;
        if(duration_ms) *duration_ms = 0;
        return;
    }
    if(elapsed_ms) *elapsed_ms = g_audio->elapsed_ms;
    if(duration_ms) *duration_ms = g_audio->duration_ms;
}

void streaming_audio_set_volume(uint8_t volume) {
    if(volume > 100) volume = 100;
    /* furi_hal_speaker_set_volume(0) stops the speaker mode; keep a tiny
     * non-zero gain so PCM playback keeps running at "Vol 0%". */
    float gain = volume == 0 ? 0.001f : (float)volume / 100.0f;
    furi_hal_speaker_set_volume(gain);
}
