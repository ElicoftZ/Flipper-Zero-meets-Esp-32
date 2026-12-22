#include "stream_cast.h"
#include "airplay_mdns.h"
#include "airplay_raop.h"
#include "cast_client.h"
#include "cast_mp3.h"
#include "dlna_render.h"
#include "dlna_ssdp.h"
#include "../wlan_app/wlan_hal.h"

#include <furi.h>
#include <storage/storage.h>
#include <esp_heap_caps.h>
#include <furi_hal_memory.h>
#include <lwip/sockets.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>

#define TAG "StreamCast"

#define CAST_MAX_DEVICES_INTERNAL 4
#define CAST_SCAN_THREAD_STACK    8192

typedef enum {
    CastDlnaCmdNone = 0,
    CastDlnaCmdPlay,
    CastDlnaCmdPause,
    CastDlnaCmdResume,
    CastDlnaCmdStop,
    CastDlnaCmdSeek,
    CastDlnaCmdPoll,
    CastDlnaCmdVolume,
} CastDlnaCmd;

typedef struct {
    /* discovery */
    CastDevice* devices; /* allocated for the scan lifetime */
    int device_count;
    int device_cap;
    bool scan_audio_only;
    FuriThread* scan_thread;
    volatile bool scan_busy;
    volatile bool scan_cancel;
    volatile CastScanResult scan_result;
    char scan_error[48];
    void (*scan_done_cb)(void*);
    void* scan_done_ctx;

    /* playback */
    CastPlayMode mode;
    volatile CastPlayState state;
    char path[256];
    char name[128]; /* basename with extension (served URL name) */
    char title[96]; /* display title without extension */
    bool is_video;
    CastDevice device;
    bool have_device;
    bool httpd_up;
    uint8_t volume;
    uint32_t elapsed_ms;
    uint32_t duration_ms;
    char error[64];

    /* async DLNA SOAP command */
    FuriThread* cmd_thread;
    volatile bool cmd_busy;
    volatile bool cmd_result;
    volatile bool play_failed;
    volatile int pending_cmd;
    volatile uint32_t pending_seek;
    uint32_t dlna_play_tick;
    bool dlna_pos_from_soap;
    uint8_t tick_div;
} CastManager;

static CastManager g = {.volume = 80};

static inline uint32_t ms_to_ticks(uint32_t ms) {
    return (uint32_t)((uint64_t)ms * furi_kernel_get_tick_frequency() / 1000);
}
static inline uint32_t ticks_to_ms(uint32_t ticks) {
    return (uint32_t)((uint64_t)ticks * 1000 / furi_kernel_get_tick_frequency());
}

/* ---------------- MP4 duration probe (for the DLNA/Cast progress bar) ---------------- */

/* Parse an MP4 'moov/mvhd' box for the movie duration (ms). DLNA/Cast renderers
 * rarely report position for video, so we need a local estimate for the bar.
 * Returns 0 if not found. Runs in the UI thread (storage IO only, no lwIP). */
