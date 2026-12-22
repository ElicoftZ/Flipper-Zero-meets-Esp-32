#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include <furi.h>
#include <storage/storage.h>

struct StreamingMp4;

/* Streaming audio decoder: MP3 through libhelix into the board speaker path
 * (furi_hal_speaker_pcm_* → I2S / ES8311 on Cardputer-ADV).
 *
 * The source is either a plain .mp3 file on the SD card or the MP3 audio
 * track of an .mp4 container. Files are read in bounded chunks (8 KB read
 * buffer, 4 KB refill); every buffer is allocated in start() and freed in
 * stop()/deinit(). */

typedef void (*StreamingAudioEndedCallback)(void* context);

/* Reset the module (no allocation yet). Safe to call more than once. */
bool streaming_audio_init(void);
void streaming_audio_deinit(void);

/* Start decoding a plain .mp3 file through the speaker. On failure the
 * reason string (when non-NULL) carries a short on-screen explanation. */
bool streaming_audio_start_file(const char* path, char* reason, size_t reason_size);

/* Start decoding the MP3 audio track of an opened MP4. `start_ms` is the
 * initial position (seek target) and `duration_ms` the track duration. */
bool streaming_audio_start_mp4(
    struct StreamingMp4* mp4,
    uint32_t start_ms,
    uint32_t duration_ms,
    char* reason,
    size_t reason_size);

void streaming_audio_pause(void);
void streaming_audio_resume(void);

/* Seek to an absolute position in ms; no-op while nothing is playing or
 * when the duration is still unknown. */
void streaming_audio_seek(uint32_t target_ms);

/* Stop the decoder thread and free the decoder, buffers and speaker
 * ownership. Safe to call repeatedly. */
void streaming_audio_stop(void);

bool streaming_audio_is_playing(void);
bool streaming_audio_is_paused(void);
bool streaming_audio_is_active(void);
bool streaming_audio_ended(void);

void streaming_audio_set_ended_callback(StreamingAudioEndedCallback cb, void* context);
void streaming_audio_get_progress(uint32_t* elapsed_ms, uint32_t* duration_ms);
void streaming_audio_set_volume(uint8_t volume);
