#include "streaming_h264.h"

#include <new>
#include <string.h>

#include <esp_heap_caps.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wtype-limits"
#include "TinyH264Decoder.h"
#pragma GCC diagnostic pop

using namespace tinyh264;

namespace {

/* 4x4 ordered dithering threshold used to turn the luma plane into the
 * 1-bit Flipper canvas image. */
const uint8_t kBayer4[4][4] = {
    {0, 8, 2, 10},
    {12, 4, 14, 6},
    {3, 11, 1, 9},
    {15, 7, 13, 5},
};

inline void set_xbm_bit(uint8_t* xbm, int x, int y) {
    const int stride = STREAM_VIDEO_W / 8;
    xbm[(size_t)y * stride + (size_t)(x >> 3)] |= (uint8_t)(1u << (x & 7));
}

} // namespace

struct StreamH264 {
    TinyH264Decoder<PSRAMAllocatorESP32<uint8_t>> decoder;
    uint8_t xbm[STREAM_VIDEO_XBM_BYTES];
    volatile bool frame_ready;
    uint16_t width;
    uint16_t height;

    StreamH264() : decoder(), frame_ready(false), width(0), height(0) {
        memset(xbm, 0, sizeof(xbm));
    }

    static void frame_cb(TinyH264Decoder<PSRAMAllocatorESP32<uint8_t>>& d, void* user_data) {
        StreamH264* self = static_cast<StreamH264*>(user_data);
        if(!self) return;

        const int sw = d.width();
        const int sh = d.height();
        if(sw <= 0 || sh <= 0) return;
        self->width = (uint16_t)sw;
        self->height = (uint16_t)sh;

        int dw, dh;
        if((int64_t)sw * STREAM_VIDEO_H >= (int64_t)sh * STREAM_VIDEO_W) {
            dw = STREAM_VIDEO_W;
            dh = (int)((int64_t)sh * STREAM_VIDEO_W / sw);
        } else {
            dh = STREAM_VIDEO_H;
            dw = (int)((int64_t)sw * STREAM_VIDEO_H / sh);
        }
        if(dw < 2) dw = 2;
        if(dh < 2) dh = 2;
        if(dw > STREAM_VIDEO_W) dw = STREAM_VIDEO_W;
        if(dh > STREAM_VIDEO_H) dh = STREAM_VIDEO_H;
        const int ox = (STREAM_VIDEO_W - dw) / 2;
        const int oy = (STREAM_VIDEO_H - dh) / 2;

        memset(self->xbm, 0, sizeof(self->xbm));
        const uint8_t* y_plane = d.y();
        const int stride = d.strideY();
        for(int y = 0; y < dh; y++) {
            int sy = (int)(((int64_t)y * sh) / dh);
            if(sy >= sh) sy = sh - 1;
            const uint8_t* row = y_plane + (size_t)sy * (size_t)stride;
            for(int x = 0; x < dw; x++) {
                int sx = (int)(((int64_t)x * sw) / dw);
                if(sx >= sw) sx = sw - 1;
                const uint8_t luma = row[sx];
                const int px = ox + x;
                const int py = oy + y;
                const uint8_t thr =
                    (uint8_t)(kBayer4[py & 3][px & 3] * 16 + 8);
                /* XBM bit 1 is the canvas foreground (ink): set it for dark
                 * luma so the picture keeps its normal polarity in both the
                 * light and dark themes. */
                if(luma < thr) set_xbm_bit(self->xbm, px, py);
            }
        }
        self->frame_ready = true;
    }
};

StreamH264* stream_h264_alloc(void) {
    /* StreamH264 embeds TinyH264Decoder, which carries a ~16 KB NAL scratch
     * buffer. On PSRAM boards keep that object in PSRAM so video playback fits
     * beside WiFi; the decoder's picture buffers already use PSRAMAllocator.
     * Fall back to internal RAM on no-PSRAM boards. */
    void* mem = heap_caps_calloc(
        1, sizeof(StreamH264), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if(!mem) {
        mem = heap_caps_calloc(
            1, sizeof(StreamH264), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if(!mem) return nullptr;
    StreamH264* h = new(mem) StreamH264();
    h->decoder.setCallback(StreamH264::frame_cb, h);
    return h;
}

void stream_h264_free(StreamH264* h264) {
    if(!h264) return;
    h264->~StreamH264();
    heap_caps_free(h264);
}

bool stream_h264_prepare(StreamH264* h264, uint16_t width, uint16_t height) {
    if(!h264 || width == 0 || height == 0) return false;
    /* Round up to the macroblock grid; both dimensions must be >= 16. */
    int mw = ((int)width + 15) & ~15;
    int mh = ((int)height + 15) & ~15;
    if(mw < 16) mw = 16;
    if(mh < 16) mh = 16;
    if(mw > 1280) mw = 1280;
    if(mh > 720) mh = 720;

    h264->decoder.setMaxDimension(mw, mh);
    h264->decoder.setMaxRefFrames(1);
    h264->decoder.setScaleFactor(1.0f);
    h264->decoder.setByteSwap(false);
    h264->decoder.setCallback(StreamH264::frame_cb, h264);
    h264->frame_ready = false;
    h264->width = 0;
    h264->height = 0;
    return h264->decoder.begin();
}

void stream_h264_reset(StreamH264* h264) {
    if(!h264) return;
    h264->decoder.end();
    h264->frame_ready = false;
    h264->decoder.setCallback(StreamH264::frame_cb, h264);
}

int stream_h264_write(StreamH264* h264, const uint8_t* annexb, size_t len) {
    if(!h264 || !annexb || len == 0) return StreamH264StatusNeedData;
    h264->frame_ready = false;
    TinyH264Decoder<PSRAMAllocatorESP32<uint8_t>>::Status st =
        h264->decoder.write(annexb, len);
    if(h264->frame_ready) return StreamH264StatusFrame;
    switch(st) {
    case TinyH264Decoder<PSRAMAllocatorESP32<uint8_t>>::Status::kFrameReady:
        return StreamH264StatusFrame;
    case TinyH264Decoder<PSRAMAllocatorESP32<uint8_t>>::Status::kNeedMoreData:
        return StreamH264StatusNeedData;
    case TinyH264Decoder<PSRAMAllocatorESP32<uint8_t>>::Status::kUnsupported:
        return StreamH264StatusUnsupported;
    case TinyH264Decoder<PSRAMAllocatorESP32<uint8_t>>::Status::kAllocationError:
        return StreamH264StatusNoMemory;
    case TinyH264Decoder<PSRAMAllocatorESP32<uint8_t>>::Status::kError:
    default:
        return StreamH264StatusError;
    }
}

const uint8_t* stream_h264_xbm(StreamH264* h264) {
    if(!h264) return nullptr;
    return h264->xbm;
}

void stream_h264_get_size(StreamH264* h264, uint16_t* width, uint16_t* height) {
    if(!h264) {
        if(width) *width = 0;
        if(height) *height = 0;
        return;
    }
    if(width) *width = h264->width;
    if(height) *height = h264->height;
}