static uint32_t mp4_probe_duration_ms(const char* path) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    uint32_t dur_ms = 0;

    if(!storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) goto out;
    uint64_t fsize = storage_file_size(file);

    /* Top-level boxes: [u32 size][4 char type][payload]. Find 'moov', then its
     * 'mvhd' child (timescale + duration). size==1 -> 64-bit largesize follows;
     * size==0 -> box runs to EOF. */
    uint64_t off = 0;
    while(off + 8 <= fsize) {
        uint8_t hdr[8];
        if(!storage_file_seek(file, (uint32_t)off, true)) break;
        if(storage_file_read(file, hdr, 8) != 8) break;
        uint64_t sz = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                      ((uint32_t)hdr[2] << 8) | hdr[3];
        uint64_t body = off + 8;
        if(sz == 1) {
            uint8_t ext[8];
            if(storage_file_read(file, ext, 8) != 8) break;
            sz = 0;
            for(int i = 0; i < 8; i++) sz = (sz << 8) | ext[i];
            body = off + 16;
        } else if(sz == 0) {
            sz = fsize - off;
        }
        if(sz < (body - off)) break;

        if(memcmp(hdr + 4, "moov", 4) == 0) {
            uint64_t coff = body;
            uint64_t cend = off + sz;
            while(coff + 8 <= cend) {
                uint8_t ch[8];
                if(!storage_file_seek(file, (uint32_t)coff, true)) break;
                if(storage_file_read(file, ch, 8) != 8) break;
                uint64_t csz = ((uint32_t)ch[0] << 24) | ((uint32_t)ch[1] << 16) |
                               ((uint32_t)ch[2] << 8) | ch[3];
                if(csz == 0) csz = cend - coff;
                if(csz < 8) break;
                if(memcmp(ch + 4, "mvhd", 4) == 0) {
                    uint8_t mv[32];
                    if(storage_file_read(file, mv, sizeof(mv)) == (uint16_t)sizeof(mv)) {
                        uint32_t timescale;
                        uint64_t duration;
                        if(mv[0] == 1) {
                            timescale = ((uint32_t)mv[20] << 24) | ((uint32_t)mv[21] << 16) |
                                        ((uint32_t)mv[22] << 8) | mv[23];
                            duration = 0;
                            for(int i = 24; i < 32; i++) duration = (duration << 8) | mv[i];
                        } else {
                            timescale = ((uint32_t)mv[12] << 24) | ((uint32_t)mv[13] << 16) |
                                        ((uint32_t)mv[14] << 8) | mv[15];
                            duration = ((uint32_t)mv[16] << 24) | ((uint32_t)mv[17] << 16) |
                                       ((uint32_t)mv[18] << 8) | mv[19];
                        }
                        if(timescale > 0)
                            dur_ms = (uint32_t)(((uint64_t)duration * 1000) / timescale);
                    }
                    break;
                }
                coff += csz;
            }
            break;
        }
        off += sz;
    }

out:
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return dur_ms;
}

/* ---------------- discovery ---------------- */

static void scan_add_device(const CastDevice* d) {
    if(g.device_count >= g.device_cap) return;
    g.devices[g.device_count++] = *d;
}

static void scan_set_error(const char* text) {
    if(text) {
        strncpy(g.scan_error, text, sizeof(g.scan_error) - 1);
        g.scan_error[sizeof(g.scan_error) - 1] = '\0';
    } else {
        g.scan_error[0] = '\0';
    }
}

static int32_t cast_scan_thread(void* ctx) {
    UNUSED(ctx);

    if(!wlan_hal_is_connected()) {
        g.scan_result = CastScanFailed;
        scan_set_error("WiFi is off");
        goto done;
    }

    bool any_fail = false;

    /* AirPlay receivers (audio only). The mDNS multicast also has a valuable
     * side effect: it wakes DLNA/Cast renderers out of WiFi power-save so they
     * reliably answer the SSDP scan below. For video we still fire a short
     * query purely for that wake-up and discard the results. */
    if(g.scan_audio_only) {
        AirplayDevice ad[AIRPLAY_MAX_DEVICES];
        int n = airplay_mdns_scan(ad, AIRPLAY_MAX_DEVICES, 2500);
        if(n < 0) {
            any_fail = true;
        } else {
            for(int i = 0; i < n && !g.scan_cancel; i++) {
                CastDevice cd;
                memset(&cd, 0, sizeof(cd));
                cd.type = CastDeviceAirplay;
                strncpy(cd.name, ad[i].name, sizeof(cd.name) - 1);
                cd.ip = ad[i].ip;
                cd.port = ad[i].port;
                cd.et = ad[i].et;
                cd.cn = ad[i].cn;
                cd.needs_password = ad[i].needs_password;
                scan_add_device(&cd);
            }
        }
    } else if(!g.scan_cancel && wlan_hal_is_connected()) {
        AirplayDevice ad[AIRPLAY_MAX_DEVICES];
        (void)airplay_mdns_scan(ad, AIRPLAY_MAX_DEVICES, 1200);
    }

    /* Cast + DLNA renderers (both audio and video). SSDP is lossy and renderers
     * in WiFi power-save usually miss the first scan — retry once when nothing
     * turned up so the user needn't scan twice by hand. */
    if(!g.scan_cancel && wlan_hal_is_connected()) {
        DlnaDevice dd[DLNA_MAX_DEVICES];
        int m = dlna_ssdp_scan(dd, DLNA_MAX_DEVICES, 5000);
        if(m == 0 && !g.scan_cancel && wlan_hal_is_connected()) {
            m = dlna_ssdp_scan(dd, DLNA_MAX_DEVICES, 5000);
        }
        if(m < 0) {
            any_fail = true;
        } else {
            for(int i = 0; i < m && !g.scan_cancel; i++) {
                CastDevice cd;
                memset(&cd, 0, sizeof(cd));
                cd.type = dd[i].has_cast ? CastDeviceCast : CastDeviceDlna;
                strncpy(cd.name, dd[i].name, sizeof(cd.name) - 1);
                cd.ip = dd[i].ip;
                cd.port = dd[i].port;
                strncpy(cd.av_control, dd[i].av_control, sizeof(cd.av_control) - 1);
                strncpy(cd.rc_control, dd[i].rc_control, sizeof(cd.rc_control) - 1);
                cd.has_cast = dd[i].has_cast;
                scan_add_device(&cd);
            }
        }
    }

    if(g.scan_cancel) {
        g.scan_result = CastScanCancelled;
    } else if(!wlan_hal_is_connected()) {
        g.scan_result = CastScanFailed;
        scan_set_error("WiFi is off");
    } else if(g.device_count > 0) {
        g.scan_result = CastScanDone;
    } else if(any_fail) {
        g.scan_result = CastScanTimeout;
        scan_set_error("Discovery timed out");
    } else {
        g.scan_result = CastScanNoDevices;
    }

done:
    g.scan_busy = false;
    if(g.scan_done_cb) g.scan_done_cb(g.scan_done_ctx);
    return 0;
}

