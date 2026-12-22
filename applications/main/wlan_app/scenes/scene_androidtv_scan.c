/* Android TV step 1: discover Android TV / Google TV boxes on the LAN.
 *
 * Reuses the already-scanned LAN device list (app->devices) and TCP-probes
 * port 6466 (the Android TV Remote v2 control port) on each host, keeping the
 * ones that answer. The probe runs on a dedicated task with a bounded number
 * of concurrent sockets; every socket is closed before it ends. The result
 * list shows the device name (IP fallback) in the shared LAN list view; OK
 * continues to the remote scene, which connects (or routes to pairing if not
 * paired yet).
 *
 * Ported from Sor3nt's Flipper-Zero-ESP32-Port v2.0.0
 * (applications/main/wlan_app/scenes/scene_androidtv_scan.c, GPL-3.0) and
 * extended for this tree: WiFi-off / no-device / low-RAM reasons, a bounded
 * scan table and bounded socket batch for the no-PSRAM Cardputer.
 */

#include "../wlan_app.h"
#include "../wlan_androidtv.h"
#include "../wlan_hal.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <furi_hal_memory.h>
#include <sdkconfig.h>

#define ATV_TAG "WlanAtvScan"
#define ATV_SCAN_PORT 6466
// Give each batch its own short deadline: an Android TV in WiFi power-save
// often misses the first SYN, so probing concurrently gives every host the
// full window instead of N x timeout.
#define ATV_CONNECT_TIMEOUT_MS 2000
#define ATV_SCAN_MAX 16
#define ATV_SCAN_MAX_INTERNAL 8
/* Concurrent probe sockets, bounded to what the board can spare:
 * Cardputer has LWIP_MAX_SOCKETS=8 (3 are used internally by lwIP), the
 * PSRAM T-Embed has 16. Never open more than this batch at once. */
#if CONFIG_LWIP_MAX_SOCKETS >= 16
#define ATV_SCAN_BATCH 8
#else
#define ATV_SCAN_BATCH 4
#endif
#define ATV_SCAN_TASK_STACK_PSRAM    4096
#define ATV_SCAN_TASK_STACK_INTERNAL 3072

typedef struct {
    uint32_t ip; // network byte order
    char name[WLAN_APP_HOSTNAME_MAX];
} AtvServer;

typedef enum {
    AtvScanViewList = 0,
    AtvScanViewWifiOff,
    AtvScanViewNoRam,
} AtvScanViewState;

static AtvServer* s_servers;
static uint8_t s_servers_cap;
static volatile uint8_t s_count;
static volatile bool s_scanning;
static volatile bool s_scan_complete;
static volatile bool s_scan_done;
static volatile bool s_wifi_lost;
static volatile uint8_t s_progress;
static volatile bool s_cancel;
static TaskHandle_t s_task;
static StackType_t* s_task_stack;
static size_t s_task_stack_bytes;
static StaticTask_t* s_task_tcb;
static uint8_t s_rendered;
static bool s_result_rendered;
static AtvScanViewState s_view_state;

static void atv_scan_format_ip(uint32_t ip, char* out, size_t sz) {
    snprintf(
        out,
        sz,
        "%u.%u.%u.%u",
        (unsigned)(ip & 0xFF),
        (unsigned)((ip >> 8) & 0xFF),
        (unsigned)((ip >> 16) & 0xFF),
        (unsigned)((ip >> 24) & 0xFF));
}

/* Probe port 6466 on a batch of hosts concurrently. Fills open[] (true = the
 * host accepted the TCP connection within the deadline). Every host in the
 * batch gets the full window in parallel; every fd is closed before return. */
