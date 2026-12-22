#include "wifi.h"
#include "wifi_settings.h"
#include "wlan_hal.h"
#include "wlan_passwords.h"

#include <furi.h>
#include <api_lock.h>
#include <btshim.h>
#include <gui/gui.h>
#include <gui/view_port.h>
#include <gui/canvas.h>
#include <storage/storage.h>
#include <string.h>

#define TAG "WifiSrv"

typedef enum {
    WifiMsgGetSettings,
    WifiMsgEnable,
    WifiMsgDisable,
    WifiMsgMarkConnected,
    WifiMsgTick,
} WifiMsgType;

typedef struct {
    WifiMsgType type;
    FuriApiLock lock;
    union {
        WifiSettings* out_settings;
        const char* ssid;
    };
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
    /* Mirror of settings.enabled for lock-free wifi_is_enabled() (the Control
     * Centre asks while building its labels). */
    volatile bool enabled_flag;

    /* Statusbar icon (WiFi connected / connecting / off), like the BT icon. */
    Gui* gui;
    ViewPort* statusbar_vp;
    FuriTimer* icon_timer;
    WifiIconState icon_state;

    /* Auto-reconnect bookkeeping: a bad password is cleared once so the next
     * attempt can ask for it again instead of looping forever. */
    bool reconnect_waiting;
    uint8_t reconnect_ticks;
};

/* ---- Statusbar icon ---- */

/* WiFi icon drawn directly with canvas dots (no WiFi asset in the standard
 * set). Three states:
 *   full       = whole fan (3 arcs + dot)      → connected
 *   connecting = inner arc + dot             → on, not connected (yet)
 *   off        = small cross                 → global switch off */
static const WifiIconPx wifi_icon_full[] = {
    {2, 0}, {3, 0}, {4, 0}, {5, 0}, // outer arc (top)
    {1, 1}, {6, 1}, // outer arc (ends)
    {2, 2}, {3, 2}, {4, 2}, {5, 2}, // middle arc
    {3, 4}, {4, 4}, // inner arc
    {3, 6}, {4, 6}, // dot
};

static const WifiIconPx wifi_icon_idle[] = {
    {3, 4}, {4, 4}, // inner arc
    {3, 6}, {4, 6}, // dot
};

static const WifiIconPx wifi_icon_off[] = {
    {1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5}, {6, 6},
    {6, 1}, {5, 2}, {4, 3}, {3, 4}, {2, 5}, {1, 6},
};

static WifiIconState wifi_icon_state_now(void) {
    if(!wlan_hal_is_user_enabled()) return WifiIconOff;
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
    /* Bounded queue: a missed 1 s tick only delays the icon repaint. All state
     * handling stays on the service thread, never in the timer callback. */
    furi_message_queue_put(wifi->mq, &msg, 0);
}

/* ---- internal helpers (all run in the service task) ---- */

/* Schaltet den BLE-Stack ab und persistiert BtSettings.enabled=false. Damit
 * ist das Radio frei (~100KB) und das Lock-Menü-Label trackt die Realität.
 * bt_set_settings alleine stoppt nur Advertising — der echte RAM wird erst
 * von bt_stop_stack frei (idempotent). */
static bool wifi_shutdown_bt(void) {
    Bt* bt = furi_record_open(RECORD_BT);
    BtSettings bs;
    bt_get_settings(bt, &bs);
    const bool was_enabled = bs.enabled;
    if(bs.enabled) {
        bs.enabled = false;
        bt_set_settings(bt, &bs);
    }
    bt_stop_stack(bt);
    furi_record_close(RECORD_BT);
    return was_enabled;
}

static void wifi_restore_bt(void) {
    Bt* bt = furi_record_open(RECORD_BT);
    BtSettings bs;
    bt_get_settings(bt, &bs);
    if(!bs.enabled) {
        bs.enabled = true;
        bt_set_settings(bt, &bs);
    }
    furi_record_close(RECORD_BT);
}

static void wifi_try_reconnect(Wifi* wifi) {
    wifi->reconnect_waiting = false;
    wifi->reconnect_ticks = 0;
    if(!wifi->settings.enabled || !wifi->settings.last_ssid[0]) return;
    if(wlan_hal_is_connected()) return;

    char pw[65] = {0};
    const char* password = NULL;
    if(!wifi->settings.last_open) {
        if(!wlan_password_read(wifi->settings.last_ssid, pw, sizeof(pw))) {
            /* No saved password (never entered, or cleared after an auth
             * failure): wait for a tool to ask for it instead of trying the
             * secured network as open. */
            FURI_LOG_I(TAG, "No saved password for '%s'; waiting", wifi->settings.last_ssid);
            return;
        }
        password = pw;
    }

    FURI_LOG_I(
        TAG,
        "Auto-reconnect to '%s' (open=%d)",
        wifi->settings.last_ssid,
        wifi->settings.last_open);
    if(wlan_hal_connect(wifi->settings.last_ssid, password, NULL, 0)) {
        wifi->reconnect_waiting = true;
    }
}