bool cast_scan_start(bool audio_only, void (*cb)(void*), void* ctx) {
    if(g.scan_busy) return false;
    if(!g.devices) {
        FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
        bool used_psram = false;
        size_t actual_bytes = 0;
        g.devices = furi_hal_psram_calloc_gate(
            CAST_MAX_DEVICES,
            sizeof(CastDevice),
            CAST_MAX_DEVICES_INTERNAL,
            &used_psram,
            &actual_bytes,
            &psram_status);
        g.device_cap = g.devices ? (int)(actual_bytes / sizeof(CastDevice)) : 0;
        if(g.devices && !used_psram) {
            FURI_LOG_I(
                TAG,
                "discovery table: %s; using %d internal slots",
                furi_hal_psram_status_text(psram_status),
                g.device_cap);
        }
        if(!g.devices) {
            g.scan_result = CastScanFailed;
            scan_set_error("Not enough RAM\nfor discovery");
            return false;
        }
    }
    /* Reap the FuriThread of a previous completed scan (join is immediate). */
    if(g.scan_thread) {
        furi_thread_join(g.scan_thread);
        furi_thread_free(g.scan_thread);
        g.scan_thread = NULL;
    }
    g.device_count = 0;
    g.scan_audio_only = audio_only;
    g.scan_done_cb = cb;
    g.scan_done_ctx = ctx;
    g.scan_cancel = false;
    g.scan_error[0] = '\0';
    g.scan_result = CastScanRunning;

    /* Refuse cleanly instead of panicking when neither PSRAM nor the internal
     * heap can hold the scan thread stack (FuriThread's xTaskCreateStatic
     * would fail hard). */
    const bool psram_stack =
        furi_hal_psram_gate(CAST_SCAN_THREAD_STACK, NULL, NULL) == FuriHalPsramAvailable;
    if(!psram_stack &&
       heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) <
           CAST_SCAN_THREAD_STACK + 2048) {
        g.scan_result = CastScanFailed;
        scan_set_error("Not enough RAM\nfor discovery");
        return false;
    }

    g.scan_busy = true;
    g.scan_thread =
        furi_thread_alloc_ex_psram("CastScan", CAST_SCAN_THREAD_STACK, cast_scan_thread, NULL);
    if(!g.scan_thread) {
        g.scan_busy = false;
        g.scan_result = CastScanFailed;
        scan_set_error("Not enough RAM\nfor discovery");
        return false;
    }
    furi_thread_start(g.scan_thread);
    return true;
}

void cast_scan_cancel_join(void) {
    g.scan_cancel = true;
    airplay_mdns_cancel();
    dlna_ssdp_cancel();
    if(g.scan_thread) {
        furi_thread_join(g.scan_thread);
        furi_thread_free(g.scan_thread);
        g.scan_thread = NULL;
    }
    if(g.scan_result == CastScanRunning) g.scan_result = CastScanCancelled;
    g.scan_busy = false;
}

