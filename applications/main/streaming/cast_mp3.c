#include "cast_mp3.h"
#include "airplay_raop.h"

#include <furi.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include <storage/storage.h>
#include <esp_heap_caps.h>
#include <furi_hal_memory.h>

#include "lib/helix/mp3dec.h"

#define TAG "CastMp3"

/* Raw input window holding bytes read from storage. Helix searches for the
 * sync word inside this window; 4 KB is comfortably larger than the largest
 * possible MP3 frame (1441 bytes for 320 kbps @ 32 kHz layer 3). */
#define READ_BUF_SIZE  4096
#define READ_BUF_SIZE_INTERNAL 4096
#define READ_CHUNK     2048
/* Largest Helix output frame: 1152 stereo samples = 4608 bytes. */
#define PCM_FRAMES_MAX 1152
#define PCM_BYTES_INTERNAL (PCM_FRAMES_MAX * 2 * sizeof(int16_t))

typedef struct {
    HMP3Decoder hmp3;
    Storage* storage;
    File* file;

    uint8_t* read_buf; /* DRAM, fed from storage */
    uint8_t* read_ptr; /* current read position inside read_buf */
    int read_left; /* bytes still in read_buf at read_ptr */
    bool eof;

    int16_t* pcm; /* holds one decoded frame */
    uint32_t sample_rate;
    uint8_t channels;

    uint64_t file_size;
    uint64_t file_pos; /* bytes consumed from file */

    uint32_t elapsed_ms;
    uint32_t duration_ms; /* 0 = unknown */

    FuriThread* thread;
    volatile bool playing;
    volatile bool paused;
    volatile bool pause_req;
    volatile bool resume_req;
    volatile bool seek_req;
    volatile uint32_t seek_target_ms;
    volatile bool ended;

    char path[256];
} CastMp3;

static CastMp3* g_mp3 = NULL;

/* ------------- helpers ------------- */

static int mp3_refill(CastMp3* d) {
    /* Move remaining bytes to the start of the buffer, then read more. */
    if(d->read_left > 0 && d->read_ptr != d->read_buf) {
        memmove(d->read_buf, d->read_ptr, (size_t)d->read_left);
    }
    d->read_ptr = d->read_buf;

    if(d->eof) return d->read_left;

    size_t want = READ_BUF_SIZE - (size_t)d->read_left;
    if(want < READ_CHUNK) return d->read_left;

    uint16_t got = storage_file_read(d->file, d->read_buf + d->read_left, want);
    if(got == 0) {
        d->eof = true;
    } else {
        d->read_left += got;
        d->file_pos += got;
    }
    return d->read_left;
}

/* Skip an ID3v2 header at the start of the file if present. ID3v2 layout:
 *   "ID3" + ver(2) + flags(1) + size(4, 7-bit-per-byte) + data...
 * Helix MP3FindSyncWord wouldn't find a frame inside the tag bytes anyway,
 * but for big tags (album art) the search would scan a lot of garbage. */
static void mp3_skip_id3v2(CastMp3* d) {
    if(d->read_left < 10) return;
    const uint8_t* b = d->read_ptr;
    if(b[0] != 'I' || b[1] != 'D' || b[2] != '3') return;
    uint32_t tag_size = ((uint32_t)(b[6] & 0x7F) << 21) |
                        ((uint32_t)(b[7] & 0x7F) << 14) |
                        ((uint32_t)(b[8] & 0x7F) << 7) | ((uint32_t)(b[9] & 0x7F));
    uint32_t total = tag_size + 10;
    if(total <= (uint32_t)d->read_left) {
        d->read_ptr += total;
        d->read_left -= (int)total;
    } else {
        uint32_t skip_in_buf = (uint32_t)d->read_left;
        uint32_t skip_in_file = total - skip_in_buf;
        d->read_left = 0;
        d->read_ptr = d->read_buf;
        storage_file_seek(d->file, skip_in_file, false);
        d->file_pos += skip_in_file;
    }
}

