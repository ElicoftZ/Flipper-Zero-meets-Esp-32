#include "streaming_cast_ui.h"
#include "streaming_storage.h"
#include "stream_cast.h"
#include "../wlan_app/wlan_hal.h"
#include "../wlan_app/wlan_passwords.h"
#include "../wlan_app/wifi.h"

#include <furi.h>
#include <input/input.h>
#include <gui/canvas.h>
#include <gui/elements.h>
#include <esp_heap_caps.h>
#include <furi_hal_memory.h>
#include <string.h>
#include <stdio.h>

#define TAG "StreamCastUi"

#define CAST_UI_AP_MAX 16
#define CAST_UI_AP_NAME_MAX 33
#define CAST_UI_VISIBLE_ROWS 3
#define CAST_UI_CONNECT_TICKS 100 /* 10 s at the 10 Hz UI tick */

typedef enum {
    CastUiViewWifiList = 0,
    CastUiViewPassword,
    CastUiViewConnecting,
    CastUiViewScanning,
    CastUiViewDevices,
    CastUiViewPlayer,
    CastUiViewNotice,
} CastUiView;

typedef enum {
    CastUiBackBrowser = 0,
    CastUiBackWifiList,
    CastUiBackDevices,
} CastUiBack;

typedef struct {
    char ssid[CAST_UI_AP_NAME_MAX];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    bool is_open;
    bool has_password;
} CastUiAp;

typedef struct {
    bool active;
    CastUiView view;
    CastUiBack back;

    /* selected media */
    char path[STREAMING_PATH_MAX];
    char name[STREAMING_NAME_MAX];
    bool is_video;

    /* WiFi list */
    CastUiAp* aps;
    int ap_count;
    int ap_selected;
    int ap_top;

    /* selected AP / connect */
    char ssid[CAST_UI_AP_NAME_MAX];
    uint8_t bssid[6];
    uint8_t channel;
    bool is_open;
    bool used_saved;
    char password[65];
    bool pw_phys; /* a physical char was typed (Cardputer keyboard) */
    uint8_t kb_row;
    uint8_t kb_col;
    uint8_t kb_board;
    uint32_t connect_ticks;
    bool queue_freed;
    bool entries_freed;

    /* device list */
    int device_selected;
    int device_top;
    int device_count;

    /* notice */
    char error[STREAMING_NOTICE_MAX];
} CastUi;

static CastUi cu;

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static void ui_set_error(const char* text, CastUiBack back) {
    if(text) {
        strncpy(cu.error, text, sizeof(cu.error) - 1);
        cu.error[sizeof(cu.error) - 1] = '\0';
    } else {
        cu.error[0] = '\0';
    }
    cu.back = back;
    cu.view = CastUiViewNotice;
}

static void ui_clip(const char* src, char* out, size_t out_size, size_t max_chars) {
    if(!out || out_size == 0) return;
    if(!src) src = "";
    size_t len = strlen(src);
    if(max_chars >= out_size) max_chars = out_size > 1 ? out_size - 1 : 0;
    if(len <= max_chars) {
        strncpy(out, src, out_size - 1);
        out[out_size - 1] = '\0';
        return;
    }
    size_t copy = max_chars;
    if(copy > 2) copy -= 2;
    memcpy(out, src, copy);
    out[copy] = '.';
    out[copy + 1] = '.';
    out[copy + 2] = '\0';
}

static void ui_format_mmss(uint32_t ms, char* out, size_t out_size) {
    uint32_t total = ms / 1000;
    snprintf(
        out,
        out_size,
        "%02lu:%02lu",
        (unsigned long)(total / 60),
        (unsigned long)(total % 60));
}

static const char* ui_device_type(CastDeviceType type) {
    return (type == CastDeviceAirplay) ? "AirPlay" :
           (type == CastDeviceCast)    ? "Cast" :
                                         "DLNA";
}

/* ------------------------------------------------------------------------- */
/* WiFi                                                                      */
/* ------------------------------------------------------------------------- */

static void ui_wifi_release(void) {
    if(wlan_hal_is_user_enabled()) {
        /* The global WiFi service keeps the radio up across apps: do not tear
         * its connection down, only kick a reconnect if a cast left it down. */
        if(wlan_hal_is_started() && !wlan_hal_is_connected()) {
            Wifi* wifi = furi_record_open(RECORD_WIFI);
            wifi_enable(wifi);
            furi_record_close(RECORD_WIFI);
        }
        return;
    }
    wlan_hal_stop();
    wlan_hal_worker_release();
    wlan_hal_heap_trace(TAG, "Cast", "wifi off");
}