void cast_scan_reset(void) {
    cast_scan_cancel_join();
    if(g.devices) {
        furi_hal_psram_free(g.devices);
        g.devices = NULL;
    }
    g.device_cap = 0;
    g.device_count = 0;
    g.scan_result = CastScanIdle;
    g.scan_error[0] = '\0';
    g.scan_done_cb = NULL;
    g.scan_done_ctx = NULL;
}

CastScanResult cast_scan_result(void) {
    return g.scan_result;
}

int cast_scan_count(void) {
    return g.device_count;
}

bool cast_scan_get(int index, CastDevice* out) {
    if(!out || index < 0 || index >= g.device_count || !g.devices) return false;
    *out = g.devices[index];
    return true;
}

const char* cast_scan_error(void) {
    return g.scan_error;
}

/* ---------------- DLNA async SOAP command ---------------- */

static void set_play_error(const char* text) {
    strncpy(g.error, text ? text : "", sizeof(g.error) - 1);
    g.error[sizeof(g.error) - 1] = '\0';
}

static void cmd_do_soap(void* ctx) {
    UNUSED(ctx);
    DlnaTarget t;
    t.ip = g.device.ip;
    t.port = g.device.port;
    t.av_control = g.device.av_control;
    t.rc_control = g.device.rc_control;
    bool ok = false;

    switch(g.pending_cmd) {
    case CastDlnaCmdPlay: {
        char url[448];
        dlna_render_media_url(wlan_hal_get_own_ip(), url, sizeof(url));
        ok = dlna_soap_set_and_play(&t, url, g.title);
        if(!ok) g.play_failed = true;
        break;
    }
    case CastDlnaCmdPause:
        ok = dlna_soap_pause(&t);
        break;
    case CastDlnaCmdResume:
        ok = dlna_soap_play(&t);
        break;
    case CastDlnaCmdStop:
        ok = dlna_soap_stop(&t);
        break;
    case CastDlnaCmdSeek:
        ok = dlna_soap_seek(&t, g.pending_seek);
        break;
    case CastDlnaCmdPoll: {
        uint32_t el = 0, dur = 0;
        ok = dlna_soap_get_position(&t, &el, &dur);
        if(ok && el > 0) {
            /* This renderer has a working GetPositionInfo → use it and re-sync
             * the local clock so the two never drift apart. */
            g.dlna_pos_from_soap = true;
            g.elapsed_ms = el;
            g.dlna_play_tick = furi_get_tick() - ms_to_ticks(el);
            if(dur > 0) g.duration_ms = dur;
        }
        break;
    }
    case CastDlnaCmdVolume:
        ok = dlna_soap_set_volume(&t, g.volume);
        break;
    default:
        break;
    }
    g.cmd_result = ok;
}

static int32_t cmd_thread_fn(void* ctx) {
    UNUSED(ctx);
    if(!wlan_hal_run_in_worker(cmd_do_soap, NULL)) {
        if(g.pending_cmd == CastDlnaCmdPlay) g.play_failed = true;
        g.cmd_result = false;
    }
    g.cmd_busy = false;
    return 0;
}

static void cmd_join(void) {
    if(g.cmd_thread) {
        furi_thread_join(g.cmd_thread);
        furi_thread_free(g.cmd_thread);
        g.cmd_thread = NULL;
    }
    g.cmd_busy = false;
}

static bool cmd_start(CastDlnaCmd cmd) {
    if(g.cmd_busy) return false;
    if(!g.have_device) return false;
    if(g.cmd_thread) cmd_join();
    const bool psram_stack =
        furi_hal_psram_gate(4096, NULL, NULL) == FuriHalPsramAvailable;
    if(!psram_stack &&
       heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 4096 + 2048)
        return false;
    g.pending_cmd = cmd;
    g.cmd_busy = true;
    g.cmd_result = false;
    g.cmd_thread =
        furi_thread_alloc_ex_psram("CastDlnaCmd", 4096, cmd_thread_fn, NULL);
    if(!g.cmd_thread) {
        g.cmd_busy = false;
        return false;
    }
    furi_thread_start(g.cmd_thread);
    return true;
}

