#include "loader.h"
#include "loader_i.h"
#include <applications.h>
#include <flipper_application/flipper_application.h>
#include <flipper_application/api_hashtable/api_hashtable.h>
#include <storage/storage.h>
#include <toolbox/path.h>
#include <dialogs/dialogs.h>
#include <furi_hal_diag.h>
#include <furi_hal_bt.h>
#include <furi_hal_memory.h>
#include <esp_heap_caps.h>
#include <esp_system.h>

#define diag_flash_log(...) fw_diag_log(__VA_ARGS__)

extern const ElfApiInterface* const firmware_api_interface;

#define TAG "Loader"

#define LOADER_MAGIC_THREAD_VALUE 0xDEADBEEF

// API

static LoaderMessageLoaderStatusResult loader_start_internal(
    Loader* loader,
    const char* name,
    const char* args,
    FuriString* error_message) {
    LoaderMessage message;
    LoaderMessageLoaderStatusResult result;

    message.type = LoaderMessageTypeStartByName;
    message.start.name = name;
    message.start.args = args;
    message.start.error_message = error_message;
    message.api_lock = api_lock_alloc_locked();
    message.status_value = &result;
    furi_message_queue_put(loader->queue, &message, FuriWaitForever);
    api_lock_wait_unlock_and_free(message.api_lock);

    return result;
}

LoaderStatus loader_start(
    Loader* loader,
    const char* name,
    const char* args,
    FuriString* error_message) {
    furi_check(loader);
    furi_check(name);

    LoaderMessageLoaderStatusResult result =
        loader_start_internal(loader, name, args, error_message);
    return result.value;
}

LoaderStatus
    loader_start_with_gui_error(Loader* loader, const char* name, const char* args) {
    furi_check(loader);
    furi_check(name);

    FuriString* error_message = furi_string_alloc();
    LoaderMessageLoaderStatusResult result =
        loader_start_internal(loader, name, args, error_message);
    if(result.value != LoaderStatusOk) {
        FURI_LOG_E(TAG, "Start error: %s", furi_string_get_cstr(error_message));
    }
    furi_string_free(error_message);
    return result.value;
}

void loader_start_detached_with_gui_error(
    Loader* loader,
    const char* name,
    const char* args) {
    furi_check(loader);
    furi_check(name);

    LoaderMessage message = {
        .type = LoaderMessageTypeStartByNameDetachedWithGuiError,
        .start.name = strdup(name),
        .start.args = args ? strdup(args) : NULL,
    };
    furi_message_queue_put(loader->queue, &message, FuriWaitForever);
}

static void
    loader_generic_synchronous_request(Loader* loader, LoaderMessage* message) {
    furi_check(loader);
    message->api_lock = api_lock_alloc_locked();
    furi_message_queue_put(loader->queue, message, FuriWaitForever);
    api_lock_wait_unlock_and_free(message->api_lock);
}

bool loader_lock(Loader* loader) {
    LoaderMessageBoolResult result;
    LoaderMessage message = {
        .type = LoaderMessageTypeLock,
        .bool_value = &result,
    };
    loader_generic_synchronous_request(loader, &message);
    return result.value;
}

void loader_unlock(Loader* loader) {
    furi_check(loader);

    LoaderMessage message;
    message.type = LoaderMessageTypeUnlock;

    furi_message_queue_put(loader->queue, &message, FuriWaitForever);
}

bool loader_is_locked(Loader* loader) {
    LoaderMessageBoolResult result;
    LoaderMessage message = {
        .type = LoaderMessageTypeIsLocked,
        .bool_value = &result,
    };
    loader_generic_synchronous_request(loader, &message);
    return result.value;
}

void loader_show_menu(Loader* loader) {
    furi_check(loader);

    LoaderMessage message;
    message.type = LoaderMessageTypeShowMenu;

    furi_message_queue_put(loader->queue, &message, FuriWaitForever);
}

void loader_refresh_menu(Loader* loader) {
    furi_check(loader);

    LoaderMessage message;
    message.type = LoaderMessageTypeRefreshMenu;

    furi_message_queue_put(loader->queue, &message, FuriWaitForever);
}

FuriPubSub* loader_get_pubsub(Loader* loader) {
    furi_check(loader);
    return loader->pubsub;
}

