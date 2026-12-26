#include "../esp_now_app.h"

#include <btshim.h>
#include <esp_err.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_log.h>
#include <furi_hal_memory.h>
#include <dialogs/dialogs.h>

#define TAG "EspNowSniff"

static void esp_now_show_init_error(void) {
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogMessage* message = dialog_message_alloc();
    if(message) {
        dialog_message_set_header(message, "ESP-Now", 64, 8, AlignCenter, AlignTop);
        dialog_message_set_text(
            message, "WiFi/ESP-NOW init\nfailed.", 64, 34, AlignCenter, AlignCenter);
        dialog_message_set_buttons(message, NULL, NULL, "OK");
        dialog_message_show(dialogs, message);
        dialog_message_free(message);
    }
    furi_record_close(RECORD_DIALOGS);
}

static EspNowApp* g_app = NULL;
static bool g_bt_was_on = false;
static FuriHalMemoryRadioSession g_wifi_core_session =
    FURI_HAL_MEMORY_RADIO_SESSION_NONE;

static void esp_now_recv_cb(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    if(!g_app || !info || !data || len <= 0) return;

    if(furi_mutex_acquire(g_app->mutex, 0) != FuriStatusOk) return;

    if(g_app->packet_count < g_app->packet_capacity) {
        EspNowPacket* pkt = &g_app->packets[g_app->packet_count];
        memcpy(pkt->mac, info->src_addr, 6);
        size_t copy_len = (size_t)len > ESP_NOW_PKT_MAX_DATA ? ESP_NOW_PKT_MAX_DATA : (size_t)len;
        memcpy(pkt->data, data, copy_len);
        pkt->data_len = (uint8_t)copy_len;
        pkt->timestamp = xTaskGetTickCount();
        g_app->packet_count++;
    }

    furi_mutex_release(g_app->mutex);
}

static void esp_now_sniff_start(EspNowApp* app) {
    if(app->sniffing) return;

    ESP_LOGI(TAG, "Starting WiFi + ESP-NOW");

    /* BLE shares the radio and internal RAM with WiFi: suspend it for the
     * sniffer session and restore it when the scene exits. */
    g_bt_was_on = false;
    {
        Bt* bt = furi_record_open(RECORD_BT);
        const BtStatus st = bt_get_status(bt);
        g_bt_was_on = st == BtStatusAdvertising || st == BtStatusConnected;
        if(g_bt_was_on) bt_stop_stack(bt);
        furi_record_close(RECORD_BT);
        if(g_bt_was_on) bt_wait_radio_idle(500);
    }

    g_wifi_core_session = furi_hal_memory_wifi_core_enter("esp_now-sniff");

    if(!furi_hal_memory_wifi_core_fits()) {
        ESP_LOGE(TAG, "WiFi core RAM low");
        furi_hal_memory_wifi_core_leave(g_wifi_core_session);
        g_wifi_core_session = FURI_HAL_MEMORY_RADIO_SESSION_NONE;
        if(g_bt_was_on) {
            g_bt_was_on = false;
            Bt* bt = furi_record_open(RECORD_BT);
            bt_start_stack_async(bt);
            furi_record_close(RECORD_BT);
        }
        dialog_message_show_not_enough_ram("ESP-Now");
        return;
    }

    esp_netif_init();
    /* The default event loop is process-global and may already exist (WiFi
     * service, wlan_app). Creating it twice is harmless; deleting it is not. */
    (void)esp_event_loop_create_default();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.static_rx_buf_num = 2;
    cfg.dynamic_rx_buf_num = 4;
    cfg.dynamic_tx_buf_num = 4;
    cfg.ampdu_rx_enable = 0;
    cfg.ampdu_tx_enable = 0;
    cfg.nvs_enable = 0;
    bool wifi_inited = false;
    bool wifi_started = false;
    bool now_inited = false;
    esp_err_t err = esp_wifi_init(&cfg);
    if(err == ESP_OK) {
        wifi_inited = true;
        err = esp_wifi_set_mode(WIFI_MODE_STA);
    }
    if(err == ESP_OK) {
        err = esp_wifi_start();
        if(err == ESP_OK) wifi_started = true;
    }
    if(err == ESP_OK) {
        err = esp_now_init();
        if(err == ESP_OK) now_inited = true;
    }
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi/ESP-NOW init failed: %s", esp_err_to_name(err));
        if(now_inited) esp_now_deinit();
        if(wifi_started) esp_wifi_stop();
        if(wifi_inited) esp_wifi_deinit();
        furi_hal_memory_wifi_core_leave(g_wifi_core_session);
        g_wifi_core_session = FURI_HAL_MEMORY_RADIO_SESSION_NONE;
        if(g_bt_was_on) {
            g_bt_was_on = false;
            Bt* bt = furi_record_open(RECORD_BT);
            bt_start_stack_async(bt);
            furi_record_close(RECORD_BT);
        }
        if(err == ESP_ERR_NO_MEM) {
            dialog_message_show_not_enough_ram("ESP-Now");
        } else {
            esp_now_show_init_error();
        }
        return;
    }

    g_app = app;
    esp_now_register_recv_cb(esp_now_recv_cb);

    app->sniffing = true;
    ESP_LOGI(TAG, "ESP-NOW sniffing active");
}