static void mp3_estimate_duration(CastMp3* d, const MP3FrameInfo* fi) {
    /* Crude CBR-based estimate: file size / bitrate. VBR files will be off,
     * but accurate enough for a progress bar. Computed on the first valid frame. */
    if(d->duration_ms != 0 || fi->bitrate <= 0) return;
    uint64_t bits = (uint64_t)d->file_size * 8;
    uint64_t millis = (bits * 1000) / (uint64_t)fi->bitrate;
    d->duration_ms = (uint32_t)millis;
}

/* ------------- decoder thread ------------- */

static int32_t mp3_task(void* ctx) {
    CastMp3* d = ctx;
    bool first_frame = true;

    /* Pre-read happens here (in the worker thread) so the UI thread doesn't
     * stall on SD-card IO. */
    mp3_refill(d);
    mp3_skip_id3v2(d);

    while(d->playing) {
        if(d->pause_req) {
            d->paused = true;
            d->pause_req = false;
        }
        if(d->resume_req) {
            d->paused = false;
            d->resume_req = false;
        }

        /* Seek: jump to a byte offset estimated from the CBR duration, flush
         * the RAOP ring so buffered audio from the old spot is dropped, and let
         * the loop re-sync on the next frame header. */
        if(d->seek_req) {
            d->seek_req = false;
            if(d->duration_ms > 0 && d->file_size > 0) {
                uint64_t byte = (uint64_t)d->file_size * d->seek_target_ms / d->duration_ms;
                if(byte >= d->file_size) byte = d->file_size > 0 ? d->file_size - 1 : 0;
                storage_file_seek(d->file, (uint32_t)byte, true);
                d->file_pos = byte;
                d->read_left = 0;
                d->read_ptr = d->read_buf;
                d->eof = false;
                d->elapsed_ms = d->seek_target_ms;
                airplay_raop_flush();
            }
        }
        if(d->paused) {
            furi_delay_ms(50);
            continue;
        }

        /* Make sure we have enough bytes for a full frame. */
        mp3_refill(d);
        if(d->read_left < 4) {
            if(d->eof) {
                /* True EOF — wait for the RAOP queue to drain, then notify. */
                while(airplay_raop_has_pending() && d->playing) {
                    furi_delay_ms(50);
                }
                break;
            }
            continue;
        }

        int sync = MP3FindSyncWord(d->read_ptr, d->read_left);
        if(sync < 0) {
            /* Discard everything we scanned and try again. */
            d->read_left = 0;
            d->read_ptr = d->read_buf;
            continue;
        }
        d->read_ptr += sync;
        d->read_left -= sync;

        unsigned char* in_ptr = d->read_ptr;
        int bytes_left = d->read_left;
        int err = MP3Decode(d->hmp3, &in_ptr, &bytes_left, d->pcm, 0);
        if(err != ERR_MP3_NONE) {
            if(err == ERR_MP3_INDATA_UNDERFLOW || err == ERR_MP3_MAINDATA_UNDERFLOW) {
                /* Not enough bytes — refill and retry without advancing. */
                continue;
            }
            FURI_LOG_W(TAG, "MP3Decode err=%d, skipping byte", err);
            d->read_ptr++;
            d->read_left--;
            continue;
        }
        d->read_ptr = in_ptr;
        d->read_left = bytes_left;

        MP3FrameInfo fi;
        MP3GetLastFrameInfo(d->hmp3, &fi);

        if(first_frame) {
            d->sample_rate = (uint32_t)fi.samprate;
            d->channels = (uint8_t)fi.nChans;
            mp3_estimate_duration(d, &fi);
            first_frame = false;
            FURI_LOG_I(
                TAG,
                "first frame: %d Hz, %d ch, %d kbps",
                fi.samprate,
                fi.nChans,
                fi.bitrate / 1000);
        }

        /* Convert / push to the RAOP sender. fi.outputSamps is total int16
         * samples in pcm, i.e. nChans * frame_samples (1152 for layer 3). */
        if(fi.nChans <= 0 || fi.outputSamps <= 0) continue;
        size_t frames = (size_t)fi.outputSamps / (size_t)fi.nChans;
        if(fi.nChans == 1) {
            /* Helix wrote mono into pcm[0..frames). Expand to stereo in place
             * by walking back-to-front. */
            for(int i = (int)frames - 1; i >= 0; i--) {
                int16_t s = d->pcm[i];
                d->pcm[i * 2 + 0] = s;
                d->pcm[i * 2 + 1] = s;
            }
        }
        airplay_raop_push(d->pcm, frames, 1000);

        if(fi.samprate > 0) {
            d->elapsed_ms += (uint32_t)((uint64_t)frames * 1000 / (uint32_t)fi.samprate);
        }
        if(d->duration_ms > 0 && d->elapsed_ms > d->duration_ms) {
            d->elapsed_ms = d->duration_ms;
        }
    }

    d->playing = false;
    d->paused = false;
    if(d->file) storage_file_close(d->file);
    airplay_raop_flush();
    d->ended = true;
    return 0;
}