void loader_enqueue_launch(
    Loader* instance,
    const char* name,
    const char* args,
    LoaderDeferredLaunchFlag flags) {
    UNUSED(flags);
    /* ESP32 port: no deferred launch queue, just start directly */
    loader_start_detached_with_gui_error(instance, name, args);
}

bool loader_get_application_launch_path(Loader* instance, FuriString* path) {
    UNUSED(instance);
    UNUSED(path);
    /* ESP32 port: no FAP paths */
    return false;
}

// callbacks

static void loader_menu_closed_callback(void* context) {
    Loader* loader = context;
    LoaderMessage message;
    message.type = LoaderMessageTypeMenuClosed;
    furi_message_queue_put(loader->queue, &message, FuriWaitForever);
}

static void loader_applications_closed_callback(void* context) {
    Loader* loader = context;
    LoaderMessage message;
    message.type = LoaderMessageTypeApplicationsClosed;
    furi_message_queue_put(loader->queue, &message, FuriWaitForever);
}

static void loader_thread_state_callback(
    FuriThread* thread,
    FuriThreadState thread_state,
    void* context) {
    UNUSED(thread);
    furi_assert(context);

    if(thread_state == FuriThreadStateStopped) {
        Loader* loader = context;
        LoaderMessage message;
        message.type = LoaderMessageTypeAppClosed;
        furi_message_queue_put(loader->queue, &message, FuriWaitForever);
    }
}

// implementation

static Loader* loader_alloc(void) {
    Loader* loader = malloc(sizeof(Loader));
    memset(loader, 0, sizeof(Loader));
    loader->pubsub = furi_pubsub_alloc();
    loader->queue = furi_message_queue_alloc(8, sizeof(LoaderMessage));
    loader->gui = furi_record_open(RECORD_GUI);
    loader->view_holder = view_holder_alloc();
    loader->loading = loading_alloc();
    view_holder_attach_to_gui(loader->view_holder, loader->gui);

    return loader;
}

static const FlipperInternalApplication*
    loader_find_application_by_name(const char* name) {
    const struct {
        const FlipperInternalApplication* list;
        const size_t count;
    } lists[] = {
        {FLIPPER_APPS, FLIPPER_APPS_COUNT},
        {FLIPPER_SETTINGS_APPS, FLIPPER_SETTINGS_APPS_COUNT},
        {FLIPPER_SYSTEM_APPS, FLIPPER_SYSTEM_APPS_COUNT},
        {FLIPPER_DEBUG_APPS, FLIPPER_DEBUG_APPS_COUNT},
    };

    for(size_t i = 0; i < COUNT_OF(lists); i++) {
        for(size_t j = 0; j < lists[i].count; j++) {
            if((strcmp(name, lists[i].list[j].name) == 0) ||
               (strcmp(name, lists[i].list[j].appid) == 0)) {
                return &lists[i].list[j];
            }
        }
    }

    // Check FLIPPER_ARCHIVE separately (not always in SYSTEM_APPS array)
    if((strcmp(name, FLIPPER_ARCHIVE.name) == 0) ||
       (strcmp(name, FLIPPER_ARCHIVE.appid) == 0)) {
        return &FLIPPER_ARCHIVE;
    }

    return NULL;
}

static LoaderStatus loader_start_internal_app(
    Loader* loader,
    const FlipperInternalApplication* app,
    const char* args,
    FuriString* error_message) {
    FURI_LOG_I(TAG, "Starting %s", app->name);

    furi_assert(loader->app.args == NULL);
    if(args && strlen(args) > 0) {
        loader->app.args = strdup(args);
    }

    loader->app.thread =
        furi_thread_alloc_ex(app->name, app->stack_size, app->app, loader->app.args);

    if(!loader->app.thread) {
        /* Out of memory: furi_thread_alloc_ex returns NULL instead of
         * aborting. Undo the args strdup and report the failure — continuing
         * would crash on the NULL thread and leave the loader permanently
         * "locked" with no app running. */
        free(loader->app.args);
        loader->app.args = NULL;
        if(error_message) {
            furi_string_set(error_message, "Out of memory: app thread");
        }
        FURI_LOG_E(TAG, "Failed to allocate thread for %s", app->name);
        diag_flash_log("OOM stack=%u heap=%u", (unsigned)app->stack_size, (unsigned)memmgr_get_free_heap());
        return LoaderStatusErrorInternal;
    }

    furi_thread_set_appid(loader->app.thread, app->appid);
    furi_thread_set_state_context(loader->app.thread, loader);
    furi_thread_set_state_callback(loader->app.thread, loader_thread_state_callback);

    diag_flash_log("THREAD ok heap=%u", (unsigned)memmgr_get_free_heap());
    furi_thread_start(loader->app.thread);
    return LoaderStatusOk;
}

