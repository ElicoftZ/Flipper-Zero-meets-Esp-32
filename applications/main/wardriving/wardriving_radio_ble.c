#include "wardriving_i.h"

#include <btshim.h>
#include <esp_bt.h>
#include <esp_heap_caps.h>
#include <furi_hal_bt.h>
#include <furi_hal_memory.h>
#include <freertos/FreeRTOS.h>

#include <ble_stack.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>

#include "../ble_spam/ble_spam_payloads.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define TAG "WardrivingBLE"

/* Same memory policy as the BLE detector: the NimBLE controller + host need
 * ~36 KB, and bring-up allocations accumulate, so refuse instead of aborting
 * inside ESP-IDF when the internal heap cannot afford the scan. */
#define WD_BLE_MIN_FREE_INTERNAL (48 * 1024)
#define WD_BLE_MIN_LARGEST_INTERNAL (24 * 1024)
/* T-Embed (PSRAM): NimBLE host buffers live in PSRAM; only the controller and
 * task TCB need internal RAM. */
#define WD_BLE_PSRAM_MIN_FREE_INTERNAL (16 * 1024)
#define WD_BLE_PSRAM_MIN_LARGEST_INTERNAL (8 * 1024)
/* GAP discovery allocates its report state and per-report buffers on top of
 * the stack footprint. After a Wi-Fi session the heap can clear the stack
 * gate above and still be too small for the scan, so the scan has its own
 * floor; below it the controller aborts instead of failing the call. */
#define WD_BLE_MIN_SCAN_FREE_INTERNAL (24 * 1024)
#define WD_BLE_PSRAM_MIN_SCAN_FREE_INTERNAL (6 * 1024)
#define WD_BLE_RETRY_MS 10000

static portMUX_TYPE s_ble_lock = portMUX_INITIALIZER_UNLOCKED;
static const FuriBleStackHooks wd_ble_hooks = {0};

bool wd_radio_ble_present(void) {
    /* bt_is_mem_released() is one-way for the boot: once released, a BLE
     * scan cannot be brought back without a reboot. */
    return !bt_is_mem_released();
}

static void wd_ble_restore_bt(WardrivingApp* app) {
    if(app && app->radio_handover) return;
    if(bt_is_mem_released()) return;
    Bt* bt = furi_record_open(RECORD_BT);
    bt_start_stack_async(bt);
    furi_record_close(RECORD_BT);
}

/* Clean up a failed BLE bring-up before giving the radio back to the service:
 * a partial NimBLE start can leave the controller enabled without a host. */
static void wd_ble_abort_bringup(WardrivingApp* app) {
    bt_radio_teardown(1000);
    wd_ble_restore_bt(app);
}

/* Tags a raw advertisement as an AirTag/Google/Samsung tracker. Apple FindMy
 * uses mfg 0x004C + type 0x12, Samsung SmartTag mfg 0x0075 / service 0xFD5A,
 * and Google covers both the Find My Device company id 0x00E0 and Fast Pair
 * service 0xFE2C. The last matching field wins. Detection is always on: BLE
 * wardriving logs every device and tracker hits are additionally tagged. */
static uint8_t wd_ble_tracker_identify(const uint8_t* data, uint8_t data_len) {
    uint8_t found = WdTrackerNone;
    if(!data) return found;
    for(uint8_t pos = 0; pos + 1 < data_len;) {
        const uint8_t field_len = data[pos];
        if(field_len == 0 || pos + field_len >= data_len) break;
        const uint8_t type = data[pos + 1];
        const uint8_t* p = &data[pos + 2];
        const uint8_t n = field_len - 1;
        if(type == 0xFF && n >= 2) {
            const uint16_t company = (uint16_t)(p[0] | (p[1] << 8));
            if(company == 0x004C && n >= 3 && p[2] == 0x12) {
                found = WdTrackerAirTag;
            } else if(company == 0x0075) {
                found = WdTrackerSamsung;
            } else if(company == 0x00E0) {
                found = WdTrackerGoogle;
            }
        } else if((type == 0x02 || type == 0x03) && n >= 2) {
            for(uint8_t i = 0; i + 1 < n; i += 2) {
                const uint16_t uuid = (uint16_t)(p[i] | (p[i + 1] << 8));
                if(uuid == 0xFD5A) found = WdTrackerSamsung;
                else if(uuid == 0xFE2C) found = WdTrackerGoogle;
            }
        }
        pos += field_len + 1;
    }
    return found;
}