/* ------------- public API ------------- */

static void cast_mp3_free(CastMp3* d) {
    if(!d) return;
    if(d->thread) {
        d->playing = false;
        furi_thread_join(d->thread);
        furi_thread_free(d->thread);
        d->thread = NULL;
    }
    if(d->file) {
        storage_file_close(d->file);
        storage_file_free(d->file);
        d->file = NULL;
    }
    if(d->storage) {
        furi_record_close(RECORD_STORAGE);
        d->storage = NULL;
    }
    if(d->hmp3) {
        MP3FreeDecoder(d->hmp3);
        d->hmp3 = NULL;
    }
    if(d->read_buf) {
        furi_hal_psram_free(d->read_buf);
        d->read_buf = NULL;
    }
    if(d->pcm) {
        furi_hal_psram_free(d->pcm);
        d->pcm = NULL;
    }
    furi_hal_psram_free(d);
}

uint32_t cast_mp3_probe_duration_ms(const char* path) {
    if(!path) return 0;
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    HMP3Decoder h = NULL;
    uint8_t* buf = NULL;
    uint32_t dur = 0;

    if(!storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) goto out;
    uint64_t fsize = storage_file_size(file);
    h = MP3InitDecoder();
    FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
    bool used_psram = false;
    size_t actual_bytes = 0;
    buf = furi_hal_psram_alloc_gate(
        READ_BUF_SIZE, READ_BUF_SIZE_INTERNAL, &used_psram, &actual_bytes, &psram_status);
    if(!h || !buf) goto out;

    /* Skip an ID3v2 tag (syncsafe size in bytes 6..9) so it doesn't count
     * toward the audio length and MP3FindSyncWord lands on a real frame. */
    uint32_t id3 = 0;
    uint8_t tag[10];
    if(storage_file_read(file, tag, 10) == 10 && tag[0] == 'I' && tag[1] == 'D' && tag[2] == '3') {
        id3 = 10 + (((uint32_t)(tag[6] & 0x7f) << 21) | ((uint32_t)(tag[7] & 0x7f) << 14) |
                    ((uint32_t)(tag[8] & 0x7f) << 7) | (uint32_t)(tag[9] & 0x7f));
    }
    storage_file_seek(file, id3, true);

    uint16_t n = storage_file_read(file, buf, READ_BUF_SIZE);
    if(n <= 0) goto out;
    int off = MP3FindSyncWord(buf, n);
    if(off < 0) goto out;
    MP3FrameInfo fi;
    if(MP3GetNextFrameInfo(h, &fi, buf + off) == 0 && fi.bitrate > 0) {
        /* Crude CBR estimate (file bytes / bitrate); VBR is off but fine for a
         * progress bar. */
        dur = (uint32_t)(((uint64_t)(fsize - id3) * 8 * 1000) / (uint64_t)fi.bitrate);
    }

out:
    if(h) MP3FreeDecoder(h);
    if(buf) furi_hal_psram_free(buf);
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return dur;
}