static const char* loader_find_external_application_by_name(const char* app_name) {
    if(!app_name) return NULL;
    const struct {
        const FlipperExternalApplication* list;
        const size_t count;
    } lists[] = {
        {FLIPPER_EXTERNAL_APPS, FLIPPER_EXTERNAL_APPS_COUNT},
        {FLIPPER_INTERNAL_EXTERNAL_APPS, FLIPPER_INTERNAL_EXTERNAL_APPS_COUNT},
        {FLIPPER_EXTSETTINGS_APPS, FLIPPER_EXTSETTINGS_APPS_COUNT},
    };
    for(size_t i = 0; i < COUNT_OF(lists); i++) {
        for(size_t j = 0; j < lists[i].count; j++) {
            const char* path = lists[i].list[j].path;
            if(lists[i].list[j].name && strcmp(app_name, lists[i].list[j].name) == 0) {
                return path;
            }
            /* Callers that launch by appid (lock shortcut, archive history)
             * still get the unloaded FAP: /ext/apps/<appid>.fap. */
            if(path) {
                const char* base = strrchr(path, '/');
                base = base ? base + 1 : path;
                const size_t name_len = strlen(app_name);
                if(name_len && strncmp(base, app_name, name_len) == 0 &&
                   strcmp(base + name_len, ".fap") == 0) {
                    return path;
                }
            }
        }
    }
    return NULL;
}

static bool loader_is_external_fap_path(const char* name) {
    furi_check(name);

    const char* extension = strrchr(name, '.');
    return extension && (strcmp(extension, ".fap") == 0);
}

static const FlipperInternalApplication*
    loader_find_internal_application_for_fap_path(const char* path) {
    if(!path) return NULL;
    FuriString* app_name = furi_string_alloc();
    path_extract_filename_no_ext(path, app_name);
    const FlipperInternalApplication* app =
        loader_find_application_by_name(furi_string_get_cstr(app_name));
    furi_string_free(app_name);
    return app;
}

static const char* loader_fap_path_for_name(const char* name) {
    if(loader_is_external_fap_path(name)) return name;
    const char* path = loader_find_external_application_by_name(name);
    if(path && loader_is_external_fap_path(path)) return path;
    return NULL;
}

static LoaderStatus loader_start_external_fap(
    Loader* loader,
    const char* path,
    const char* args,
    FuriString* error_message) {
    LoaderStatus status = LoaderStatusErrorInternal;
    Storage* storage = furi_record_open(RECORD_STORAGE);
    FlipperApplication* app = NULL;

    do {
        if(!furi_hal_psram_available()) {
            status = LoaderStatusErrorInternal;
            if(error_message) {
                furi_string_set(
                    error_message,
                    "SD apps need PSRAM\non this board.");
            }
            FURI_LOG_E(TAG, "FAP %s refused: no PSRAM", path);
            break;
        }

        app = flipper_application_alloc(storage, firmware_api_interface);
        if(!app) {
            if(error_message) {
                furi_string_set(error_message, "Failed to allocate FAP loader");
            }
            FURI_LOG_E(TAG, "Failed to allocate FAP loader");
            break;
        }

        FURI_LOG_I(TAG, "Loading FAP %s", path);
        diag_flash_log(
            "FAP load %s psram=%u/%u",
            path,
            (unsigned)furi_hal_psram_free_size(),
            (unsigned)furi_hal_psram_largest());
        FlipperApplicationPreloadStatus preload_status =
            flipper_application_preload(app, path);
        if(preload_status != FlipperApplicationPreloadStatusSuccess) {
            if(error_message) {
                furi_string_printf(
                    error_message,
                    "FAP preload failed:\n%s",
                    flipper_application_preload_status_to_string(preload_status));
            }
            FURI_LOG_E(
                TAG,
                "Preload failed for %s: %s",
                path,
                flipper_application_preload_status_to_string(preload_status));
            if(preload_status == FlipperApplicationPreloadStatusNotEnoughMemory) {
                status = LoaderStatusErrorInternal;
            }
            break;
        }

        FlipperApplicationLoadStatus load_status =
            flipper_application_map_to_memory(app);
        if(load_status != FlipperApplicationLoadStatusSuccess) {
            if(error_message) {
                furi_string_printf(
                    error_message,
                    "FAP load failed:\n%s",
                    flipper_application_load_status_to_string(load_status));
            }
            FURI_LOG_E(
                TAG,
                "Load failed for %s: %s",
                path,
                flipper_application_load_status_to_string(load_status));
            break;
        }

        if(flipper_application_is_plugin(app)) {
            if(error_message) {
                furi_string_printf(error_message, "Plugin %s is not runnable", path);
            }
            break;
        }

        FuriThread* thread = flipper_application_alloc_thread(app, args);
        if(!thread) {
            if(error_message) {
                furi_string_set(error_message, "Out of memory: FAP thread");
            }
            FURI_LOG_E(TAG, "Failed to allocate FAP thread for %s", path);
            break;
        }

        FuriString* app_name = furi_string_alloc();
        path_extract_filename_no_ext(path, app_name);
        furi_thread_set_appid(thread, furi_string_get_cstr(app_name));
        furi_string_free(app_name);

        loader->app.fap = app;
        loader->app.thread = thread;
        loader->app.args = NULL;
        furi_thread_set_state_context(thread, loader);
        furi_thread_set_state_callback(thread, loader_thread_state_callback);
        furi_thread_start(thread);
        status = LoaderStatusOk;
    } while(false);

    if(status != LoaderStatusOk) {
        if(app) {
            flipper_application_free(app);
        }
        loader->app.fap = NULL;
        loader->app.thread = NULL;
    }

    furi_record_close(RECORD_STORAGE);
    return status;
}

