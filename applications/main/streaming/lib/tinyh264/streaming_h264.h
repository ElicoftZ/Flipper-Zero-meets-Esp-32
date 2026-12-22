#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* TinyH264 (H.264 Baseline / CAVLC) wrapper for the Streaming video player.
 *
 * The decoder outputs the 128x50 monochrome XBM the Flipper canvas draws.
 * Source: pschatzmann/TinyH264 (GPL-3.0), see lib/tinyh264/LICENSE and
 * CREDITS.md. */

#ifdef __cplusplus
extern "C" {
#endif

#define STREAM_VIDEO_W 128
#define STREAM_VIDEO_H 50
#define STREAM_VIDEO_XBM_BYTES ((STREAM_VIDEO_W / 8) * STREAM_VIDEO_H)

typedef struct StreamH264 StreamH264;

typedef enum {
    StreamH264StatusNeedData = 0,
    StreamH264StatusFrame = 1,
    StreamH264StatusError = -1,
    StreamH264StatusUnsupported = -2,
    StreamH264StatusNoMemory = -3,
} StreamH264Status;

/* Allocate the decoder object (no picture buffers yet). */
StreamH264* stream_h264_alloc(void);
void stream_h264_free(StreamH264* h264);

/* Size the picture buffers for a stream of width x height and reserve them.
 * Returns false when the allocation failed (out of memory). */
bool stream_h264_prepare(StreamH264* h264, uint16_t width, uint16_t height);

/* Reset the decoder for a seek: drops reference pictures and the cached
 * SPS/PPS so the next write() starts from a fresh stream. */
void stream_h264_reset(StreamH264* h264);

/* Feed one Annex-B NAL unit (start code + NAL payload). Returns
 * StreamH264StatusFrame when a new 128x50 XBM frame is ready, NeedData
 * otherwise, or a negative error status. */
int stream_h264_write(StreamH264* h264, const uint8_t* annexb, size_t len);

/* The most recent 128x50 XBM frame (valid after StreamH264StatusFrame). */
const uint8_t* stream_h264_xbm(StreamH264* h264);

/* Native decoded picture dimensions (0 until the first frame). */
void stream_h264_get_size(StreamH264* h264, uint16_t* width, uint16_t* height);

#ifdef __cplusplus
}
#endif
