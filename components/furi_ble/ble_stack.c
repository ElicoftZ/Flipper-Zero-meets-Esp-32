/**
 * @file ble_stack.c
 * Shared NimBLE host/controller bring-up for the Flipper ESP32 BLE profiles.
 *
 * Init sequence (ESP-IDF v5.4.1, see examples/bluetooth/nimble/bleprph and
 * components/bt/test_apps/memory_release):
 *   nvs_flash_init() -> nimble_port_init()   [controller init+enable, host init]
 *   -> ble_store_config_init() + clear stale ble_hs_cfg sync/reset cbs
 *   -> hooks->register_services()            [GATT still mutable]
 *   -> wrap ble_hs_cfg.sync_cb/reset_cb (chaining any cb the hook installed)
 *   -> nimble_port_freertos_init()           [starts the "nimble_host" task]
 *   -> wait for sync (5 s cap)
 *
 * Teardown sequence:
 *   nimble_port_stop()                        [only if synced; graceful host stop]
 *   else nimble_port_freertos_deinit()        [hard host-task delete]
 *   -> nimble_port_deinit()                   [host deinit + controller disable+deinit]
 */

#include "ble_stack.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <esp_bt.h>
#include <esp_err.h>
#include <esp_log.h>
#include <furi_hal_memory.h>
#include <nvs_flash.h>

#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>
#include <host/ble_hs.h>
#include <host/ble_store.h>

/* NVS-backed NimBLE bond store init (host/store/config) — defined in
 * ble_store_config.c but not declared in any public header. */
extern void ble_store_config_init(void);

#define TAG "ble_stack"

#define BLE_STACK_SYNC_TIMEOUT_MS 5000

static SemaphoreHandle_t s_mutex; /* protects start/stop state transitions */
/* Created once, never deleted: signaled from the NimBLE host task; deleting it
 * on a timeout path would leave a late give on a dead handle (crash). */
static SemaphoreHandle_t s_sync_sem;
/* Signaled by the NimBLE host task immediately before it self-deletes, so
 * teardown can wait for the task to finish before freeing stack/transport
 * state. Created once, never deleted (same rationale as s_sync_sem). */
static SemaphoreHandle_t s_host_exited_sem;
static volatile bool s_started = false;
static volatile bool s_synced = false;

static const FuriBleStackHooks* s_hooks = NULL;
static void* s_hooks_ctx = NULL;
/* Any sync/reset cb installed by the profile's register_services hook (the
 * esp-hidd NimBLE backend overwrites ble_hs_cfg.sync_cb); chained in.
 * ble_hs_sync_fn / ble_hs_reset_fn are FUNCTION types, not pointers. */
static ble_hs_sync_fn* s_prev_sync;
static ble_hs_reset_fn* s_prev_reset;

static void ble_stack_on_sync(void) {
    s_synced = true;
    if(s_hooks && s_hooks->on_sync) {
        s_hooks->on_sync(s_hooks_ctx);
    }
    if(s_prev_sync) {
        s_prev_sync();
    }
    if(s_sync_sem) {
        xSemaphoreGive(s_sync_sem);
    }
}

static void ble_stack_on_reset(int reason) {
    ESP_LOGW(TAG, "NimBLE host reset, reason=%d", reason);
    s_synced = false;
    if(s_prev_reset) {
        s_prev_reset(reason);
    }
}

static void ble_stack_host_task(void* param) {
    (void)param;
    /* Returns only after nimble_port_stop() was executed. */
    nimble_port_run();
    /* Do NOT call nimble_port_freertos_deinit() here. It calls
     * esp_nimble_disable(), which deletes the GLOBAL host_task_h handle. By the
     * time this task resumes, a new host task may already have replaced that
     * global handle, so the dying task would delete the new NimBLE host task.
     * Self-delete without touching the global; esp_nimble_enable() overwrites
     * the stale handle on the next start. */
    if(s_host_exited_sem) xSemaphoreGive(s_host_exited_sem);
    vTaskDelete(NULL);
}

/* Wait until the gracefully-stopped host task has returned from
 * nimble_port_run() and is no longer using any NimBLE host structures before
 * nimble_port_deinit() frees them. Bounded so a stuck task cannot wedge exit. */