static void esp_now_sniff_stop(EspNowApp* app) {
    if(!app->sniffing) return;

    ESP_LOGI(TAG, "Stopping ESP-NOW + WiFi");

    esp_now_unregister_recv_cb();
    g_app = NULL;

    esp_now_deinit();
    esp_wifi_stop();
    esp_wifi_deinit();
    if(g_wifi_core_session != FURI_HAL_MEMORY_RADIO_SESSION_NONE) {
        furi_hal_memory_wifi_core_leave(g_wifi_core_session);
        g_wifi_core_session = FURI_HAL_MEMORY_RADIO_SESSION_NONE;
    }
    /* Do not delete the default event loop: it is shared with every other WiFi
     * user in the firmware. */
    if(g_bt_was_on) {
        g_bt_was_on = false;
        Bt* bt = furi_record_open(RECORD_BT);
        bt_start_stack_async(bt);
        furi_record_close(RECORD_BT);
    }

    app->sniffing = false;
}

static void esp_now_scene_sniff_submenu_callback(void* context, uint32_t index) {
    EspNowApp* app = context;
    app->selected_index = index;
    view_dispatcher_send_custom_event(app->view_dispatcher, index);
}

void esp_now_app_scene_sniff_on_enter(void* context) {
    EspNowApp* app = context;

    // Reset packet storage
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->packet_count = 0;
    app->last_displayed_count = 0;
    furi_mutex_release(app->mutex);

    submenu_set_header(app->submenu, "ESP-Now Sniffer");
    view_dispatcher_switch_to_view(app->view_dispatcher, EspNowViewSubmenu);

    esp_now_sniff_start(app);
}

bool esp_now_app_scene_sniff_on_event(void* context, SceneManagerEvent event) {
    EspNowApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        // Packet selected
        scene_manager_next_scene(app->scene_manager, EspNowAppScenePacketInfo);
        consumed = true;
    } else if(event.type == SceneManagerEventTypeTick) {
        // Check for new packets and update submenu
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        size_t count = app->packet_count;

        if(count > app->last_displayed_count) {
            for(size_t i = app->last_displayed_count; i < count; i++) {
                EspNowPacket* pkt = &app->packets[i];
                furi_string_printf(
                    app->text_buf,
                    "%02X:%02X:%02X:%02X:%02X:%02X (%d B)",
                    pkt->mac[0],
                    pkt->mac[1],
                    pkt->mac[2],
                    pkt->mac[3],
                    pkt->mac[4],
                    pkt->mac[5],
                    pkt->data_len);
                submenu_add_item(
                    app->submenu,
                    furi_string_get_cstr(app->text_buf),
                    i,
                    esp_now_scene_sniff_submenu_callback,
                    app);
            }
            app->last_displayed_count = count;
        }

        furi_mutex_release(app->mutex);
    }

    return consumed;
}

void esp_now_app_scene_sniff_on_exit(void* context) {
    EspNowApp* app = context;
    esp_now_sniff_stop(app);
    submenu_reset(app->submenu);
}