static bool ui_wifi_start(StreamingApp* app) {
    if(wlan_hal_is_started()) return true;

    /* The Streaming app owns browser buffers we don't need while casting.
     * Reclaim the queue and entry table before WiFi comes up, so the WiFi
     * stack and the cast task have the room they need on the no-PSRAM
     * Cardputer. Both are rebuilt from the SD card on exit. */
    if(app && app->queue && !cu.queue_freed) {
        furi_hal_psram_free(app->queue);
        app->queue = NULL;
        cu.queue_freed = true;
    }
    if(app && app->entries && !cu.entries_freed) {
        furi_hal_psram_free(app->entries);
        app->entries = NULL;
        cu.entries_freed = true;
    }

    wlan_hal_heap_trace(TAG, "Cast", "wifi on");
    const bool started = wlan_hal_start();
    wlan_hal_heap_trace(TAG, "Cast", started ? "wifi ready" : "wifi refused");
    return started;
}

static void ui_ap_refresh_password_flag(const char* ssid, bool has) {
    if(!cu.aps || !ssid) return;
    for(int i = 0; i < cu.ap_count; i++) {
        if(strcmp(cu.aps[i].ssid, ssid) == 0) {
            cu.aps[i].has_password = has;
            return;
        }
    }
}

static bool ui_wifi_scan(StreamingApp* app) {
    (void)app;
    cu.ap_count = 0;
    cu.ap_selected = 0;
    cu.ap_top = 0;
    if(!cu.aps) return false;

    wifi_ap_record_t* raw = NULL;
    uint16_t found = 0;
    wlan_hal_scan(&raw, &found, CAST_UI_AP_MAX);
    for(uint16_t i = 0; i < found && cu.ap_count < CAST_UI_AP_MAX; i++) {
        if(raw[i].ssid[0] == '\0') continue;
        CastUiAp* a = &cu.aps[cu.ap_count++];
        memset(a, 0, sizeof(*a));
        strncpy(a->ssid, (const char*)raw[i].ssid, sizeof(a->ssid) - 1);
        memcpy(a->bssid, raw[i].bssid, 6);
        a->rssi = raw[i].rssi;
        a->channel = raw[i].primary;
        a->is_open = (raw[i].authmode == WIFI_AUTH_OPEN);
        a->has_password = !a->is_open && wlan_password_exists(a->ssid);
    }
    if(raw) free(raw);
    return cu.ap_count > 0;
}

static void ui_connect_selected(StreamingApp* app) {
    (void)app;
    cu.used_saved = false;
    cu.password[0] = '\0';

    if(!cu.is_open && wlan_password_exists(cu.ssid)) {
        if(wlan_password_read(cu.ssid, cu.password, sizeof(cu.password))) {
            cu.used_saved = true;
        }
    }

    if(!cu.is_open && cu.password[0] == '\0') {
        /* Need the password: on-screen keyboard + physical keyboard. */
        cu.kb_row = 0;
        cu.kb_col = 0;
        cu.kb_board = 0;
        cu.pw_phys = false;
        cu.view = CastUiViewPassword;
        return;
    }

    if(!wlan_hal_connect(cu.ssid, cu.password, cu.bssid, cu.channel)) {
        ui_set_error("WiFi connect failed", CastUiBackWifiList);
        return;
    }
    cu.connect_ticks = 0;
    cu.view = CastUiViewConnecting;
}

static bool ui_start_device_scan(void) {
    if(!wlan_hal_is_connected()) {
        ui_set_error("WiFi is off", CastUiBackWifiList);
        return false;
    }
    bool audio_only = !cu.is_video;
    if(!cast_scan_start(audio_only, NULL, NULL)) {
        const char* err = cast_scan_error();
        ui_set_error(err[0] ? err : "Discovery failed", CastUiBackWifiList);
        return false;
    }
    cu.device_count = 0;
    cu.device_selected = 0;
    cu.device_top = 0;
    cu.error[0] = '\0';
    cu.view = CastUiViewScanning;
    return true;
}

