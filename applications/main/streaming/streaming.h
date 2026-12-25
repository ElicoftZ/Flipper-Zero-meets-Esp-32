#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include <furi.h>
#include <gui/gui.h>
#include <storage/storage.h>

#include "lib/tinyh264/streaming_h264.h"
#include "streaming_mp4.h"

#define STREAMING_TAG "Streaming"
#define STREAMING_ROOT "/ext"
#define STREAMING_NAME_MAX 64
#define STREAMING_PATH_MAX 256
#define STREAMING_BROWSER_MAX 32
#define STREAMING_QUEUE_MAX 24
#define STREAMING_QUEUE_NAME_MAX 64
#define STREAMING_DIR_MAX 160
#define STREAMING_NOTICE_MAX 64

/* RAM gates: the app refuses to open with an on-screen reason when internal
 * heap is below this, and playback checks its own budget before allocating
 * audio/video buffers. */
#define STREAMING_APP_MIN_FREE_INTERNAL (36 * 1024)
#define STREAMING_APP_MIN_LARGEST_INTERNAL (10 * 1024)
#define STREAMING_PLAY_MIN_FREE_INTERNAL (32 * 1024)
#define STREAMING_PLAY_MIN_LARGEST_INTERNAL (8 * 1024)
/* T-Embed (PSRAM): the app stack is already allocated when the gate runs and
 * entries/queue/video buffers live in PSRAM, so the internal floor only covers
 * UI/DMA scratch and task TCBs. */
#define STREAMING_APP_PSRAM_MIN_FREE_INTERNAL (16 * 1024)
#define STREAMING_APP_PSRAM_MIN_LARGEST_INTERNAL (8 * 1024)
#define STREAMING_PLAY_PSRAM_MIN_FREE_INTERNAL (12 * 1024)
#define STREAMING_PLAY_PSRAM_MIN_LARGEST_INTERNAL (6 * 1024)

/* UI timer tick: 10 Hz keeps the video preview smooth without repainting
 * the display at decode speed. */
#define STREAMING_UI_TICK_HZ 10

typedef enum {
    StreamingKindAudio, /* .mp3 */
    StreamingKindVideo, /* .mp4 */
} StreamingKind;

typedef enum {
    StreamingViewBrowser,
    StreamingViewPlayer,
    StreamingViewQueue,
    StreamingViewCast,
} StreamingView;

typedef enum {
    StreamingStateIdle,
    StreamingStatePlaying,
    StreamingStatePaused,
} StreamingState;

typedef struct {
    char name[STREAMING_NAME_MAX];
    bool is_dir;
    StreamingKind kind;
} StreamingEntry;

typedef struct {
    char dir[STREAMING_DIR_MAX];
    char names[STREAMING_QUEUE_MAX][STREAMING_QUEUE_NAME_MAX];
    uint8_t count;
    uint8_t current;
} StreamingQueue;

typedef struct StreamingApp {
    Storage* storage;
    FuriMutex* mutex;
    FuriMessageQueue* events;

    /* browser */
    StreamingEntry* entries; /* heap, STREAMING_BROWSER_MAX slots */
    int entry_count;
    int32_t entry_selected;
    int32_t entry_top;
    char dir[STREAMING_DIR_MAX];

    /* queue (built from the media files of the current folder) */
    StreamingQueue* queue; /* heap */
    StreamingView queue_return;
    int32_t queue_selected;
    int32_t queue_top;

    /* view + playback state shown on screen */
    StreamingView view;
    StreamingKind playing_kind;
    StreamingState state;
    char notice[STREAMING_NOTICE_MAX]; /* on-screen reason, empty = none */
    char title[STREAMING_NAME_MAX];
    uint32_t elapsed_ms;
    uint32_t duration_ms;
    uint8_t volume;
    StreamingMp4* mp4; /* opened MP4 container while a video plays */
    bool ended;
    bool has_audio;

    /* latest video frame snapshot (128x50 XBM) */
    uint8_t video_frame[STREAM_VIDEO_XBM_BYTES];
    uint32_t video_seq;
} StreamingApp;

typedef enum {
    StreamingEventTypeKey,
    StreamingEventTypeTick,
} StreamingEventType;

typedef struct {
    StreamingEventType type;
    InputEvent input;
} StreamingEvent;