/* ---------------- HTTP server (Cast/DLNA) ---------------- */

static bool ensure_httpd(void) {
    if(g.httpd_up) return true;
    uint32_t ip = wlan_hal_get_own_ip();
    if(!ip) return false;
    if(dlna_render_httpd_start(ip)) {
        g.httpd_up = true;
        return true;
    }
    return false;
}

static void httpd_stop_on_worker(void* ctx) {
    UNUSED(ctx);
    dlna_render_httpd_stop();
}

static void stop_httpd(void) {
    if(!g.httpd_up) return;
    wlan_hal_run_in_worker(httpd_stop_on_worker, NULL);
    g.httpd_up = false;
}

/* ---------------- playback ---------------- */

static void strip_extension(const char* name, char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    strncpy(out, name ? name : "", out_size - 1);
    out[out_size - 1] = '\0';
    size_t len = strlen(out);
    if(len >= 4 && (strcasecmp(out + len - 4, ".mp3") == 0 ||
                    strcasecmp(out + len - 4, ".mp4") == 0)) {
        out[len - 4] = '\0';
    }
}

bool cast_play_start(
    const char* sd_path,
    const char* name,
    bool is_video,
    const CastDevice* device,
    char* reason,
    size_t reason_size) {
    if(!sd_path || !name || !device) return false;
    cast_play_stop();
    g.error[0] = '\0';

    strncpy(g.path, sd_path, sizeof(g.path) - 1);
    g.path[sizeof(g.path) - 1] = '\0';
    strncpy(g.name, name, sizeof(g.name) - 1);
    g.name[sizeof(g.name) - 1] = '\0';
    strip_extension(name, g.title, sizeof(g.title));
    g.is_video = is_video;
    g.device = *device;
    g.have_device = true;
    g.elapsed_ms = 0;
    g.duration_ms = 0;
    g.play_failed = false;
    g.dlna_pos_from_soap = false;
    g.tick_div = 0;

    if(!wlan_hal_is_connected()) {
        set_play_error("WiFi is off");
        goto fail;
    }

    if(g.device.type == CastDeviceAirplay) {
        if(g.is_video) {
            set_play_error("AirPlay is audio only");
            goto fail;
        }
        /* The RAOP sender only streams UNENCRYPTED PCM (et=0). Receivers that
         * require encryption (et>0) can't be used → show an error instead of
         * blindly opening the player. et=-1 (unknown) is tried optimistically. */
        if(g.device.et > 0) {
            set_play_error("Encrypted PCM audio\nis not supported");
            goto fail;
        }
        uint32_t local = wlan_hal_get_own_ip();
        if(!airplay_raop_start(g.device.ip, g.device.port, local)) {
            const char* re = airplay_raop_error();
            if(re && re[0]) {
                set_play_error(re);
            } else if(airplay_raop_was_airplay2()) {
                set_play_error("AirPlay 2 device\nis not supported");
            } else {
                set_play_error("AirPlay connection\nfailed");
            }
            goto fail;
        }
        airplay_raop_set_volume(g.volume);
        airplay_raop_set_metadata(g.title, 0);
        if(!cast_mp3_play(g.path)) {
            airplay_raop_stop();
            set_play_error("Cannot open file");
            goto fail;
        }
        g.mode = CastPlayAirplay;
        g.state = CastPlayStatePlaying;
        wlan_hal_heap_trace(TAG, "Cast", "play start");
        return true;
    }

    if(g.device.type == CastDeviceCast) {
        uint32_t local = wlan_hal_get_own_ip();
        if(!ensure_httpd()) {
            set_play_error("Not enough RAM\nfor streaming");
            goto fail;
        }
        dlna_render_set_file(g.path, g.name);
        char url[448];
        dlna_render_media_url(local, url, sizeof(url));
        const char* mime = dlna_render_mime_for(g.name);
        CastState cs = cast_state();
        if(cs == CastStateIdle || cs == CastStateFailed) {
            cast_stop();
            if(!cast_start(g.device.ip, CAST_PORT, url, mime, g.title)) {
                stop_httpd();
                const char* ce = cast_error();
                set_play_error(ce[0] ? ce : "Cast connection\nfailed");
                goto fail;
            }
        } else {
            cast_load(url, mime, g.title);
        }
        g.mode = CastPlayCast;
        g.state = CastPlayStateConnecting;
        wlan_hal_heap_trace(TAG, "Cast", "play start");
        return true;
    }

    if(g.device.type == CastDeviceDlna) {
        if(!g.device.av_control[0]) {
            set_play_error("DLNA control URL\nmissing");
            goto fail;
        }
        /* Probe the duration BEFORE the HTTP server + its 10-16 KB stack come
         * up so the peak heap on the no-PSRAM Cardputer stays low. */
        g.duration_ms = g.is_video ? mp4_probe_duration_ms(g.path) :
                                     cast_mp3_probe_duration_ms(g.path);
        if(!ensure_httpd()) {
            set_play_error("Not enough RAM\nfor streaming");
            goto fail;
        }
        dlna_render_set_file(g.path, g.name);
        if(!cmd_start(CastDlnaCmdPlay)) {
            stop_httpd();
            set_play_error("Not enough RAM\nfor streaming");
            goto fail;
        }
        g.dlna_play_tick = furi_get_tick();
        g.dlna_pos_from_soap = false;
        g.mode = CastPlayDlna;
        g.state = CastPlayStatePlaying;
        wlan_hal_heap_trace(TAG, "Cast", "play start");
        return true;
    }

    set_play_error("Unknown device");
fail:
    if(reason && reason_size) {
        strncpy(reason, g.error[0] ? g.error : "Cannot start cast", reason_size - 1);
        reason[reason_size - 1] = '\0';
    }
    return false;
}