static void atv_probe_batch(const uint32_t* ips, uint8_t n, bool* open) {
    int fds[ATV_SCAN_BATCH];
    bool pending[ATV_SCAN_BATCH];

    for(uint8_t i = 0; i < n; ++i) {
        open[i] = false;
        pending[i] = false;
        fds[i] = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if(fds[i] < 0) continue;
        int flags = fcntl(fds[i], F_GETFL, 0);
        if(flags >= 0) fcntl(fds[i], F_SETFL, flags | O_NONBLOCK);
        struct sockaddr_in addr = {
            .sin_family = AF_INET,
            .sin_port = htons(ATV_SCAN_PORT),
            .sin_addr.s_addr = ips[i],
        };
        int ret = connect(fds[i], (struct sockaddr*)&addr, sizeof(addr));
        if(ret == 0) {
            open[i] = true;
        } else if(errno == EINPROGRESS) {
            pending[i] = true;
        } else {
            close(fds[i]);
            fds[i] = -1;
        }
    }

    uint32_t start = furi_get_tick();
    for(;;) {
        fd_set wset;
        FD_ZERO(&wset);
        int maxfd = -1;
        bool any = false;
        for(uint8_t i = 0; i < n; ++i) {
            if(pending[i] && fds[i] >= 0) {
                FD_SET(fds[i], &wset);
                if(fds[i] > maxfd) maxfd = fds[i];
                any = true;
            }
        }
        if(!any || s_cancel || !wlan_hal_is_connected()) break;
        if((furi_get_tick() - start) > furi_ms_to_ticks(ATV_CONNECT_TIMEOUT_MS)) break;

        struct timeval tv = {.tv_sec = 0, .tv_usec = 100 * 1000};
        int r = select(maxfd + 1, NULL, &wset, NULL, &tv);
        if(r < 0) break;
        if(r == 0) continue;
        for(uint8_t i = 0; i < n; ++i) {
            if(pending[i] && fds[i] >= 0 && FD_ISSET(fds[i], &wset)) {
                int err = 0;
                socklen_t len = sizeof(err);
                getsockopt(fds[i], SOL_SOCKET, SO_ERROR, &err, &len);
                open[i] = (err == 0);
                pending[i] = false;
            }
        }
    }

    for(uint8_t i = 0; i < n; ++i) {
        if(fds[i] >= 0) close(fds[i]);
    }
}

static void atv_scan_task_fn(void* arg) {
    WlanApp* app = arg;
    uint16_t total = app->device_count;
    ESP_LOGI(ATV_TAG, "probing 6466 on %u known host(s)", (unsigned)total);
    for(uint16_t base = 0; base < total && !s_cancel; base += ATV_SCAN_BATCH) {
        if(!wlan_hal_is_connected()) {
            s_wifi_lost = true;
            break;
        }
        uint8_t n = (uint8_t)((total - base) < ATV_SCAN_BATCH ? (total - base) : ATV_SCAN_BATCH);
        uint32_t ips[ATV_SCAN_BATCH];
        bool open[ATV_SCAN_BATCH];
        for(uint8_t i = 0; i < n; ++i) ips[i] = app->devices[base + i].ip;

        atv_probe_batch(ips, n, open);
        if(!wlan_hal_is_connected()) {
            s_wifi_lost = true;
            break;
        }

        for(uint8_t i = 0; i < n; ++i) {
            if(open[i] && s_servers && s_count < s_servers_cap) {
                AtvServer* srv = &s_servers[s_count];
                srv->ip = app->devices[base + i].ip;
                strncpy(
                    srv->name,
                    app->devices[base + i].hostname,
                    sizeof(srv->name) - 1);
                srv->name[sizeof(srv->name) - 1] = '\0';
                s_count++;
            }
        }
        uint16_t done = (uint16_t)(base + n);
        if(total) s_progress = (uint8_t)((done * 100u) / total);
    }
    ESP_LOGI(ATV_TAG, "scan done: %u Android TV(s)", (unsigned)s_count);
    if(!s_cancel) s_progress = 100;
    s_scan_complete = !s_cancel;
    s_scanning = false;
    s_scan_done = true;
    s_task = NULL;
    vTaskDelete(NULL);
}