static void ui_restore_queue(StreamingApp* app) {
    if(!app) return;
    if(cu.queue_freed) {
        cu.queue_freed = false;
        if(!app->queue) {
            FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
            bool used_psram = false;
            size_t actual_bytes = 0;
            app->queue = furi_hal_psram_calloc_gate(
                1, sizeof(StreamingQueue), 1, &used_psram, &actual_bytes, &psram_status);
        }
    }
    if(cu.entries_freed) {
        cu.entries_freed = false;
        if(!app->entries) {
            FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
            bool used_psram = false;
            size_t actual_bytes = 0;
            app->entries = furi_hal_psram_calloc_gate(
                STREAMING_BROWSER_MAX,
                sizeof(StreamingEntry),
                STREAMING_BROWSER_MAX,
                &used_psram,
                &actual_bytes,
                &psram_status);
        }
        if(app->entries) {
            int count = streaming_storage_scan(
                app->storage, app->dir, app->entries, STREAMING_BROWSER_MAX);
            app->entry_count = count > 0 ? count : 0;
            app->entry_selected = 0;
            app->entry_top = 0;
        } else {
            app->entry_count = 0;
        }
    }
}

static void ui_return_to_browser(StreamingApp* app) {
    cast_play_stop();
    cast_scan_reset();
    ui_wifi_release();
    if(cu.aps) {
        furi_hal_psram_free(cu.aps);
        cu.aps = NULL;
    }
    cu.ap_count = 0;
    cu.device_count = 0;
    ui_restore_queue(app);
    app->view = StreamingViewBrowser;
    app->state = StreamingStateIdle;
    app->has_audio = false;
    app->ended = false;
    app->notice[0] = '\0';
    cu.active = false;
    cu.view = CastUiViewWifiList;
    cu.error[0] = '\0';
    wlan_hal_heap_trace(TAG, "Cast", "close");
}

/* ------------------------------------------------------------------------- */
/* Entry                                                                     */
/* ------------------------------------------------------------------------- */