static void loader_do_menu_show(Loader* loader) {
    if(!loader->loader_menu) {
        loader->loader_menu =
            loader_menu_alloc(loader_menu_closed_callback, loader, false);
    }
}

static void loader_do_menu_closed(Loader* loader) {
    if(loader->loader_menu) {
        loader_menu_free(loader->loader_menu);
        loader->loader_menu = NULL;
    }
}

static void loader_do_applications_show(Loader* loader) {
    if(!loader->loader_applications) {
        loader->loader_applications =
            loader_applications_alloc(loader_applications_closed_callback, loader);
    }
}

static void loader_do_applications_closed(Loader* loader) {
    if(loader->loader_applications) {
        loader_applications_free(loader->loader_applications);
        loader->loader_applications = NULL;
    }
}

static bool loader_do_is_locked(Loader* loader) {
    return loader->app.thread != NULL;
}

static LoaderMessageLoaderStatusResult loader_do_start_by_name(
    Loader* loader,
    const char* name,
    const char* args,
    FuriString* error_message) {
    LoaderMessageLoaderStatusResult status;
    status.value = LoaderStatusOk;

    esp_rom_printf("\r\n[LDR] start_by_name name='%s'\r\n", name ? name : "(null)");
    diag_flash_log("START name=%s heap=%u", name ? name : "(null)", (unsigned)memmgr_get_free_heap());

    if(name == NULL) return status;

    do {
        if(loader_do_is_locked(loader)) {
            /* TEMP diag: a rejected launch used to look identical to a real one
             * in the trace because START is logged before this check. */
            diag_flash_log(
                "LOCKED name=%s heap=%u", name, (unsigned)memmgr_get_free_heap());
            status.value = LoaderStatusErrorAppStarted;
            if(error_message) {
                furi_string_set(error_message, "Loader is locked");
            }
            FURI_LOG_E(TAG, "Loader is locked");
            break;
        }

        if(strcmp(name, LOADER_APPLICATIONS_NAME) == 0) {
            loader_do_applications_show(loader);
            break;
        }

        LoaderEvent event;
        event.type = LoaderEventTypeApplicationBeforeLoad;
        furi_pubsub_publish(loader->pubsub, &event);

        const FlipperInternalApplication* app =
            loader_find_application_by_name(name);
        if(!app && loader_is_external_fap_path(name)) {
            app = loader_find_internal_application_for_fap_path(name);
        }
        const char* fap_path = loader_fap_path_for_name(name);
        bool fap_exists = false;
        if(fap_path) {
            Storage* storage = furi_record_open(RECORD_STORAGE);
            fap_exists = storage_file_exists(storage, fap_path);
            furi_record_close(RECORD_STORAGE);
        }
        diag_flash_log(
            "FIND name=%s app=%p fap=%s exists=%d",
            name,
            (const void*)app,
            fap_path ? fap_path : "-",
            fap_exists ? 1 : 0);
        esp_rom_printf("[LDR] find_app('%s')=%p\r\n", name, (void*)app);

        /* Prefer an unloaded FAP on the T-Embed when it is present and PSRAM
         * can back its code/data. The built-in copy remains the fallback for
         * the Cardputer, a missing FAP or a full PSRAM pool. */
        if(fap_path && fap_exists) {
            if(furi_hal_psram_available()) {
                status.value =
                    loader_start_external_fap(loader, fap_path, args, error_message);
                diag_flash_log("FAP launch rc=%d", (int)status.value);
                if(status.value == LoaderStatusOk) break;
                FURI_LOG_W(
                    TAG,
                    "FAP launch failed for %s; falling back to built-in app",
                    fap_path);
            } else {
                diag_flash_log("FAP %s needs PSRAM", fap_path);
                FURI_LOG_I(TAG, "FAP %s needs PSRAM; using built-in app", fap_path);
            }
        }

        if(app) {
            esp_rom_printf("[LDR] found name='%s' appid='%s' stack=%u\r\n",
                app->name, app->appid, (unsigned)app->stack_size);
            diag_flash_log("HIT appid=%s stack=%u", app->appid, (unsigned)app->stack_size);
            status.value = loader_start_internal_app(loader, app, args, error_message);
            diag_flash_log("LAUNCH rc=%d", (int)status.value);
            break;
        }

        if(fap_path) {
            status.value = LoaderStatusErrorInternal;
            if(error_message) {
                if(!fap_exists) {
                    furi_string_printf(error_message, "App file not found:\n%s", fap_path);
                } else if(!furi_hal_psram_available()) {
                    furi_string_set(
                        error_message,
                        "SD apps need PSRAM\non this board.");
                }
            }
            FURI_LOG_E(
                TAG,
                "Refused SD app launch: %s (exists=%d psram=%d)",
                fap_path,
                fap_exists ? 1 : 0,
                furi_hal_psram_available() ? 1 : 0);
            break;
        }

        diag_flash_log("MISS name=%s", name);
        status.value = LoaderStatusErrorUnknownApp;
        if(error_message) {
            furi_string_printf(
                error_message, "Application \"%s\" not found", name);
        }
        FURI_LOG_E(TAG, "Application \"%s\" not found", name);
    } while(false);

    return status;
}