static void wifi_do_enable(Wifi* wifi) {
    /* Idempotent: when already on and running, just try the saved network
     * again (also used to restore the connection after a tool's monitor mode). */
    if(wifi->settings.enabled && wlan_hal_is_started()) {
        wifi_try_reconnect(wifi);
        return;
    }

    const bool bt_was_on = wifi_shutdown_bt();

    /* Mark the user switch on before wlan_hal_start(): the HAL refuses to
     * start the radio while the global switch is off. */
    wifi->enabled_flag = true;
    wlan_hal_set_user_enabled(true);
    if(!wlan_hal_start()) {
        FURI_LOG_W(TAG, "wlan_hal_start failed");
        /* Keep the persisted preference on (so the next tool can retry), but
         * give the radio back to Bluetooth while WiFi is not running. */
        wifi->settings.enabled = true;
        wifi_settings_save(&wifi->settings);
        if(bt_was_on) wifi_restore_bt();
        return;
    }

    /* „sticky": beim nächsten wlan_hal_stop KEIN BT-Restore (BT bleibt
     * bewusst aus, bis der User es wieder einschaltet). */
    wlan_hal_set_bt_restore(false);
    wifi->settings.enabled = true;
    wifi->enabled_flag = true;
    wifi_settings_save(&wifi->settings);
    wifi_try_reconnect(wifi);
}

static void wifi_do_disable(Wifi* wifi) {
    wlan_hal_set_user_enabled(false);
    if(wlan_hal_is_started()) {
        wlan_hal_disconnect();
        wlan_hal_stop();
    }
    wlan_hal_worker_release();
    wifi->reconnect_waiting = false;
    wifi->reconnect_ticks = 0;
    wifi->settings.enabled = false;
    wifi->enabled_flag = false;
    wifi_settings_save(&wifi->settings);

    /* BT ist der Default-Funk: ohne aktives WiFi wieder einschalten (Radio ist
     * jetzt frei). bt_set_settings ist idempotent und durch den Heap-Gate
     * abgesichert; es startet den Stack nur, wenn genug interner RAM frei ist. */
    wlan_hal_set_bt_restore(false);
    wifi_restore_bt();
}

static void wifi_do_mark_connected(Wifi* wifi, const char* ssid) {
    if(ssid && ssid[0]) {
        strncpy(wifi->settings.last_ssid, ssid, sizeof(wifi->settings.last_ssid) - 1);
        wifi->settings.last_ssid[sizeof(wifi->settings.last_ssid) - 1] = '\0';
        wifi->settings.last_open = !wlan_password_exists(ssid);
    }
    wifi->reconnect_waiting = false;
    wifi->reconnect_ticks = 0;

    if(!wlan_hal_is_started()) {
        wifi->enabled_flag = true;
        wlan_hal_set_user_enabled(true);
        if(wlan_hal_start()) {
            wlan_hal_set_bt_restore(false);
        } else {
            wifi->enabled_flag = false;
            wlan_hal_set_user_enabled(false);
        }
    } else {
        wlan_hal_set_bt_restore(false);
        wifi->enabled_flag = true;
        wlan_hal_set_user_enabled(true);
    }

    wifi->settings.enabled = wifi->enabled_flag;
    wifi_settings_save(&wifi->settings);

    if(wifi->enabled_flag && !wlan_hal_is_connected()) wifi_try_reconnect(wifi);
}

static void wifi_service_tick(Wifi* wifi) {
    const WifiIconState state = wifi_icon_state_now();
    if(state != wifi->icon_state) {
        wifi->icon_state = state;
        view_port_update(wifi->statusbar_vp);
    }

    if(!wifi->reconnect_waiting) return;
    if(wlan_hal_is_connected()) {
        wifi->reconnect_waiting = false;
        wifi->reconnect_ticks = 0;
        return;
    }
    if(++wifi->reconnect_ticks > 2 && wlan_hal_last_fail_is_auth()) {
        /* Wrong saved password: clear it so the next attempt asks again, and
         * stop the endless auto-reconnect loop with the bad credential. */
        if(wifi->settings.last_ssid[0]) {
            FURI_LOG_W(TAG, "Auth failed for '%s'; clearing saved password", wifi->settings.last_ssid);
            wlan_password_delete(wifi->settings.last_ssid);
            wifi->settings.last_open = false;
            wifi_settings_save(&wifi->settings);
        }
        wlan_hal_disconnect();
        wifi->reconnect_waiting = false;
        wifi->reconnect_ticks = 0;
    } else if(wifi->reconnect_ticks >= 30) {
        /* The ESP auto-reconnect keeps trying in the background; stop only
         * our own bookkeeping after ~30 s. */
        wifi->reconnect_waiting = false;
        wifi->reconnect_ticks = 0;
    }
}