static void wd_ble_parse_name(
    const uint8_t* data,
    uint8_t data_len,
    char* output,
    size_t output_size) {
    if(!output || output_size == 0) return;
    output[0] = '\0';
    if(!data) return;
    for(uint8_t pos = 0; pos + 1 < data_len;) {
        const uint8_t field_len = data[pos];
        if(field_len == 0 || pos + field_len >= data_len) break;
        const uint8_t type = data[pos + 1];
        if(type == 0x08 || type == 0x09) {
            size_t name_len = field_len - 1;
            if(name_len >= output_size) name_len = output_size - 1;
            memcpy(output, &data[pos + 2], name_len);
            output[name_len] = '\0';
            for(char* p = output; *p; ++p) {
                const unsigned char c = (unsigned char)*p;
                if(!isprint(c) || c == '\r' || c == '\n') *p = ' ';
            }
            return;
        }
        pos += field_len + 1;
    }
}

static int wd_ble_gap_cb(struct ble_gap_event* event, void* context) {
    WardrivingApp* app = context;
    if(event->type != BLE_GAP_EVENT_DISC) return 0;

    const struct ble_gap_disc_desc* d = &event->disc;
    uint8_t mac[6];
    for(int i = 0; i < 6; i++) mac[i] = d->addr.val[5 - i];

    char name[25];
    wd_ble_parse_name(d->data, d->length_data, name, sizeof(name));
    const uint8_t brand = wd_ble_tracker_identify(d->data, d->length_data);

    taskENTER_CRITICAL(&s_ble_lock);
    bool known = false;
    for(uint32_t i = 0; i < app->ble_n; i++) {
        if(memcmp(app->ble_mac[i], mac, 6) == 0) {
            known = true;
            break;
        }
    }
    if(!known && app->ble_n < WD_BLE_MAX && (app->ble_head - app->ble_tail) < WD_BLE_RING) {
        memcpy(app->ble_mac[app->ble_n], mac, 6);
        app->ble_n++;
        uint32_t slot = app->ble_head % WD_BLE_RING;
        memcpy(app->ble_ring[slot].mac, mac, 6);
        app->ble_ring[slot].rssi = d->rssi;
        app->ble_ring[slot].best_rssi = d->rssi;
        app->ble_ring[slot].brand = brand;
        memcpy(app->ble_ring[slot].name, name, sizeof(name));
        app->ble_head++;
    }
    taskEXIT_CRITICAL(&s_ble_lock);
    return 0;
}

static bool wd_ble_scan_arm(WardrivingApp* app) {
    if(ble_gap_disc_active()) {
        app->ble_scanning = true;
        return true;
    }

    struct ble_gap_disc_params params = {
        .itvl = 0x50,
        .window = 0x30,
        .filter_policy = 0,
        .limited = 0,
        .passive = 0,
        .filter_duplicates = 0,
    };
    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &params, wd_ble_gap_cb, app);
    if(rc == BLE_HS_EALREADY || rc == BLE_HS_EBUSY || rc == BLE_HS_EPREEMPTED) {
        app->ble_scanning = true;
        return true;
    }
    if(rc != 0) {
        FURI_LOG_W(TAG, "ble_gap_disc rc=%d", rc);
        app->ble_scanning = false;
        return false;
    }
    app->ble_scanning = true;
    return true;
}

static void wd_ble_drain(WardrivingApp* app) {
    for(;;) {
        WardrivingBleHit hit;
        bool have = false;
        taskENTER_CRITICAL(&s_ble_lock);
        if(app->ble_tail != app->ble_head) {
            hit = app->ble_ring[app->ble_tail % WD_BLE_RING];
            app->ble_tail++;
            have = true;
        }
        taskEXIT_CRITICAL(&s_ble_lock);
        if(!have) break;

        char ts[24];
        wd_time(ts, sizeof(ts));
        char mac[18];
        wd_mac_str(mac, hit.mac);
        char line[128];
        snprintf(line, sizeof(line), "%s,,,%s,0,%d,,,0,0,BT\n", mac, ts, (int)hit.rssi);
        wd_csv_wifi(app, line);
        if(hit.brand != WdTrackerNone) wd_findmy_log_hit(app, &hit);
        app->ble_count++;
    }
}