static bool loader_do_lock(Loader* loader) {
    if(loader->app.thread) {
        return false;
    }
    loader->app.thread = (FuriThread*)LOADER_MAGIC_THREAD_VALUE;
    return true;
}

static void loader_do_unlock(Loader* loader) {
    furi_check(loader->app.thread == (FuriThread*)LOADER_MAGIC_THREAD_VALUE);
    loader->app.thread = NULL;
}

/* Start an app on behalf of a menu, showing the reason when it cannot start. */
static void loader_do_start_detached(Loader* loader, const char* name, const char* args) {
    FuriString* error_message = furi_string_alloc();
    LoaderMessageLoaderStatusResult status =
        loader_do_start_by_name(loader, name, args, error_message);
    if(status.value != LoaderStatusOk) {
        FURI_LOG_E(TAG, "Detached start error: %s", furi_string_get_cstr(error_message));
        /* Menus launch through this path, and a failure here used to be silent:
         * the launcher reopened with no dialog and no reason, so a missing app
         * and an out-of-memory thread were indistinguishable from a dead key. */
        DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
        DialogMessage* dialog = dialog_message_alloc();
        dialog_message_set_header(dialog, "Cannot start app", 64, 0, AlignCenter, AlignTop);
        dialog_message_set_text(
            dialog, furi_string_get_cstr(error_message), 64, 28, AlignCenter, AlignTop);
        dialog_message_set_buttons(dialog, NULL, NULL, "Ok");
        dialog_message_show(dialogs, dialog);
        dialog_message_free(dialog);
        furi_record_close(RECORD_DIALOGS);
    }
    furi_string_free(error_message);
}