static void atv_scan_stop_thread(void) {
    s_cancel = true;
    if(s_task || s_scanning) {
        s_scanning = false;
        for(int i = 0; i < 300 && !s_scan_done; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if(s_scan_done) vTaskDelay(pdMS_TO_TICKS(20));
    } else {
        s_scan_done = true;
    }
    if(s_task_stack) {
        furi_hal_psram_free(s_task_stack);
        s_task_stack = NULL;
        s_task_stack_bytes = 0;
    }
    if(s_task_tcb) {
        furi_hal_psram_free(s_task_tcb);
        s_task_tcb = NULL;
    }
    s_task = NULL;
}

static void atv_scan_render(WlanApp* app, bool keep_selection) {
    View* v = app->view_lan;
    uint8_t sel = keep_selection ? wlan_lan_view_get_selected(v) : 0;

    wlan_lan_view_clear(v);
    const char* empty;
    if(!s_scan_complete) {
        empty = "Scanning...";
    } else if(app->device_count == 0) {
        empty = "No LAN devices";
    } else {
        empty = "No Android TVs";
    }
    wlan_lan_view_set_empty_text(v, empty);

    uint8_t n = s_count;
    for(uint8_t i = 0; i < n; ++i) {
        char ip_buf[20];
        atv_scan_format_ip(s_servers[i].ip, ip_buf, sizeof(ip_buf));
        const char* disp = s_servers[i].name[0] ? s_servers[i].name : ip_buf;
        wlan_lan_view_add_device(v, disp, NULL, NULL, NULL, true, i);
    }
    if(sel < n) wlan_lan_view_set_selected(v, sel);
    s_rendered = n;
}

static void atv_scan_retry_cb(GuiButtonType result, InputType type, void* context) {
    WlanApp* app = context;
    if(type == InputTypeShort && result == GuiButtonTypeCenter) {
        view_dispatcher_send_custom_event(app->view_dispatcher, WlanAppCustomEventAndroidTvRetry);
    }
}

static void atv_scan_show_error(WlanApp* app, const char* line1, const char* line2) {
    widget_reset(app->widget);
    widget_add_string_element(
        app->widget, 64, 12, AlignCenter, AlignTop, FontPrimary, "Android TV");
    widget_add_string_element(
        app->widget, 64, 30, AlignCenter, AlignTop, FontSecondary, line1);
    widget_add_string_element(
        app->widget, 64, 42, AlignCenter, AlignTop, FontSecondary, line2);
    widget_add_button_element(
        app->widget, GuiButtonTypeCenter, "Retry", atv_scan_retry_cb, app);
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewWidget);
}

static void atv_scan_start(WlanApp* app) {
    atv_scan_stop_thread();

    s_count = 0;
    s_progress = 0;
    s_scan_complete = false;
    s_scan_done = false;
    s_wifi_lost = false;
    s_cancel = false;
    s_rendered = 0;
    s_result_rendered = false;
    s_task = NULL;

    if(!s_servers) {
        FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
        bool used_psram = false;
        size_t actual_bytes = 0;
        s_servers = furi_hal_psram_calloc_gate(
            ATV_SCAN_MAX,
            sizeof(AtvServer),
            ATV_SCAN_MAX_INTERNAL,
            &used_psram,
            &actual_bytes,
            &psram_status);
        s_servers_cap = s_servers ? (uint8_t)(actual_bytes / sizeof(AtvServer)) : 0;
        if(s_servers && !used_psram) {
            ESP_LOGI(
                ATV_TAG,
                "scan table: %s; using %u internal slots",
                furi_hal_psram_status_text(psram_status),
                (unsigned)s_servers_cap);
        }
    }
    if(!wlan_hal_is_started() || !wlan_hal_is_connected()) {
        s_scan_done = true;
        s_view_state = AtvScanViewWifiOff;
        atv_scan_show_error(app, "WiFi is off", "Connect to WiFi first");
        return;
    }
    if(!s_servers) {
        s_scan_done = true;
        s_view_state = AtvScanViewNoRam;
        atv_scan_show_error(app, "Not enough RAM", "Buffer alloc failed");
        return;
    }

    s_view_state = AtvScanViewList;
    View* v = app->view_lan;
    wlan_lan_view_clear_menu(v);
    wlan_lan_view_close_menu(v);
    wlan_lan_view_set_header_title(v, "Android TV");
    wlan_lan_view_set_force_selection_counter(v, false);
    atv_scan_render(app, false);
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewLan);

    s_scanning = true;
    FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
    bool stack_psram = false;
    size_t stack_actual = 0;
    if(!s_task_stack) {
        s_task_stack = furi_hal_psram_alloc_gate(
            ATV_SCAN_TASK_STACK_PSRAM,
            ATV_SCAN_TASK_STACK_INTERNAL,
            &stack_psram,
            &stack_actual,
            &psram_status);
        s_task_stack_bytes = stack_actual;
    }
    if(!s_task_tcb) {
        s_task_tcb = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if(!s_task_stack || !s_task_stack_bytes || !s_task_tcb) {
        s_scanning = false;
        s_scan_complete = true;
        s_scan_done = true;
        s_task = NULL;
        s_progress = 100;
        s_view_state = AtvScanViewNoRam;
        if(s_task_stack) {
            furi_hal_psram_free(s_task_stack);
            s_task_stack = NULL;
            s_task_stack_bytes = 0;
        }
        if(s_task_tcb) {
            furi_hal_psram_free(s_task_tcb);
            s_task_tcb = NULL;
        }
        atv_scan_show_error(app, "Not enough RAM", "Scan task failed");
        return;
    }
    s_task = xTaskCreateStaticPinnedToCore(
        atv_scan_task_fn,
        "AtvScan",
        (uint32_t)(s_task_stack_bytes / sizeof(StackType_t)),
        app,
        4,
        s_task_stack,
        s_task_tcb,
        0);
    if(!s_task) {
        s_scanning = false;
        s_scan_complete = true;
        s_scan_done = true;
        s_task = NULL;
        s_progress = 100;
        s_view_state = AtvScanViewNoRam;
        furi_hal_psram_free(s_task_stack);
        s_task_stack = NULL;
        s_task_stack_bytes = 0;
        furi_hal_psram_free(s_task_tcb);
        s_task_tcb = NULL;
        atv_scan_show_error(app, "Not enough RAM", "Scan task failed");
    }
}