bool wd_radio_ble_start(WardrivingApp* app) {
    if(app->ble_up) return true;
    if(bt_is_mem_released()) {
        wd_set_error(app, "BLE released at boot");
        return false;
    }

    /* The two 2.4 GHz stacks never overlap: if Wi-Fi still owns the radio,
     * tear it down first without letting its stop restart the system BT. */
    if(app->wifi_up) {
        app->radio_handover = true;
        wd_radio_wifi_stop(app);
        app->radio_handover = false;
    }

    /* Hand the shared radio over from the BT service, then reclaim anything a
     * failed prior borrower left behind. */
    Bt* bt = furi_record_open(RECORD_BT);
    bt_stop_stack(bt);
    furi_record_close(RECORD_BT);
    bt_radio_teardown(1000);

    bool idle = false;
    for(uint32_t waited = 0; waited < 1000; waited += 20) {
        if(esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE &&
           !furi_ble_stack_is_up()) {
            idle = true;
            break;
        }
        furi_delay_ms(20);
    }
    if(!idle) {
        wd_set_error(app, "BLE radio busy");
        wd_ble_abort_bringup(app);
        return false;
    }

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(free_internal <
           furi_hal_internal_budget(WD_BLE_MIN_FREE_INTERNAL, WD_BLE_PSRAM_MIN_FREE_INTERNAL) ||
       largest_internal <
           furi_hal_internal_budget(WD_BLE_MIN_LARGEST_INTERNAL, WD_BLE_PSRAM_MIN_LARGEST_INTERNAL)) {
        wd_set_error(
            app,
            "BLE RAM %lu/%lu KB",
            (unsigned long)(free_internal / 1024),
            (unsigned long)(largest_internal / 1024));
        wd_ble_abort_bringup(app);
        return false;
    }

    if(!furi_ble_stack_start(&wd_ble_hooks, NULL)) {
        wd_set_error(app, "BLE stack failed");
        wd_ble_abort_bringup(app);
        return false;
    }

    app->ble_up = true;
    app->ble_scan_tick = 0;

    /* Mirror image of the Wi-Fi gate: a scan right after a Wi-Fi session is
     * where the controller OOMs, so refuse before arming it. */
    size_t scan_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if(scan_free <
       furi_hal_internal_budget(WD_BLE_MIN_SCAN_FREE_INTERNAL, WD_BLE_PSRAM_MIN_SCAN_FREE_INTERNAL)) {
        wd_set_error(app, "BLE RAM %lu KB", (unsigned long)(scan_free / 1024));
        wd_radio_ble_stop(app);
        return false;
    }

    if(!wd_ble_scan_arm(app)) {
        wd_radio_ble_stop(app);
        wd_set_error(app, "BLE scan failed");
        return false;
    }
    return true;
}

/* FindMy Emulate: bring up the NimBLE host/controller, advertise a single
 * non-connectable tracker payload (AirTag static frame or Samsung Buds frame;
 * Google emulation is not supported) through the extra-beacon API. */
static uint8_t wd_build_emu_payload(uint8_t type, uint8_t* buf) {
    if(type == WdTrackerAirTag) {
        uint8_t* p = buf;
        *p++ = 0x1E;
        *p++ = 0xFF;
        *p++ = 0x4C;
        *p++ = 0x00;
        *p++ = 0x12;
        *p++ = 0x19;
        *p++ = 0x00;
        for(size_t i = 0; i < 22; ++i) *p++ = 0x00;
        *p++ = 0x00;
        *p++ = 0x00;
        return 31;
    }
    if(type == WdTrackerSamsung) {
        return ble_spam_build_samsung_buds(buf, 0xFF, 0xFF, 0xFF);
    }
    return 0;
}