static bool ble_stack_wait_host_exit(void) {
    if(s_host_exited_sem &&
       xSemaphoreTake(s_host_exited_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGW(TAG, "timed out waiting for NimBLE host task exit");
        return false;
    }
    return true;
}

/* Bring the controller back to IDLE from any enabled/inited state so a failed
 * start or a partial teardown never leaves RAM held for the next stack owner. */
static void ble_stack_controller_cleanup(void) {
    esp_bt_controller_status_t status = esp_bt_controller_get_status();
    if(status == ESP_BT_CONTROLLER_STATUS_ENABLED) {
        esp_err_t err = esp_bt_controller_disable();
        if(err != ESP_OK) {
            ESP_LOGW(TAG, "controller disable failed: %s", esp_err_to_name(err));
        }
        status = esp_bt_controller_get_status();
    }
    if(status == ESP_BT_CONTROLLER_STATUS_INITED) {
        esp_err_t err = esp_bt_controller_deinit();
        if(err != ESP_OK) {
            ESP_LOGW(TAG, "controller deinit failed: %s", esp_err_to_name(err));
        }
    }
}

static void ble_stack_stop_internal(void) {
    /* Default-allocation heap mode is only held while controller/host memory is
     * being created or torn down: plain malloc() must stay in internal SRAM so
     * the controller/DMA pools do not land in PSRAM on T-Embed. Explicit PSRAM
     * allocations (NimBLE host buffers) are unaffected. */
    FuriHalMemoryRadioSession teardown_session =
        furi_hal_memory_ble_core_enter("ble-teardown");
    bool graceful = false;
    if(s_synced) {
        int rc = nimble_port_stop();
        if(rc != 0) {
            ESP_LOGE(TAG, "nimble_port_stop failed: %d — forcing task delete", rc);
            nimble_port_freertos_deinit();
        } else {
            graceful = true;
        }
    } else {
        /* Never synced: ble_hs_stop() would pend forever. The host task is
         * idle in this state, so a hard delete is safe. */
        ESP_LOGW(TAG, "NimBLE host never synced; hard-stopping host task");
        nimble_port_freertos_deinit();
    }
    if(graceful && !ble_stack_wait_host_exit()) {
        /* Do not free NimBLE host structures out from under a still-running task. */
        ESP_LOGW(TAG, "forcing NimBLE host task delete after exit timeout");
        nimble_port_freertos_deinit();
    }
    esp_err_t err = nimble_port_deinit();
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_deinit failed: %s", esp_err_to_name(err));
    }
    ble_stack_controller_cleanup();
    /* The host/controller tasks self-delete during deinit; yield so the idle
     * task returns their TCB/stack before the caller's heap gate reads free
     * RAM for the next stack owner. */
    vTaskDelay(pdMS_TO_TICKS(5));
    furi_hal_memory_ble_core_leave(teardown_session);
    s_hooks = NULL;
    s_hooks_ctx = NULL;
    s_prev_sync = NULL;
    s_prev_reset = NULL;
    s_started = false;
    s_synced = false;
}

