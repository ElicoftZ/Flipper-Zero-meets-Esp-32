#include "esp_now_app.h"

#include <furi_hal_memory.h>
#include <dialogs/dialogs.h>

void esp_now_show_error(const char* header, const char* text) {
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogMessage* message = dialog_message_alloc();
    if(message) {
        dialog_message_set_header(message, header ? header : "ESP-Now", 64, 8, AlignCenter, AlignTop);
        dialog_message_set_text(
            message,
            text ? text : "Not enough RAM.",
            64,
            34,
            AlignCenter,
            AlignCenter);
        dialog_message_set_buttons(message, NULL, NULL, "OK");
        dialog_message_show(dialogs, message);
        dialog_message_free(message);
    }
    furi_record_close(RECORD_DIALOGS);
}

static bool esp_now_app_custom_event_callback(void* context, uint32_t event) {
    furi_assert(context);
    EspNowApp* app = context;
    return scene_manager_handle_custom_event(app->scene_manager, event);
}

static bool esp_now_app_back_event_callback(void* context) {
    furi_assert(context);
    EspNowApp* app = context;
    return scene_manager_handle_back_event(app->scene_manager);
}

static void esp_now_app_tick_event_callback(void* context) {
    furi_assert(context);
    EspNowApp* app = context;
    scene_manager_handle_tick_event(app->scene_manager);
}

static bool esp_now_app_have_ram(void) {
    const size_t free_internal = furi_hal_memory_sram_free();
    const size_t largest_internal = furi_hal_memory_sram_largest();
    const size_t min_free = furi_hal_internal_budget(32 * 1024, 8 * 1024);
    const size_t min_largest = furi_hal_internal_budget(18 * 1024, 4 * 1024);
    return free_internal >= min_free && largest_internal >= min_largest;
}

static EspNowApp* esp_now_app_alloc(void) {
    bool app_psram = false;
    EspNowApp* app =
        furi_hal_psram_calloc_gate(1, sizeof(EspNowApp), 1, &app_psram, NULL, NULL);
    if(!app) return NULL;

    /* The 64-packet capture buffer is ~17 KB: PSRAM when available, internal
     * fallback with the shared DMA reserve otherwise. */
    bool packets_psram = false;
    app->packet_capacity = ESP_NOW_PACKETS_MAX;
    app->packets = furi_hal_psram_calloc_gate(
        app->packet_capacity,
        sizeof(EspNowPacket),
        app->packet_capacity,
        &packets_psram,
        NULL,
        NULL);
    if(!app->packets) {
        furi_hal_psram_free(app);
        return NULL;
    }
    app->packet_count = 0;
    app->last_displayed_count = 0;

    app->gui = furi_record_open(RECORD_GUI);

    app->scene_manager = scene_manager_alloc(&esp_now_app_scene_handlers, app);
    app->view_dispatcher = view_dispatcher_alloc();

    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, esp_now_app_custom_event_callback);
    view_dispatcher_set_navigation_event_callback(app->view_dispatcher, esp_now_app_back_event_callback);
    view_dispatcher_set_tick_event_callback(app->view_dispatcher, esp_now_app_tick_event_callback, 250);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->submenu = submenu_alloc();
    view_dispatcher_add_view(app->view_dispatcher, EspNowViewSubmenu, submenu_get_view(app->submenu));

    app->widget = widget_alloc();
    view_dispatcher_add_view(app->view_dispatcher, EspNowViewWidget, widget_get_view(app->widget));

    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);

    app->text_buf = furi_string_alloc();

    return app;
}

static void esp_now_app_free(EspNowApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, EspNowViewSubmenu);
    view_dispatcher_remove_view(app->view_dispatcher, EspNowViewWidget);

    free(app->submenu);
    free(app->widget);

    free(app->scene_manager);
    free(app->view_dispatcher);

    furi_mutex_free(app->mutex);
    furi_hal_psram_free(app->packets);
    furi_string_free(app->text_buf);

    furi_record_close(RECORD_GUI);
    app->gui = NULL;

    furi_hal_psram_free(app);
}

int32_t esp_now_app(void* args) {
    UNUSED(args);

    if(!esp_now_app_have_ram()) {
        esp_now_show_error("ESP-Now", "Not enough RAM to start.\nClose apps or reboot.");
        return 0;
    }
    EspNowApp* app = esp_now_app_alloc();
    if(!app) {
        esp_now_show_error("ESP-Now", "Not enough RAM to start.\nClose apps or reboot.");
        return 0;
    }

    scene_manager_next_scene(app->scene_manager, EspNowAppSceneMenu);
    view_dispatcher_run(app->view_dispatcher);

    esp_now_app_free(app);
    return 0;
}