/* ---- public API ---- */

bool wifi_is_enabled(Wifi* wifi) {
    furi_assert(wifi);
    return wifi->enabled_flag;
}

bool wifi_is_connected(Wifi* wifi) {
    UNUSED(wifi);
    return wlan_hal_is_connected();
}

void wifi_get_settings(Wifi* wifi, WifiSettings* out) {
    furi_assert(wifi);
    furi_assert(out);
    WifiMessage msg = {
        .type = WifiMsgGetSettings,
        .lock = api_lock_alloc_locked(),
        .out_settings = out,
    };
    furi_check(furi_message_queue_put(wifi->mq, &msg, FuriWaitForever) == FuriStatusOk);
    api_lock_wait_unlock_and_free(msg.lock);
}

void wifi_enable(Wifi* wifi) {
    furi_assert(wifi);
    WifiMessage msg = {.type = WifiMsgEnable, .lock = api_lock_alloc_locked()};
    furi_check(furi_message_queue_put(wifi->mq, &msg, FuriWaitForever) == FuriStatusOk);
    api_lock_wait_unlock_and_free(msg.lock);
}

void wifi_disable(Wifi* wifi) {
    furi_assert(wifi);
    WifiMessage msg = {.type = WifiMsgDisable, .lock = api_lock_alloc_locked()};
    furi_check(furi_message_queue_put(wifi->mq, &msg, FuriWaitForever) == FuriStatusOk);
    api_lock_wait_unlock_and_free(msg.lock);
}

void wifi_mark_connected(Wifi* wifi, const char* ssid) {
    furi_assert(wifi);
    WifiMessage msg = {
        .type = WifiMsgMarkConnected,
        .lock = api_lock_alloc_locked(),
        .ssid = ssid,
    };
    furi_check(furi_message_queue_put(wifi->mq, &msg, FuriWaitForever) == FuriStatusOk);
    api_lock_wait_unlock_and_free(msg.lock);
}

/* ---- Service main ---- */

int32_t wifi_srv(void* p) {
    UNUSED(p);
    Wifi* wifi = calloc(1, sizeof(Wifi));
    wifi->mq = furi_message_queue_alloc(8, sizeof(WifiMessage));

    /* Load the persisted switch from NVS (no SD dependency) and publish it
     * before anything can block on the GUI/storage services. */
    wifi_settings_load(&wifi->settings);
    wifi->enabled_flag = wifi->settings.enabled;
    wifi->icon_state = WifiIconOff;
    wlan_hal_set_user_enabled(wifi->settings.enabled);
    furi_record_create(RECORD_WIFI, wifi);

    /* Statusbar icon viewport (always visible: off/connecting/connected). */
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

    /* Saved passwords live on the SD card. Give the storage startup hook a
     * bounded moment to mount before the boot auto-connect reads them. */
    Storage* storage = furi_record_open(RECORD_STORAGE);
    for(int i = 0; i < 20 && storage_sd_status(storage) != FSE_OK; i++) {
        furi_delay_ms(100);
    }
    furi_record_close(RECORD_STORAGE);

    FURI_LOG_I(
        TAG,
        "WifiSrv ready (enabled=%d, last_ssid='%s')",
        (int)wifi->settings.enabled,
        wifi->settings.last_ssid);

    /* Boot-Bringup: WiFi war beim letzten Mal global an → Radio hoch +
     * Auto-Reconnect zum zuletzt genutzten Netz (BLE ist dabei aus). */
    if(wifi->settings.enabled) {
        wifi_do_enable(wifi);
    }

    WifiMessage msg;
    while(1) {
        furi_check(furi_message_queue_get(wifi->mq, &msg, FuriWaitForever) == FuriStatusOk);
        switch(msg.type) {
        case WifiMsgGetSettings:
            msg.out_settings->enabled = wifi->enabled_flag;
            msg.out_settings->last_ssid[0] = '\0';
            strncpy(
                msg.out_settings->last_ssid,
                wifi->settings.last_ssid,
                sizeof(msg.out_settings->last_ssid) - 1);
            msg.out_settings->last_ssid[sizeof(msg.out_settings->last_ssid) - 1] = '\0';
            msg.out_settings->last_open = wifi->settings.last_open;
            break;
        case WifiMsgEnable:
            wifi_do_enable(wifi);
            break;
        case WifiMsgDisable:
            wifi_do_disable(wifi);
            break;
        case WifiMsgMarkConnected:
            wifi_do_mark_connected(wifi, msg.ssid);
            break;
        case WifiMsgTick:
            wifi_service_tick(wifi);
            break;
        }
        if(msg.lock) api_lock_unlock(msg.lock);
    }

    return 0;
}