bool cast_mp3_play(const char* path) {
    if(!path) return false;
    cast_mp3_stop();

    FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
    bool used_psram = false;
    size_t actual_bytes = 0;
    CastMp3* d = furi_hal_psram_calloc_gate(
        1, sizeof(CastMp3), 1, &used_psram, &actual_bytes, &psram_status);
    if(!d) return false;

    d->read_buf = furi_hal_psram_alloc_gate(
        READ_BUF_SIZE, READ_BUF_SIZE_INTERNAL, &used_psram, &actual_bytes, &psram_status);
    d->pcm = furi_hal_psram_alloc_gate(
        PCM_BYTES_INTERNAL, PCM_BYTES_INTERNAL, &used_psram, &actual_bytes, &psram_status);
    if(!d->read_buf || !d->pcm) goto fail;
    d->hmp3 = MP3InitDecoder();
    if(!d->hmp3) goto fail;

    d->storage = furi_record_open(RECORD_STORAGE);
    d->file = storage_file_alloc(d->storage);
    if(!storage_file_open(d->file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        FURI_LOG_E(TAG, "open failed: %s", path);
        goto fail;
    }
    strncpy(d->path, path, sizeof(d->path) - 1);
    d->path[sizeof(d->path) - 1] = '\0';
    d->file_size = storage_file_size(d->file);
    d->file_pos = 0;
    d->read_left = 0;
    d->read_ptr = d->read_buf;
    d->eof = false;
    d->elapsed_ms = 0;
    d->duration_ms = 0;
    d->paused = false;
    d->pause_req = false;
    d->resume_req = false;
    d->seek_req = false;
    d->ended = false;
    d->channels = 2;

    /* Refuse cleanly when neither PSRAM nor the internal heap can hold the
     * decoder buffers + thread stack. */
    const bool psram_stack =
        furi_hal_psram_gate(8 * 1024, NULL, NULL) == FuriHalPsramAvailable;
    if(!psram_stack &&
       (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 12 * 1024 ||
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) <
            8 * 1024 + 2048))
        goto fail;

    d->playing = true;
    d->thread = furi_thread_alloc_ex_psram("CastMp3", 8 * 1024, mp3_task, d);
    if(!d->thread) goto fail;
    furi_thread_set_priority(d->thread, FuriThreadPriorityNormal);
    furi_thread_start(d->thread);
    g_mp3 = d;
    return true;

fail:
    d->playing = false;
    cast_mp3_free(d);
    return false;
}

void cast_mp3_pause(void) {
    if(g_mp3) g_mp3->pause_req = true;
}

void cast_mp3_resume(void) {
    if(g_mp3) g_mp3->resume_req = true;
}

void cast_mp3_seek(uint32_t target_ms) {
    CastMp3* d = g_mp3;
    if(!d || !d->playing) return;
    if(d->duration_ms == 0) return;
    if(target_ms > d->duration_ms) target_ms = d->duration_ms;
    d->seek_target_ms = target_ms;
    d->seek_req = true;
}

void cast_mp3_stop(void) {
    CastMp3* d = g_mp3;
    if(!d) return;
    g_mp3 = NULL;
    d->playing = false;
    cast_mp3_free(d);
}

bool cast_mp3_is_playing(void) {
    return g_mp3 && g_mp3->playing && !g_mp3->paused;
}

bool cast_mp3_is_paused(void) {
    return g_mp3 && g_mp3->paused;
}

bool cast_mp3_is_active(void) {
    return g_mp3 != NULL && g_mp3->playing;
}

bool cast_mp3_ended(void) {
    return g_mp3 && g_mp3->ended;
}

void cast_mp3_get_progress(uint32_t* elapsed_ms, uint32_t* duration_ms) {
    if(!g_mp3) {
        if(elapsed_ms) *elapsed_ms = 0;
        if(duration_ms) *duration_ms = 0;
        return;
    }
    if(elapsed_ms) *elapsed_ms = g_mp3->elapsed_ms;
    if(duration_ms) *duration_ms = g_mp3->duration_ms;
}
