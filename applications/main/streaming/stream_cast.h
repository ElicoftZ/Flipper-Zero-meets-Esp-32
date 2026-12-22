#ifndef STREAM_CAST_H
#define STREAM_CAST_H

/* Streaming network playback engine (AirPlay speakers, Google Cast, DLNA).
 *
 * Ported from Sor3nt v2.0.0 Streaming (GPLv3). The UI (browser/action menu,
 * WiFi connect, device list and player) only talks to this module: it owns
 * discovery, the cast sessions, the HTTP range server and the AirPlay decoder.
 * Every buffer is bounded for the no-PSRAM Cardputer and freed on stop/exit.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define CAST_DEVICE_NAME_MAX 40
#define CAST_DEVICE_PATH_MAX 128
#define CAST_MAX_DEVICES     16

typedef enum {
    CastDeviceAirplay, /* RAOP receiver (audio only) */
    CastDeviceCast, /* Google Cast (audio + video) */
    CastDeviceDlna, /* DLNA MediaRenderer (audio + video) */
} CastDeviceType;

typedef struct {
    CastDeviceType type;
    char name[CAST_DEVICE_NAME_MAX];
    uint32_t ip; /* network byte order */
    uint16_t port;
    char av_control[CAST_DEVICE_PATH_MAX];
    char rc_control[CAST_DEVICE_PATH_MAX];
    bool has_cast;
    int et;
    int cn;
    bool needs_password;
} CastDevice;

typedef enum {
    CastScanIdle = 0,
    CastScanRunning,
    CastScanDone,
    CastScanNoDevices,
    CastScanTimeout,
    CastScanFailed,
    CastScanCancelled,
} CastScanResult;

typedef enum {
    CastPlayNone = 0,
    CastPlayAirplay,
    CastPlayCast,
    CastPlayDlna,
} CastPlayMode;

typedef enum {
    CastPlayStateIdle = 0,
    CastPlayStateConnecting,
    CastPlayStatePlaying,
    CastPlayStatePaused,
    CastPlayStateFailed,
} CastPlayState;

/* ---- discovery ---- */

/* Start a background discovery scan. audio_only selects AirPlay (music) plus
 * Cast/DLNA; video skips AirPlay results. cb is invoked from the scan thread
 * when the scan finishes (may post a view-dispatcher custom event). */
bool cast_scan_start(bool audio_only, void (*cb)(void*), void* ctx);

/* Run a cancellation + join (call on scene exit / app exit). Keeps the result
 * list until cast_scan_reset(). */
void cast_scan_cancel_join(void);

/* Poll the scan result without blocking. */
CastScanResult cast_scan_result(void);

/* Clear + free the device list (after Back / on app exit). */
void cast_scan_reset(void);

int cast_scan_count(void);
bool cast_scan_get(int index, CastDevice* out);

/* Short reason for a failed/timed-out scan ("" when none). */
const char* cast_scan_error(void);

/* ---- playback ---- */

/* Start casting `sd_path` (display basename `name`) to `device`.
 * `is_video` is true for .mp4. Returns false and fills `reason` (when
 * non-NULL) with a short on-screen reason. */
bool cast_play_start(
    const char* sd_path,
    const char* name,
    bool is_video,
    const CastDevice* device,
    char* reason,
    size_t reason_size);

void cast_play_toggle_pause(void);

/* Stop the cast, tell the TV to stop, close sockets and free all buffers.
 * Idempotent; keeps the last error string for the error screen. */
void cast_play_stop(void);

/* Call from the player scene tick. Updates progress/state and reaps finished
 * commands; async rejections land in `cast_play_error()`. */
void cast_play_tick(void);

void cast_play_get_progress(
    uint32_t* elapsed_ms,
    uint32_t* duration_ms,
    CastPlayState* state,
    bool* connecting);

/* Copy the displayed media title (extension stripped) / target device name. */
void cast_play_title(char* out, size_t out_size);
void cast_play_target(char* out, size_t out_size);

/* Short on-screen reason for an async failure ("" when none). */
const char* cast_play_error(void);

void cast_play_set_volume(uint8_t volume);

/* Stop everything and release the manager's buffers (on app exit). */
void cast_engine_deinit(void);

#endif /* STREAM_CAST_H */