void cast_play_toggle_pause(void) {
    if(g.mode == CastPlayNone) return;
    if(g.state == CastPlayStateFailed || g.state == CastPlayStateIdle) return;

    switch(g.mode) {
    case CastPlayAirplay:
        if(g.state == CastPlayStatePlaying) {
            cast_mp3_pause();
            g.state = CastPlayStatePaused;
        } else if(g.state == CastPlayStatePaused) {
            cast_mp3_resume();
            g.state = CastPlayStatePlaying;
        }
        break;

    case CastPlayCast:
        if(cast_state() == CastStateConnecting) return; /* ignore until ready */
        if(g.state == CastPlayStatePlaying) {
            cast_ctrl_pause();
            g.state = CastPlayStatePaused;
        } else if(g.state == CastPlayStatePaused) {
            cast_ctrl_play();
            g.state = CastPlayStatePlaying;
        }
        break;

    case CastPlayDlna:
        if(g.cmd_busy) return;
        if(g.state == CastPlayStatePlaying) {
            if(cmd_start(CastDlnaCmdPause)) g.state = CastPlayStatePaused;
        } else if(g.state == CastPlayStatePaused) {
            if(cmd_start(CastDlnaCmdResume)) {
                g.state = CastPlayStatePlaying;
                /* resume the local clock from the frozen elapsed time */
                g.dlna_play_tick = furi_get_tick() - ms_to_ticks(g.elapsed_ms);
            }
        }
        break;

    default:
        break;
    }
}