bool wd_radio_ble_emu_start(WardrivingApp* app) {
    if(app->emu_running) return true;
    if(app->emu_tag_type == WdTrackerGoogle) {
        wd_set_error(app, "Google emu unsupported");
        return false;
    }
    if(bt_is_mem_released()) {
        wd_set_error(app, "BLE released at boot");
        return false;
    }

    if(app->wifi_up) {
        app->radio_handover = true;
        wd_radio_wifi_stop(app);
        app->radio_handover = false;
    }

    uint8_t data[EXTRA_BEACON_MAX_DATA_SIZE];
    const uint8_t len = wd_build_emu_payload(app->emu_tag_type, data);
    if(len == 0 || len > sizeof(data)) {
        wd_set_error(app, "bad tag payload");
        return false;
    }

    Bt* bt = furi_record_open(RECORD_BT);
    bt_stop_stack(bt);
    furi_record_close(RECORD_BT);
    bt_radio_teardown(1000);

    bool idle = false;
    for(uint32_t waited = 0; waited < 1000; waited += 20) {
        if(esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE &&
           !furi_ble_stack_is_up()) {
            idle = true;
            break;
        }
        furi_delay_ms(20);
    }
    if(!idle) {
        wd_set_error(app, "BLE radio busy");
        wd_ble_abort_bringup(app);
        return false;
    }

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if(free_internal <
           furi_hal_internal_budget(WD_BLE_MIN_FREE_INTERNAL, WD_BLE_PSRAM_MIN_FREE_INTERNAL) ||
       largest_internal <
           furi_hal_internal_budget(WD_BLE_MIN_LARGEST_INTERNAL, WD_BLE_PSRAM_MIN_LARGEST_INTERNAL)) {
        wd_set_error(
            app,
            "BLE RAM %lu/%lu KB",
            (unsigned long)(free_internal / 1024),
            (unsigned long)(largest_internal / 1024));
        wd_ble_abort_bringup(app);
        return false;
    }

    if(!furi_ble_stack_start(&wd_ble_hooks, NULL)) {
        wd_set_error(app, "BLE stack failed");
        wd_ble_abort_bringup(app);
        return false;
    }

    GapExtraBeaconConfig config = {
        .min_adv_interval_ms = 5000,
        .max_adv_interval_ms = 5150,
        .adv_channel_map = GapAdvChannelMapAll,
        .adv_power_level = GapAdvPowerLevel_6dBm,
        .address_type = GapAddressTypePublic,
        .address = {0x66, 0x55, 0x44, 0x33, 0x22, 0x11},
    };
    if(!furi_hal_bt_extra_beacon_set_config(&config) ||
       !furi_hal_bt_extra_beacon_set_data(data, len) || !furi_hal_bt_extra_beacon_start()) {
        FURI_LOG_E(TAG, "Beacon configure/start failed");
        if(furi_hal_bt_extra_beacon_is_active()) furi_hal_bt_extra_beacon_stop();
        wd_ble_abort_bringup(app);
        wd_set_error(app, "beacon start failed");
        return false;
    }

    app->emu_running = true;
    return true;
}

void wd_radio_ble_emu_stop(WardrivingApp* app) {
    if(!app->emu_running) return;
    if(furi_ble_stack_is_up() && furi_hal_bt_extra_beacon_is_active()) {
        furi_hal_bt_extra_beacon_stop();
    }
    bt_radio_teardown(1000);
    app->emu_running = false;
    if(!app->wifi_up) wd_ble_restore_bt(app);
}

void wd_radio_ble_stop(WardrivingApp* app) {
    if(!app->ble_up) return;

    if(furi_ble_stack_is_up() && ble_gap_disc_active()) ble_gap_disc_cancel();
    app->ble_scanning = false;
    /* Canonical teardown: stop the NimBLE host + controller and wait until
     * the radio is actually idle before the next app borrows it. */
    bt_radio_teardown(1000);
    app->ble_up = false;

    /* Give the radio back to the system BT service unless Wi-Fi owns it
     * now (starting the manager while Wi-Fi is up would break both). */
    if(!app->wifi_up) wd_ble_restore_bt(app);
}

void wd_radio_ble_tick(WardrivingApp* app, uint32_t now) {
    if(!app->ble_up) return;
    wd_ble_drain(app);

    if(!furi_ble_stack_is_up()) {
        app->ble_scanning = false;
        return;
    }
    if(!ble_gap_disc_active()) app->ble_scanning = false;
    if(app->ble_scanning) return;
    if(app->ble_scan_tick != 0 && (now - app->ble_scan_tick) < WD_BLE_RETRY_MS) return;
    app->ble_scan_tick = now ? now : 1;
    wd_ble_scan_arm(app);
}