/* Start whatever a menu asked for while another app was still on screen. */
static void loader_do_start_pending(Loader* loader) {
    if(!loader->pending_name) return;

    char* name = loader->pending_name;
    char* args = loader->pending_args;
    loader->pending_name = NULL;
    loader->pending_args = NULL;

    loader_do_start_detached(loader, name, args);

    free(name);
    free(args);
}

static void loader_do_app_closed(Loader* loader) {
    furi_assert(loader->app.thread);

    furi_thread_join(loader->app.thread);
    diag_flash_log("RET rc=%li heap=%u", (long)furi_thread_get_return_code(loader->app.thread), (unsigned)memmgr_get_free_heap());
    FURI_LOG_I(
        TAG, "App returned: %li", furi_thread_get_return_code(loader->app.thread));

    if(loader->app.args) {
        free(loader->app.args);
        loader->app.args = NULL;
    }

    if(loader->app.fap) {
        flipper_application_free(loader->app.fap);
        loader->app.fap = NULL;
    } else {
        furi_thread_free(loader->app.thread);
    }
    loader->app.thread = NULL;

    FURI_LOG_I(
        TAG, "Application stopped. Free heap: %zu", memmgr_get_free_heap());

    LoaderEvent event;
    event.type = LoaderEventTypeApplicationStopped;
    furi_pubsub_publish(loader->pubsub, &event);

    // A menu may have asked for its child app while this one was still running.
    loader_do_start_pending(loader);

    // Emit queue empty since we don't have a deferred launch queue
    LoaderEvent empty_event;
    empty_event.type = LoaderEventTypeNoMoreAppsInQueue;
    furi_pubsub_publish(loader->pubsub, &empty_event);
}

// app

int32_t loader_srv(void* p) {
    UNUSED(p);
    Loader* loader = loader_alloc();
    furi_record_create(RECORD_LOADER, loader);

    FURI_LOG_I(TAG, "Loader service started");

    LoaderMessage message;
    while(true) {
        if(furi_message_queue_get(loader->queue, &message, FuriWaitForever) ==
           FuriStatusOk) {
            switch(message.type) {
            case LoaderMessageTypeStartByName: {
                /* An explicit request supersedes anything a menu parked. */
                if(loader->pending_name) {
                    free(loader->pending_name);
                    loader->pending_name = NULL;
                }
                if(loader->pending_args) {
                    free(loader->pending_args);
                    loader->pending_args = NULL;
                }
                LoaderMessageLoaderStatusResult status = loader_do_start_by_name(
                    loader,
                    message.start.name,
                    message.start.args,
                    message.start.error_message);
                *(message.status_value) = status;
                api_lock_unlock(message.api_lock);
                break;
            }
            case LoaderMessageTypeStartByNameDetachedWithGuiError: {
                if(loader_do_is_locked(loader)) {
                    /* A menu app launching its child hits its own lock: it is
                     * still on screen and stops as soon as this call returns.
                     * Park the request instead of showing "Loader is locked"
                     * and start it when that app has actually exited. */
                    if(loader->pending_name) free(loader->pending_name);
                    if(loader->pending_args) free(loader->pending_args);
                    loader->pending_name = (char*)message.start.name;
                    loader->pending_args = (char*)message.start.args;
                    break;
                }
                loader_do_start_detached(loader, message.start.name, message.start.args);
                if(message.start.name) free((void*)message.start.name);
                if(message.start.args) free((void*)message.start.args);
                break;
            }
            case LoaderMessageTypeShowMenu:
                loader_do_menu_show(loader);
                break;
            case LoaderMessageTypeRefreshMenu:
                if(loader->loader_menu) {
                    loader_menu_refresh(loader->loader_menu);
                }
                break;
            case LoaderMessageTypeMenuClosed:
                loader_do_menu_closed(loader);
                break;
            case LoaderMessageTypeApplicationsClosed:
                loader_do_applications_closed(loader);
                break;
            case LoaderMessageTypeIsLocked:
                message.bool_value->value = loader_do_is_locked(loader);
                api_lock_unlock(message.api_lock);
                break;
            case LoaderMessageTypeAppClosed:
                loader_do_app_closed(loader);
                break;
            case LoaderMessageTypeLock:
                message.bool_value->value = loader_do_lock(loader);
                api_lock_unlock(message.api_lock);
                break;
            case LoaderMessageTypeUnlock:
                loader_do_unlock(loader);
                break;
            }
        }
    }

    return 0;
}

void loader_on_system_start(void) {
}