bool furi_ble_stack_start(const FuriBleStackHooks* hooks, void* context) {
    if(!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
    }
    if(!s_mutex) return false;
    if(!s_sync_sem) {
        s_sync_sem = xSemaphoreCreateBinary();
    }
    if(!s_host_exited_sem) {
        s_host_exited_sem = xSemaphoreCreateBinary();
    }
    if(!s_sync_sem || !s_host_exited_sem) return false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if(s_started) {
        const bool ok = s_synced;
        xSemaphoreGive(s_mutex);
        return ok;
    }

    /* Shared BLE core budget (furi_hal_memory.h): refuse before entering IDF
     * when internal SRAM cannot cover the controller + host bring-up, so an
     * OOM aborts nowhere inside ESP-IDF. */
    FuriHalMemoryBleBudget budget;
    furi_hal_memory_ble_budget_get(&budget);
    const size_t free_internal = furi_hal_memory_sram_free();
    const size_t largest_internal = furi_hal_memory_sram_largest();
    if(!furi_hal_memory_ble_core_fits_values(free_internal, largest_internal)) {
        ESP_LOGE(
            TAG,
            "Not enough internal RAM for BLE: %u free, %u largest (need %u / %u)",
            (unsigned)free_internal,
            (unsigned)largest_internal,
            (unsigned)budget.min_free_internal,
            (unsigned)budget.min_largest_internal);
        xSemaphoreGive(s_mutex);
        return false;
    }

    /* Bring-up window: keep plain malloc() in internal SRAM while the
     * controller and its DMA pools are created and the NimBLE host initializes,
     * then restore the board default heap policy once the host has synced so
     * the T-Embed does not keep default allocations pinned to SRAM while BLE
     * simply sits idle. */
    FuriHalMemoryRadioSession bringup_session =
        furi_hal_memory_ble_core_enter("ble-bringup");

    /* NVS is used by the controller (calibration) and the NimBLE bond store. */
    esp_err_t err = nvs_flash_init();
    if(err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erase, reinitializing");
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        furi_hal_memory_ble_core_leave(bringup_session);
        xSemaphoreGive(s_mutex);
        return false;
    }

    /* ESP32-S3 has no Classic controller — a no-op that keeps parity with the
     * old Bluedroid path. Errors are tolerated. */
    esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);

    err = nimble_port_init();
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        ble_stack_controller_cleanup();
        furi_hal_memory_ble_core_leave(bringup_session);
        xSemaphoreGive(s_mutex);
        return false;
    }

    /* Persist bonds (security + CCCD) in NVS, drop-oldest on overflow. */
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();

    /* ble_hs_cfg is a process-global and ble_hs_deinit() (called by
     * nimble_port_deinit()) does NOT reset sync_cb/reset_cb, so the wrappers
     * installed by a previous start survive the teardown. Clear them before
     * the hook runs; otherwise the chaining below captures ble_stack_on_sync
     * as s_prev_sync and the next sync recurses into itself until the host
     * task overflows its stack. */
    ble_hs_cfg.sync_cb = NULL;
    ble_hs_cfg.reset_cb = NULL;

    s_hooks = hooks;
    s_hooks_ctx = context;
    s_prev_sync = NULL;
    s_prev_reset = NULL;

    if(hooks && hooks->register_services) {
        if(hooks->register_services(context) != 0) {
            ESP_LOGE(TAG, "profile service registration failed");
            nimble_port_deinit();
            ble_stack_controller_cleanup();
            furi_hal_memory_ble_core_leave(bringup_session);
            xSemaphoreGive(s_mutex);
            return false;
        }
    }

    /* Chain any sync/reset cb the hook installed (esp-hidd does) behind our
     * own wrappers. */
    s_prev_sync = ble_hs_cfg.sync_cb;
    s_prev_reset = ble_hs_cfg.reset_cb;
    ble_hs_cfg.sync_cb = ble_stack_on_sync;
    ble_hs_cfg.reset_cb = ble_stack_on_reset;

    s_synced = false;
    xSemaphoreTake(s_sync_sem, 0); /* drain a stale give */
    xSemaphoreTake(s_host_exited_sem, 0);

    nimble_port_freertos_init(ble_stack_host_task);

    if(xSemaphoreTake(s_sync_sem, pdMS_TO_TICKS(BLE_STACK_SYNC_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "timeout waiting for NimBLE host sync");
        ble_stack_stop_internal();
        furi_hal_memory_ble_core_leave(bringup_session);
        xSemaphoreGive(s_mutex);
        return false;
    }

    s_started = true;
    /* Host synced: controller/DMA memory is in place, release the heap mode so
     * default allocations follow the board's normal PSRAM-first policy again. */
    furi_hal_memory_ble_core_leave(bringup_session);
    ESP_LOGI(TAG, "NimBLE stack up (controller + host synced)");
    xSemaphoreGive(s_mutex);
    return true;
}

void furi_ble_stack_stop(void) {
    if(!s_mutex) return; /* never started */
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if(!s_started) {
        /* A failed start or deinit can leave the controller ENABLED while the
         * host is already down. Reclaim it here so a later start does not try
         * to initialize the controller a second time. */
        FuriHalMemoryRadioSession cleanup_session =
            furi_hal_memory_ble_core_enter("ble-cleanup");
        ble_stack_controller_cleanup();
        vTaskDelay(pdMS_TO_TICKS(5));
        furi_hal_memory_ble_core_leave(cleanup_session);
        xSemaphoreGive(s_mutex);
        return;
    }
    ble_stack_stop_internal();
    ESP_LOGI(TAG, "NimBLE stack down (host + controller deinitialized)");
    xSemaphoreGive(s_mutex);
}

bool furi_ble_stack_is_up(void) {
    return s_started && s_synced;
}
