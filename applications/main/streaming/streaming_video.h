#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "streaming_mp4.h"
#include "lib/tinyh264/streaming_h264.h"

/* Local MP4 video playback: reads H.264 samples from the SD card in bounded
 * chunks, decodes them with TinyH264 (H.264 Baseline / CAVLC) and publishes
 * a 128x50 monochrome XBM frame for the Flipper canvas. The audio track is
 * played in parallel by streaming_audio when it is MP3. */

typedef enum {
    StreamingVideoErrorNone = 0,
    StreamingVideoErrorRead,
    StreamingVideoErrorDecode,
    StreamingVideoErrorUnsupported,
    StreamingVideoErrorNoMemory,
    StreamingVideoErrorLargeNal,
    StreamingVideoErrorNoData,
} StreamingVideoError;

typedef struct StreamingVideo StreamingVideo;

/* True when free heap/PSRAM can hold the decoder object, NAL buffer and
 * picture frames for a width x height stream. Logs the measured numbers. */
bool streaming_video_have_ram(uint16_t width, uint16_t height);

/* Start decoding the MP4's H.264 video track from start_ms. Returns false
 * with a short on-screen reason when the track is not usable or cannot be
 * set up. */
bool streaming_video_start(
    StreamingMp4* mp4,
    uint32_t start_ms,
    char* reason,
    size_t reason_size);

void streaming_video_pause(void);
void streaming_video_resume(void);
void streaming_video_seek(uint32_t target_ms);
void streaming_video_stop(void);

bool streaming_video_is_active(void);
bool streaming_video_ended(void);
StreamingVideoError streaming_video_get_error(void);
void streaming_video_get_progress(uint32_t* elapsed_ms, uint32_t* duration_ms);

/* Copy the latest 128x50 XBM frame when one is ready (false otherwise). */
bool streaming_video_take_frame(uint8_t* out_xbm, uint32_t* out_seq);
