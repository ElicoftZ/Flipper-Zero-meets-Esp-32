#include "bt_dialog.h"

#include <dialogs/dialogs.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "BtDialog"

#define BT_DIALOG_HEADER_MAX 48
#define BT_DIALOG_TEXT_MAX   128
#define BT_DIALOG_COOLDOWN_US 2000000

typedef struct {
    char header[BT_DIALOG_HEADER_MAX];
    char text[BT_DIALOG_TEXT_MAX];
} BtDialogRequest;

static portMUX_TYPE s_dialog_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_dialog_active = false;
static volatile int64_t s_dialog_last_us = 0;
/* Set once at bt_srv entry so the dialog helper can tell service-thread calls
 * from caller/app-context calls. */
static volatile FuriThreadId s_bt_thread_id = NULL;
/* Serialized by s_dialog_active: only one request can be pending/visible, and
 * the queue holds its own copy of this request once posted. */
static BtDialogRequest s_dialog_request;
static FuriMessageQueue* s_dialog_queue = NULL;

void bt_dialog_bind_service_thread(void) {
    s_bt_thread_id = furi_thread_get_current_id();
}

static void bt_dialog_finish(bool shown) {
    taskENTER_CRITICAL(&s_dialog_lock);
    if(shown) s_dialog_last_us = esp_timer_get_time();
    s_dialog_active = false;
    taskEXIT_CRITICAL(&s_dialog_lock);
}

static int32_t bt_dialog_worker(void* context) {
    UNUSED(context);
    BtDialogRequest request;
    while(furi_message_queue_get(s_dialog_queue, &request, FuriWaitForever) == FuriStatusOk) {
        if(furi_record_exists(RECORD_DIALOGS)) {
            DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
            DialogMessage* message = dialog_message_alloc();
            if(message) {
                dialog_message_set_header(message, request.header, 64, 8, AlignCenter, AlignTop);
                dialog_message_set_text(message, request.text, 64, 34, AlignCenter, AlignCenter);
                dialog_message_set_buttons(message, NULL, NULL, "OK");
                dialog_message_show(dialogs, message);
                dialog_message_free(message);
            }
            furi_record_close(RECORD_DIALOGS);
            bt_dialog_finish(true);
        } else {
            bt_dialog_finish(false);
        }
    }
    return 0;
}

static bool bt_dialog_worker_ensure(void) {
    if(s_dialog_queue) return true;

    FuriMessageQueue* queue = furi_message_queue_alloc(1, sizeof(BtDialogRequest));
    if(!queue) return false;
    FuriThread* worker = furi_thread_alloc_ex("BtDialog", 4096, bt_dialog_worker, NULL);
    if(!worker) {
        furi_message_queue_free(queue);
        return false;
    }
    s_dialog_queue = queue;
    furi_thread_start(worker);
    return true;
}

static void bt_dialog_show_now(const char* header, const char* text) {
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogMessage* message = dialog_message_alloc();
    if(message) {
        dialog_message_set_header(message, header, 64, 8, AlignCenter, AlignTop);
        dialog_message_set_text(message, text, 64, 34, AlignCenter, AlignCenter);
        dialog_message_set_buttons(message, NULL, NULL, "OK");
        dialog_message_show(dialogs, message);
        dialog_message_free(message);
    }
    furi_record_close(RECORD_DIALOGS);
    bt_dialog_finish(true);
}

void bt_dialog_show(const char* header, const char* text) {
    if(!header || !text) return;
    if(!furi_record_exists(RECORD_DIALOGS)) return;

    taskENTER_CRITICAL(&s_dialog_lock);
    const int64_t now = esp_timer_get_time();
    if(s_dialog_active ||
       (s_dialog_last_us != 0 && now - s_dialog_last_us < BT_DIALOG_COOLDOWN_US)) {
        taskEXIT_CRITICAL(&s_dialog_lock);
        return;
    }
    s_dialog_active = true;
    taskEXIT_CRITICAL(&s_dialog_lock);

    const FuriThreadId bt_thread_id = s_bt_thread_id;
    const bool from_bt_service =
        bt_thread_id != NULL && furi_thread_get_current_id() == bt_thread_id;
    if(from_bt_service) {
        strncpy(s_dialog_request.header, header, sizeof(s_dialog_request.header) - 1U);
        s_dialog_request.header[sizeof(s_dialog_request.header) - 1U] = '\0';
        strncpy(s_dialog_request.text, text, sizeof(s_dialog_request.text) - 1U);
        s_dialog_request.text[sizeof(s_dialog_request.text) - 1U] = '\0';
        if(bt_dialog_worker_ensure() &&
           furi_message_queue_put(s_dialog_queue, &s_dialog_request, 0) == FuriStatusOk) {
            return;
        }
        FURI_LOG_W(TAG, "dialog worker unavailable; showing refusal on BT service thread");
    }

    bt_dialog_show_now(header, text);
}