void cast_play_tick(void) {
    if(g.mode == CastPlayNone) return;

    if(!wlan_hal_is_connected()) {
        set_play_error("WiFi is off");
        g.state = CastPlayStateFailed;
        return;
    }

    if(g.mode == CastPlayAirplay) {
        if(!airplay_raop_is_active() && g.state != CastPlayStateIdle) {
            set_play_error("AirPlay connection\nlost");
            g.state = CastPlayStateFailed;
            return;
        }
        uint32_t el = 0, dur = 0;
        cast_mp3_get_progress(&el, &dur);
        g.elapsed_ms = el;
        if(dur > 0) g.duration_ms = dur;
        if(cast_mp3_is_paused())
            g.state = CastPlayStatePaused;
        else if(cast_mp3_is_playing())
            g.state = CastPlayStatePlaying;

        if(cast_mp3_ended()) {
            cast_mp3_stop();
            airplay_raop_stop();
            g.mode = CastPlayNone;
            g.state = CastPlayStateIdle;
            g.elapsed_ms = 0;
            return;
        }
        /* push title/position to the AirPlay receiver ~1 Hz */
        if(++g.tick_div >= 4) {
            g.tick_div = 0;
            airplay_raop_set_metadata(g.title, g.duration_ms);
            airplay_raop_set_progress(g.elapsed_ms, g.duration_ms);
        }
        return;
    }

    if(g.mode == CastPlayCast) {
        if(g.state != CastPlayStateIdle) {
            uint32_t el = 0, dur = 0;
            cast_get_progress(&el, &dur);
            g.elapsed_ms = el;
            if(dur > 0) g.duration_ms = dur;
            CastState cs = cast_state();
            if(cs == CastStatePlaying) {
                g.state = CastPlayStatePlaying;
            } else if(cs == CastStatePaused) {
                g.state = CastPlayStatePaused;
            } else if(cs == CastStateFailed) {
                const char* err = cast_error();
                set_play_error(err[0] ? err : "Cast rejected\nCheck the TV");
                g.state = CastPlayStateFailed;
            } else if(cs == CastStateIdle) {
                g.state = CastPlayStateIdle;
            }
        }
        return;
    }

    if(g.mode == CastPlayDlna) {
        if(!g.cmd_busy && g.cmd_thread) cmd_join();
        if(g.play_failed) {
            g.play_failed = false;
            set_play_error("DLNA rejected\nthe stream");
            g.state = CastPlayStateFailed;
            return;
        }
        /* Local progress clock: most DLNA renderers have no working
         * GetPositionInfo, so count elapsed time from the play start. A working
         * poll re-syncs dlna_play_tick, keeping this accurate where the
         * renderer does report position. Frozen while paused. */
        if(g.state == CastPlayStatePlaying) {
            g.elapsed_ms = ticks_to_ms(furi_get_tick() - g.dlna_play_tick);
            if(g.duration_ms > 0 && g.elapsed_ms > g.duration_ms) g.elapsed_ms = g.duration_ms;
        }
        if(g.state == CastPlayStatePlaying && !g.cmd_busy) {
            if(++g.tick_div >= 6) {
                g.tick_div = 0;
                cmd_start(CastDlnaCmdPoll);
            }
        }
    }
}

void cast_play_stop(void) {
    /* Cast session (idempotent). */
    cast_stop();

    /* Wait out any in-flight DLNA command, then tell the TV to stop. */
    if(g.cmd_thread) cmd_join();
    if(g.mode == CastPlayDlna && g.device.av_control[0] &&
       (g.state == CastPlayStatePlaying || g.state == CastPlayStatePaused)) {
        if(cmd_start(CastDlnaCmdStop)) cmd_join();
    }

    /* AirPlay: stop the decoder first, then the RAOP sender. */
    cast_mp3_stop();
    airplay_raop_stop();

    /* Release the HTTP file server task/socket/buffers. */
    stop_httpd();

    g.mode = CastPlayNone;
    g.state = CastPlayStateIdle;
    g.elapsed_ms = 0;
    g.duration_ms = 0;
    g.cmd_busy = false;
    g.play_failed = false;
    g.tick_div = 0;
    wlan_hal_heap_trace(TAG, "Cast", "play stop");
}

void cast_play_get_progress(
    uint32_t* elapsed_ms,
    uint32_t* duration_ms,
    CastPlayState* state,
    bool* connecting) {
    if(elapsed_ms) *elapsed_ms = g.elapsed_ms;
    if(duration_ms) *duration_ms = g.duration_ms;
    if(state) *state = g.state;
    if(connecting) *connecting = (g.mode == CastPlayCast && g.state == CastPlayStateConnecting);
}

void cast_play_title(char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    strncpy(out, g.title, out_size - 1);
    out[out_size - 1] = '\0';
}

void cast_play_target(char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    strncpy(out, g.have_device ? g.device.name : "", out_size - 1);
    out[out_size - 1] = '\0';
}

const char* cast_play_error(void) {
    return g.error;
}

void cast_play_set_volume(uint8_t volume) {
    if(volume > 100) volume = 100;
    g.volume = volume;
    if(g.mode == CastPlayAirplay) {
        airplay_raop_set_volume(volume);
    } else if(g.mode == CastPlayDlna && g.have_device && !g.cmd_busy) {
        cmd_start(CastDlnaCmdVolume);
    }
}

void cast_engine_deinit(void) {
    cast_play_stop();
    cast_scan_reset();
    memset(&g, 0, sizeof(g));
    g.volume = 80;
}
