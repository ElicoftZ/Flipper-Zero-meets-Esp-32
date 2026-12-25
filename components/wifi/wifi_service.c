#include "wifi.h"
#include "wifi_settings.h"
#include "wlan_hal.h"
#include "wlan_passwords.h"

#include <furi.h>
#include <api_lock.h>
#include <gui/gui.h>
#include <gui/view_port.h>
#include <gui/canvas.h>
#include <storage/storage.h>
#include <string.h>

#define TAG "WifiSrv"

typedef enum {
    WifiMsgMarkConnected,
    WifiMsgTick,
} WifiMsgType;

typedef struct {
    WifiMsgType type;
    FuriApiLock lock;
    char ssid[33];
} WifiMessage;

typedef enum {
    WifiIconOff = 0,
    WifiIconConnecting,
    WifiIconConnected,
} WifiIconState;

typedef struct {
    uint8_t x, y;
} WifiIconPx;

struct Wifi {
    FuriMessageQueue* mq;
    WifiSettings settings;

    /* Statusbar icon reflects the live app-local radio state. */
    Gui* gui;
    ViewPort* statusbar_vp;
    FuriTimer* icon_timer;
    WifiIconState icon_state;
};

/* ---- Statusbar icon ---- */

/* WiFi icon drawn directly with canvas dots (no WiFi asset in the standard
 * set). full = connected, idle = radio up but not connected, off = no radio. */
static const WifiIconPx wifi_icon_full[] = {
    {2, 0}, {3, 0}, {4, 0}, {5, 0},
    {1, 1}, {6, 1},
    {2, 2}, {3, 2}, {4, 2}, {5, 2},
    {3, 4}, {4, 4},
    {3, 6}, {4, 6},
};

static const WifiIconPx wifi_icon_idle[] = {
    {3, 4}, {4, 4},
    {3, 6}, {4, 6},
};

static const WifiIconPx wifi_icon_off[] = {
    {1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5}, {6, 6},
    {6, 1}, {5, 2}, {4, 3}, {3, 4}, {2, 5}, {1, 6},
};

static WifiIconState wifi_icon_state_now(void) {
    if(!wlan_hal_is_started()) return WifiIconOff;
    return wlan_hal_is_connected() ? WifiIconConnected : WifiIconConnecting;
}

static void wifi_draw_statusbar_callback(Canvas* canvas, void* context) {
    UNUSED(context);
    const WifiIconPx* px;
    size_t count;
    switch(wifi_icon_state_now()) {
    case WifiIconConnected:
        px = wifi_icon_full;
        count = sizeof(wifi_icon_full) / sizeof(wifi_icon_full[0]);
        break;
    case WifiIconConnecting:
        px = wifi_icon_idle;
        count = sizeof(wifi_icon_idle) / sizeof(wifi_icon_idle[0]);
        break;
    case WifiIconOff:
    default:
        px = wifi_icon_off;
        count = sizeof(wifi_icon_off) / sizeof(wifi_icon_off[0]);
        break;
    }
    for(size_t i = 0; i < count; i++) {
        canvas_draw_dot(canvas, px[i].x, px[i].y);
    }
}

static void wifi_icon_timer_cb(void* context) {
    Wifi* wifi = context;
    WifiMessage msg = {0};
    msg.type = WifiMsgTick;
    furi_message_queue_put(wifi->mq, &msg, 0);
}

/* ---- public API ---- */

void wifi_mark_connected(Wifi* wifi, const char* ssid) {
    furi_assert(wifi);
    WifiMessage msg = {
        .type = WifiMsgMarkConnected,
        .lock = api_lock_alloc_locked(),
    };
    if(ssid && ssid[0]) {
        strncpy(msg.ssid, ssid, sizeof(msg.ssid) - 1);
        msg.ssid[sizeof(msg.ssid) - 1] = '\0';
    }
    furi_check(furi_message_queue_put(wifi->mq, &msg, FuriWaitForever) == FuriStatusOk);
    api_lock_wait_unlock_and_free(msg.lock);
}

/* ---- Service main ---- */

static void wifi_service_tick(Wifi* wifi) {
    const WifiIconState state = wifi_icon_state_now();
    if(state != wifi->icon_state) {
        wifi->icon_state = state;
        view_port_update(wifi->statusbar_vp);
    }
}

static void wifi_service_mark_connected(Wifi* wifi, const char* ssid) {
    if(ssid && ssid[0]) {
        strncpy(wifi->settings.last_ssid, ssid, sizeof(wifi->settings.last_ssid) - 1);
        wifi->settings.last_ssid[sizeof(wifi->settings.last_ssid) - 1] = '\0';
        wifi->settings.last_open = !wlan_password_exists(ssid);
    }
    /* Drop any legacy persisted global-enable flag from older firmware. */
    wifi->settings.enabled = false;
    wifi_settings_save(&wifi->settings);
}

int32_t wifi_srv(void* p) {
    UNUSED(p);
    Wifi* wifi = calloc(1, sizeof(Wifi));
    wifi->mq = furi_message_queue_alloc(8, sizeof(WifiMessage));

    wifi_settings_load(&wifi->settings);
    const bool had_legacy_global_enable = wifi->settings.enabled;
    wifi->settings.enabled = false;
    wifi->icon_state = WifiIconOff;
    furi_record_create(RECORD_WIFI, wifi);

    wifi->gui = furi_record_open(RECORD_GUI);
    wifi->statusbar_vp = view_port_alloc();
    view_port_set_width(wifi->statusbar_vp, 8);
    view_port_draw_callback_set(wifi->statusbar_vp, wifi_draw_statusbar_callback, wifi);
    view_port_enabled_set(wifi->statusbar_vp, true);
    gui_add_view_port(wifi->gui, wifi->statusbar_vp, GuiLayerStatusBarLeft);
    wifi->icon_timer = furi_timer_alloc(wifi_icon_timer_cb, FuriTimerTypePeriodic, wifi);
    furi_timer_start(wifi->icon_timer, furi_ms_to_ticks(1000));
    wifi->icon_state = wifi_icon_state_now();
    view_port_update(wifi->statusbar_vp);

    if(had_legacy_global_enable) {
        /* WiFi is app-local now; never bring the radio up at boot from the old
         * global preference. Persist the cleanup so next boot is quiet too. */
        wifi_settings_save(&wifi->settings);
    }

    FURI_LOG_I(
        TAG,
        "WifiSrv ready (app-local WiFi, last_ssid='%s')",
        wifi->settings.last_ssid);

    WifiMessage msg;
    while(1) {
        furi_check(furi_message_queue_get(wifi->mq, &msg, FuriWaitForever) == FuriStatusOk);
        switch(msg.type) {
        case WifiMsgMarkConnected:
            wifi_service_mark_connected(wifi, msg.ssid);
            break;
        case WifiMsgTick:
            wifi_service_tick(wifi);
            break;
        }
        if(msg.lock) api_lock_unlock(msg.lock);
    }

    return 0;
}
