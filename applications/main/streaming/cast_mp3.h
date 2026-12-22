#ifndef CAST_MP3_H
#define CAST_MP3_H

/* AirPlay-side MP3 decoder: Helix MP3 → stereo int16 PCM → RAOP sender.
 *
 * Ported from Sor3nt v2.0.0 Streaming (GPLv3). Only plain .mp3 files are
 * decoded here (AirPlay is audio only). Buffers are allocated on play() and
 * freed on stop(), so nothing is held while the browser/device list is open.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Start decoding `path` and pushing PCM into the active RAOP session. */
bool cast_mp3_play(const char* path);

void cast_mp3_pause(void);
void cast_mp3_resume(void);
void cast_mp3_seek(uint32_t target_ms);

/* Stop the decoder thread and free every buffer/source. Idempotent. */
void cast_mp3_stop(void);

bool cast_mp3_is_playing(void);
bool cast_mp3_is_paused(void);
bool cast_mp3_is_active(void);
bool cast_mp3_ended(void);

void cast_mp3_get_progress(uint32_t* elapsed_ms, uint32_t* duration_ms);

/* Probe the MP3 duration (ms) straight from the file, without playing it.
 * Returns 0 if unknown. Used for the DLNA/Cast progress bar, where the ESP
 * only serves the file and never decodes it. */
uint32_t cast_mp3_probe_duration_ms(const char* path);

#endif /* CAST_MP3_H */