void wlan_app_scene_androidtv_scan_on_enter(void* context) {
    WlanApp* app = context;
    atv_scan_start(app);
}

bool wlan_app_scene_androidtv_scan_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeTick) {
        if(s_view_state == AtvScanViewList) {
            if(s_wifi_lost || (s_scan_complete && !wlan_hal_is_connected())) {
                s_view_state = AtvScanViewWifiOff;
                atv_scan_stop_thread();
                atv_scan_show_error(app, "WiFi is off", "Connect to WiFi first");
            } else {
                char title[24];
                if(s_scan_complete) {
                    snprintf(title, sizeof(title), "TVs (%u)", (unsigned)s_count);
                } else {
                    snprintf(title, sizeof(title), "TV Scan %u%%", (unsigned)s_progress);
                }
                wlan_lan_view_set_header_title(app->view_lan, title);
                if(s_count != s_rendered || (s_scan_complete && !s_result_rendered)) {
                    atv_scan_render(app, true);
                    if(s_scan_complete) s_result_rendered = true;
                }
            }
            consumed = true;
        }
    } else if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == WlanAppCustomEventAndroidTvRetry) {
            atv_scan_start(app);
            consumed = true;
        } else if(event.event == WlanAppCustomEventLanItemOk) {
            if(s_view_state == AtvScanViewList) {
                uint8_t sel = wlan_lan_view_get_selected(app->view_lan);
                WlanLanItem it = wlan_lan_view_get_item(app->view_lan, sel);
                if(it.kind == WlanLanItemKindDevice && it.user_id < s_count) {
                    AtvServer* srv = &s_servers[it.user_id];
                    atv_scan_format_ip(srv->ip, app->androidtv_ip, sizeof(app->androidtv_ip));
                    strncpy(
                        app->androidtv_name,
                        srv->name,
                        sizeof(app->androidtv_name) - 1);
                    app->androidtv_name[sizeof(app->androidtv_name) - 1] = '\0';
                    atv_scan_stop_thread();
                    scene_manager_next_scene(app->scene_manager, WlanAppSceneAndroidTvRemote);
                }
            }
            consumed = true;
        }
    } else if(event.type == SceneManagerEventTypeBack) {
        atv_scan_stop_thread();
        /* Leaving the feature entirely: release the worker stack/buffers and
         * its idle socket state so later WiFi tools have the RAM back. */
        if(app->androidtv) {
            wlan_androidtv_free(app->androidtv);
            app->androidtv = NULL;
        }
        scene_manager_previous_scene(app->scene_manager);
        consumed = true;
    }

    return consumed;
}

void wlan_app_scene_androidtv_scan_on_exit(void* context) {
    WlanApp* app = context;

    atv_scan_stop_thread();

    View* v = app->view_lan;
    wlan_lan_view_clear_menu(v);
    wlan_lan_view_close_menu(v);
    wlan_lan_view_clear(v);
    wlan_lan_view_set_header_title(v, NULL);
    wlan_lan_view_set_empty_text(v, NULL);
    wlan_lan_view_set_force_selection_counter(v, false);
    widget_reset(app->widget);

    if(s_servers) {
        furi_hal_psram_free(s_servers);
        s_servers = NULL;
        s_servers_cap = 0;
    }
    s_count = 0;
    s_rendered = 0;
    s_scanning = false;
    s_scan_done = true;
    s_wifi_lost = false;
    s_view_state = AtvScanViewList;
}