bool streaming_cast_ui_start(StreamingApp* app) {
    if(!app || !app->entries || app->entry_count <= 0) return false;
    if(app->entry_selected < 0 || app->entry_selected >= app->entry_count) return false;
    const StreamingEntry* e = &app->entries[app->entry_selected];
    if(e->is_dir) return false;

    memset(&cu, 0, sizeof(cu));
    snprintf(cu.name, sizeof(cu.name), "%s", e->name);
    cu.is_video = (e->kind == StreamingKindVideo);
    if(!streaming_storage_join(app->dir, e->name, cu.path, sizeof(cu.path))) {
        return false;
    }

    cu.active = true;
    app->view = StreamingViewCast;
    app->notice[0] = '\0';
    wlan_hal_heap_trace(TAG, "Cast", "open");

    if(!wlan_hal_is_user_enabled()) {
        /* The global WiFi switch is off: the radio stays off across apps, so
         * explain it instead of failing to start WiFi silently. */
        ui_set_error("WiFi is off", CastUiBackBrowser);
        return true;
    }

    if(!ui_wifi_start(app)) {
        ui_set_error("WiFi failed to start", CastUiBackBrowser);
        return true;
    }

    if(wlan_hal_is_connected()) {
        /* Already connected (e.g. started just before): go straight to the
         * device scan; otherwise pick a network. */
        if(!ui_start_device_scan()) return true;
        return true;
    }

    FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
    bool used_psram = false;
    size_t actual_bytes = 0;
    cu.aps = furi_hal_psram_calloc_gate(
        CAST_UI_AP_MAX,
        sizeof(CastUiAp),
        CAST_UI_AP_MAX,
        &used_psram,
        &actual_bytes,
        &psram_status);
    if(!cu.aps) {
        ui_set_error("Not enough RAM\nfor casting", CastUiBackBrowser);
        return true;
    }

    if(!ui_wifi_scan(app)) {
        ui_set_error("No WiFi networks", CastUiBackBrowser);
        return true;
    }
    cu.view = CastUiViewWifiList;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Tick                                                                      */
/* ------------------------------------------------------------------------- */

bool streaming_cast_ui_tick(StreamingApp* app) {
    if(!cu.active) return false;

    if(cu.view == CastUiViewConnecting) {
        if(wlan_hal_is_connected()) {
            if(!cu.used_saved && !cu.is_open && cu.password[0]) {
                if(wlan_password_save(cu.ssid, cu.password)) {
                    ui_ap_refresh_password_flag(cu.ssid, true);
                }
            }
            /* Persist this network as the last one so the global WiFi
             * service auto-reconnects it after leaving the cast UI. */
            Wifi* wifi = furi_record_open(RECORD_WIFI);
            wifi_mark_connected(wifi, cu.ssid);
            furi_record_close(RECORD_WIFI);
            if(!ui_start_device_scan()) return true;
            return true;
        }
        if(++cu.connect_ticks >= CAST_UI_CONNECT_TICKS) {
            wlan_hal_disconnect();
            if(cu.used_saved && !cu.is_open && wlan_hal_last_fail_is_auth()) {
                if(wlan_password_delete(cu.ssid)) {
                    ui_ap_refresh_password_flag(cu.ssid, false);
                }
            }
            ui_set_error("WiFi connect failed", CastUiBackWifiList);
            return true;
        }
        return false;
    }

    if(cu.view == CastUiViewScanning) {
        CastScanResult r = cast_scan_result();
        if(r == CastScanRunning) return false;
        if(r == CastScanDone) {
            cu.device_count = cast_scan_count();
            cu.device_selected = 0;
            cu.device_top = 0;
            cu.error[0] = '\0';
            cu.view = CastUiViewDevices;
            return true;
        }
        if(r == CastScanNoDevices) {
            cu.device_count = 0;
            snprintf(cu.error, sizeof(cu.error), "No devices");
            cu.view = CastUiViewDevices;
            return true;
        }
        if(r == CastScanTimeout) {
            cu.device_count = 0;
            const char* err = cast_scan_error();
            snprintf(cu.error, sizeof(cu.error), "%s", err[0] ? err : "Discovery timed out");
            cu.view = CastUiViewDevices;
            return true;
        }
        if(r == CastScanFailed) {
            cu.device_count = 0;
            const char* err = cast_scan_error();
            snprintf(cu.error, sizeof(cu.error), "%s", err[0] ? err : "WiFi is off");
            cu.view = CastUiViewDevices;
            return true;
        }
        return false;
    }

    if(cu.view == CastUiViewPlayer) {
        cast_play_tick();
        const char* err = cast_play_error();
        if(err && err[0]) {
            snprintf(cu.error, sizeof(cu.error), "%s", err);
            cast_play_stop();
            cu.back = CastUiBackBrowser;
            cu.view = CastUiViewNotice;
            return true;
        }
        /* Refresh timers/progress at the UI tick rate. */
        return true;
    }

    (void)app;
    return false;
}

/* ------------------------------------------------------------------------- */
/* Password keyboard                                                         */
/* ------------------------------------------------------------------------- */

static const char* const KB_ROWS[2][4] = {
    {"1234567890", "qwertyuiop", "asdfghjkl;", "zxcvbnm,._"},
    {"QWERTYUIOP", "ASDFGHJKL:", "ZXCVBNM!@#", "$%^&*()-+="},
};

static void ui_password_submit(StreamingApp* app) {
    if(!cu.is_open && cu.password[0] == '\0') {
        ui_set_error("Password is empty", CastUiBackWifiList);
        return;
    }
    if(!wlan_hal_connect(cu.ssid, cu.password, cu.bssid, cu.channel)) {
        ui_set_error("WiFi connect failed", CastUiBackWifiList);
        return;
    }
    cu.connect_ticks = 0;
    cu.view = CastUiViewConnecting;
    (void)app;
}

static void ui_password_insert(char ch) {
    size_t len = strlen(cu.password);
    if(len >= sizeof(cu.password) - 1) return;
    cu.password[len] = ch;
    cu.password[len + 1] = '\0';
}

static void ui_password_delete(void) {
    size_t len = strlen(cu.password);
    if(len == 0) return;
    cu.password[len - 1] = '\0';
}

static bool ui_password_input(StreamingApp* app, const InputEvent* in) {
    if(in->type == InputTypeText) {
        char ch = (char)in->key;
        if(ch == 0x7F || ch == 0x08) {
            ui_password_delete();
            return true;
        }
        if(ch == '\r' || ch == '\n') {
            ui_password_submit(app);
            return true;
        }
        if(ch >= 0x20 && ch < 0x7F) {
            ui_password_insert(ch);
            cu.pw_phys = true;
            return true;
        }
        return true;
    }

    if(in->type == InputTypeLong) {
        if(in->key == InputKeyBack) {
            /* Switch the on-screen keyboard board (letters <-> symbols). */
            cu.kb_board ^= 1;
            return true;
        }
        if(in->key == InputKeyOk) {
            ui_password_submit(app);
            return true;
        }
        return true;
    }

    if(in->type == InputTypeShort || in->type == InputTypeRepeat) {
        switch(in->key) {
        case InputKeyUp:
            cu.kb_row = (uint8_t)((cu.kb_row + 3) % 4);
            return true;
        case InputKeyDown:
            cu.kb_row = (uint8_t)((cu.kb_row + 1) % 4);
            return true;
        case InputKeyLeft:
            cu.kb_col = (uint8_t)((cu.kb_col + 9) % 10);
            return true;
        case InputKeyRight:
            cu.kb_col = (uint8_t)((cu.kb_col + 1) % 10);
            return true;
        case InputKeyOk:
            if(in->type == InputTypeShort && cu.pw_phys) {
                /* Cardputer: Enter submits a physically typed password. */
                ui_password_submit(app);
            } else if(in->type == InputTypeShort || in->type == InputTypeRepeat) {
                char ch = KB_ROWS[cu.kb_board][cu.kb_row][cu.kb_col];
                ui_password_insert(ch);
            }
            return true;
        case InputKeyBack:
            if(cu.password[0] != '\0') {
                ui_password_delete();
            } else {
                cu.view = CastUiViewWifiList;
            }
            return true;
        default:
            return true;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Input                                                                     */
/* ------------------------------------------------------------------------- */

static void ui_devices_select(StreamingApp* app) {
    CastDevice dev;
    if(!cast_scan_get(cu.device_selected, &dev)) return;

    if(dev.type == CastDeviceAirplay && dev.et > 0) {
        ui_set_error("Encrypted PCM audio\nis not supported", CastUiBackDevices);
        return;
    }

    char reason[STREAMING_NOTICE_MAX] = {0};
    if(!cast_play_start(
           cu.path, cu.name, cu.is_video, &dev, reason, sizeof(reason))) {
        ui_set_error(reason[0] ? reason : "Cannot start cast", CastUiBackDevices);
        return;
    }
    cast_scan_reset();
    cu.device_count = 0;
    cu.error[0] = '\0';
    cu.view = CastUiViewPlayer;
    if(app) app->state = StreamingStateIdle;
}

static bool ui_list_nav(int* selected, int* top, int count, InputKey key) {
    if(count <= 0) return false;
    if(key == InputKeyUp) {
        *selected = (*selected - 1 + count) % count;
    } else if(key == InputKeyDown) {
        *selected = (*selected + 1) % count;
    } else {
        return false;
    }
    if(*selected < *top) *top = *selected;
    if(*selected >= *top + CAST_UI_VISIBLE_ROWS) {
        *top = *selected - CAST_UI_VISIBLE_ROWS + 1;
    }
    if(*top < 0) *top = 0;
    int max_top = count - CAST_UI_VISIBLE_ROWS;
    if(max_top < 0) max_top = 0;
    if(*top > max_top) *top = max_top;
    return true;
}

bool streaming_cast_ui_handle_input(StreamingApp* app, const InputEvent* in) {
    if(!cu.active || !in) return false;

    switch(cu.view) {
    case CastUiViewPassword:
        return ui_password_input(app, in);

    case CastUiViewNotice:
        if((in->type == InputTypeShort || in->type == InputTypeRepeat) &&
           (in->key == InputKeyBack || in->key == InputKeyOk)) {
            if(cu.back == CastUiBackBrowser) {
                ui_return_to_browser(app);
            } else if(cu.back == CastUiBackWifiList) {
                cu.error[0] = '\0';
                cu.view = CastUiViewWifiList;
            } else {
                cu.error[0] = '\0';
                cu.view = CastUiViewDevices;
            }
            return true;
        }
        return (in->type == InputTypeShort || in->type == InputTypeRepeat);

    case CastUiViewWifiList:
        if((in->type == InputTypeShort || in->type == InputTypeRepeat)) {
            if(in->key == InputKeyBack) {
                ui_return_to_browser(app);
                return true;
            }
            if(ui_list_nav(&cu.ap_selected, &cu.ap_top, cu.ap_count, in->key)) return true;
            if(in->key == InputKeyOk && cu.ap_count > 0) {
                CastUiAp* a = &cu.aps[cu.ap_selected];
                snprintf(cu.ssid, sizeof(cu.ssid), "%s", a->ssid);
                memcpy(cu.bssid, a->bssid, 6);
                cu.channel = a->channel;
                cu.is_open = a->is_open;
                ui_connect_selected(app);
                return true;
            }
        }
        return true;

    case CastUiViewConnecting:
        if(in->type == InputTypeShort && in->key == InputKeyBack) {
            wlan_hal_disconnect();
            cu.view = CastUiViewWifiList;
            return true;
        }
        return true;

    case CastUiViewScanning:
        if(in->type == InputTypeShort && in->key == InputKeyBack) {
            cast_scan_cancel_join();
            cast_scan_reset();
            cu.device_count = 0;
            cu.view = CastUiViewWifiList;
            return true;
        }
        return true;

    case CastUiViewDevices:
        if(in->type == InputTypeShort || in->type == InputTypeRepeat) {
            if(in->key == InputKeyBack) {
                cast_scan_cancel_join();
                cast_scan_reset();
                cu.device_count = 0;
                cu.error[0] = '\0';
                cu.view = CastUiViewWifiList;
                return true;
            }
            if(cu.device_count > 0 &&
               ui_list_nav(&cu.device_selected, &cu.device_top, cu.device_count, in->key)) {
                return true;
            }
            if(in->key == InputKeyOk) {
                if(cu.device_count > 0) {
                    ui_devices_select(app);
                } else {
                    /* Retry discovery (e.g. after a timeout / no devices). */
                    cast_scan_reset();
                    if(!ui_start_device_scan()) return true;
                }
                return true;
            }
        }
        return true;

    case CastUiViewPlayer:
        if(in->type == InputTypeShort || in->type == InputTypeRepeat) {
            if(in->key == InputKeyOk && in->type == InputTypeShort) {
                cast_play_toggle_pause();
                return true;
            }
            if(in->key == InputKeyBack || in->key == InputKeyLeft) {
                ui_return_to_browser(app);
                return true;
            }
        }
        return true;

    default:
        return true;
    }
}

/* ------------------------------------------------------------------------- */
/* Rendering                                                                 */
/* ------------------------------------------------------------------------- */

static void ui_draw_header(Canvas* canvas, const char* title) {
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, title);
    canvas_draw_line(canvas, 0, 12, 127, 12);
}

static void ui_draw_hint(Canvas* canvas, const char* text) {
    canvas_set_font(canvas, FontKeyboard);
    canvas_draw_str(canvas, 2, 63, text);
}

/* Draw at most two lines centered (split at '\n'). */
static void ui_draw_message(Canvas* canvas, const char* text, int center_y) {
    canvas_set_font(canvas, FontSecondary);
    if(!text || !text[0]) return;
    const char* nl = strchr(text, '\n');
    if(!nl) {
        char line[32];
        ui_clip(text, line, sizeof(line), 20);
        canvas_draw_str_aligned(canvas, 64, center_y, AlignCenter, AlignCenter, line);
        return;
    }
    char line1[32], line2[32];
    size_t l1 = (size_t)(nl - text);
    if(l1 >= sizeof(line1)) l1 = sizeof(line1) - 1;
    memcpy(line1, text, l1);
    line1[l1] = '\0';
    ui_clip(nl + 1, line2, sizeof(line2), 20);
    canvas_draw_str_aligned(canvas, 64, center_y - 5, AlignCenter, AlignCenter, line1);
    canvas_draw_str_aligned(canvas, 64, center_y + 6, AlignCenter, AlignCenter, line2);
}

static void ui_render_wifi_list(Canvas* canvas, StreamingApp* app) {
    (void)app;
    char header[24];
    snprintf(header, sizeof(header), "WiFi (%d)", cu.ap_count);
    ui_draw_header(canvas, header);

    if(cu.ap_count <= 0) {
        ui_draw_message(canvas, "No networks", 32);
        ui_draw_hint(canvas, "BACK");
        return;
    }

    int top = cu.ap_top;
    if(top < 0) top = 0;
    int max_top = cu.ap_count - CAST_UI_VISIBLE_ROWS;
    if(max_top < 0) max_top = 0;
    if(top > max_top) top = max_top;
    cu.ap_top = top;

    for(int row = 0; row < CAST_UI_VISIBLE_ROWS; row++) {
        int idx = top + row;
        if(idx >= cu.ap_count) break;
        int y = 22 + row * 11;
        bool selected = (idx == cu.ap_selected);
        if(selected) {
            canvas_set_color(canvas, ColorBlack);
            canvas_draw_box(canvas, 0, y - 8, 128, 10);
        }
        char text[24];
        ui_clip(cu.aps[idx].ssid, text, sizeof(text), 18);
        canvas_set_font(canvas, FontSecondary);
        canvas_set_color(canvas, selected ? ColorWhite : ColorBlack);
        canvas_draw_str(canvas, 3, y, text);
        if(cu.aps[idx].has_password) {
            canvas_draw_str_aligned(canvas, 125, y, AlignRight, AlignBottom, "*");
        }
    }
    canvas_set_color(canvas, ColorBlack);
    ui_draw_hint(canvas, "UP/DOWN  OK  BACK");
}

static void ui_render_password(Canvas* canvas, StreamingApp* app) {
    (void)app;
    ui_draw_header(canvas, "WiFi Password");
    canvas_set_font(canvas, FontKeyboard);
    canvas_draw_str_aligned(
        canvas,
        126,
        10,
        AlignRight,
        AlignBottom,
        cu.kb_board ? "ABC" : "abc");

    canvas_set_font(canvas, FontSecondary);
    size_t len = strlen(cu.password);
    char masked[24];
    size_t show = len > 20 ? 20 : len;
    for(size_t i = 0; i < show; i++) masked[i] = '*';
    masked[show] = '\0';
    canvas_draw_str(canvas, 2, 21, masked);
    if(show < 20) {
        /* cursor */
        canvas_draw_str(canvas, (int)(2 + show * 6), 21, "_");
    }

    canvas_set_font(canvas, FontKeyboard);
    for(uint8_t row = 0; row < 4; row++) {
        int y = 30 + (int)row * 9;
        const char* chars = KB_ROWS[cu.kb_board][row];
        for(uint8_t col = 0; col < 10; col++) {
            int x = 2 + (int)col * 12;
            bool selected = (cu.kb_row == row && cu.kb_col == col);
            if(selected) {
                canvas_set_color(canvas, ColorBlack);
                canvas_draw_box(canvas, x - 2, y - 6, 11, 8);
            }
            canvas_set_color(canvas, selected ? ColorWhite : ColorBlack);
            char ch[2] = {chars[col], '\0'};
            canvas_draw_str(canvas, x, y, ch);
        }
    }
    canvas_set_color(canvas, ColorBlack);
    ui_draw_hint(canvas, "BACK:del HOLD:abc/OK");
}

static void ui_render_connecting(Canvas* canvas, StreamingApp* app) {
    (void)app;
    ui_draw_header(canvas, "WiFi");
    char text[40];
    ui_clip(cu.ssid, text, sizeof(text), 18);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 30, AlignCenter, AlignCenter, "Connecting...");
    canvas_draw_str_aligned(canvas, 64, 42, AlignCenter, AlignCenter, text);
    ui_draw_hint(canvas, "BACK: cancel");
}

static void ui_render_scanning(Canvas* canvas, StreamingApp* app) {
    (void)app;
    ui_draw_header(canvas, "Cast devices");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 32, AlignCenter, AlignCenter, "Scanning...");
    ui_draw_hint(canvas, "BACK: cancel");
}

static void ui_render_devices(Canvas* canvas, StreamingApp* app) {
    (void)app;
    char header[24];
    snprintf(header, sizeof(header), "Devices (%d)", cu.device_count);
    ui_draw_header(canvas, header);

    if(cu.device_count <= 0) {
        ui_draw_message(canvas, cu.error[0] ? cu.error : "No devices", 32);
        ui_draw_hint(canvas, "OK: rescan  BACK");
        return;
    }

    int top = cu.device_top;
    if(top < 0) top = 0;
    int max_top = cu.device_count - CAST_UI_VISIBLE_ROWS;
    if(max_top < 0) max_top = 0;
    if(top > max_top) top = max_top;
    cu.device_top = top;

    for(int row = 0; row < CAST_UI_VISIBLE_ROWS; row++) {
        int idx = top + row;
        if(idx >= cu.device_count) break;
        CastDevice dev;
        if(!cast_scan_get(idx, &dev)) break;
        int y = 22 + row * 11;
        bool selected = (idx == cu.device_selected);
        if(selected) {
            canvas_set_color(canvas, ColorBlack);
            canvas_draw_box(canvas, 0, y - 8, 128, 10);
        }
        char text[24];
        ui_clip(dev.name[0] ? dev.name : "Device", text, sizeof(text), 16);
        canvas_set_font(canvas, FontSecondary);
        canvas_set_color(canvas, selected ? ColorWhite : ColorBlack);
        canvas_draw_str(canvas, 3, y, text);
        const char* type = ui_device_type(dev.type);
        if(selected) canvas_set_color(canvas, ColorWhite);
        else canvas_set_color(canvas, ColorBlack);
        canvas_draw_str_aligned(canvas, 125, y, AlignRight, AlignBottom, type);
    }
    canvas_set_color(canvas, ColorBlack);
    ui_draw_hint(canvas, "UP/DOWN  OK: cast  BACK");
}

static void ui_render_player(Canvas* canvas, StreamingApp* app) {
    (void)app;
    uint32_t elapsed = 0, duration = 0;
    CastPlayState state = CastPlayStateIdle;
    bool connecting = false;
    cast_play_get_progress(&elapsed, &duration, &state, &connecting);
    char title[32];
    char raw_title[STREAMING_NAME_MAX];
    cast_play_title(raw_title, sizeof(raw_title));
    ui_clip(raw_title[0] ? raw_title : "Streaming", title, sizeof(title), 21);
    ui_draw_header(canvas, title);

    canvas_set_font(canvas, FontSecondary);
    char elapsed_text[8], total_text[8];
    ui_format_mmss(elapsed, elapsed_text, sizeof(elapsed_text));
    if(duration > 0) {
        ui_format_mmss(duration, total_text, sizeof(total_text));
    } else {
        snprintf(total_text, sizeof(total_text), "--:--");
    }
    canvas_draw_str(canvas, 2, 25, elapsed_text);
    canvas_draw_str_aligned(canvas, 126, 25, AlignRight, AlignBottom, total_text);

    int32_t bar_y = 28;
    int32_t bar_w = 124;
    canvas_draw_frame(canvas, 2, bar_y, bar_w, 6);
    if(duration > 0) {
        uint32_t fill =
            (uint32_t)(((uint64_t)elapsed * (uint32_t)(bar_w - 2)) / duration);
        if(fill > (uint32_t)(bar_w - 2)) fill = bar_w - 2;
        canvas_draw_box(canvas, 3, bar_y + 1, (int32_t)fill, 4);
    }

    const char* status = connecting ? "Connecting..." :
                         (state == CastPlayStatePlaying) ? "Playing" :
                         (state == CastPlayStatePaused)  ? "Paused" :
                         (state == CastPlayStateFailed)  ? "Failed" :
                                                           "Stopped";
    canvas_draw_str(canvas, 2, 47, status);
    char target[20];
    char raw_target[CAST_DEVICE_NAME_MAX];
    cast_play_target(raw_target, sizeof(raw_target));
    ui_clip(raw_target, target, sizeof(target), 11);
    canvas_draw_str_aligned(canvas, 126, 47, AlignRight, AlignBottom, target);

    elements_button_left(canvas, "Stop");
    elements_button_center(
        canvas, (state == CastPlayStatePlaying) ? "Pause" : "Play");
}

static void ui_render_notice(Canvas* canvas, StreamingApp* app) {
    (void)app;
    ui_draw_header(canvas, "Cast");
    ui_draw_message(canvas, cu.error[0] ? cu.error : "Error", 32);
    ui_draw_hint(canvas, "BACK");
}

void streaming_cast_ui_render(Canvas* canvas, StreamingApp* app) {
    if(!canvas || !cu.active) return;
    switch(cu.view) {
    case CastUiViewWifiList:
        ui_render_wifi_list(canvas, app);
        break;
    case CastUiViewPassword:
        ui_render_password(canvas, app);
        break;
    case CastUiViewConnecting:
        ui_render_connecting(canvas, app);
        break;
    case CastUiViewScanning:
        ui_render_scanning(canvas, app);
        break;
    case CastUiViewDevices:
        ui_render_devices(canvas, app);
        break;
    case CastUiViewPlayer:
        ui_render_player(canvas, app);
        break;
    case CastUiViewNotice:
    default:
        ui_render_notice(canvas, app);
        break;
    }
}

void streaming_cast_ui_deinit(StreamingApp* app) {
    cast_engine_deinit();
    /* Only touch WiFi when a cast flow was actually opened; a plain app exit
     * never started it. */
    if(cu.active) ui_wifi_release();
    if(cu.aps) {
        furi_hal_psram_free(cu.aps);
        cu.aps = NULL;
    }
    cu.queue_freed = false;
    cu.entries_freed = false;
    cu.active = false;
    wlan_hal_heap_trace(TAG, "Cast", "exit");
    (void)app;
}
