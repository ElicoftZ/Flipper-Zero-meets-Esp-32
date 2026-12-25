#include "python_app.h"
#include "python_builtin_scripts.h"
#include "python_ui.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_memory.h>
#include <dialogs/dialogs.h>
#include <btshim/btshim.h>
#include "wlan_app/wlan_hal.h"

#include <storage/storage.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "PythonApp"

/* Measured footprint on the no-PSRAM Cardputer (no BLE stack running):
 *   app open: PythonApp ~1.7 KB + PythonUi ~1.7 KB + 8-row DMA stripe 3.8 KB
 *             + runtime struct ~1.8 KB + queue/pubsub ~0.5 KB ~= 9.5 KB
 *   script run (minimum viable): worker stack 12 KB + thread/TCB ~1 KB,
 *             source file >= 0.5 KB, 12 KB smallest MicroPython heap ~= 27 KB
 * Total ~= 36.5 KB; 40 KB free leaves ~3.5 KB headroom for allocator
 * metadata/fragmentation. A 16 KB largest block covers the 12 KB worker stack
 * or MicroPython heap with margin; the runtime adapts the heap down to 12 KB
 * if that is all that fits. Stop WiFi and BLE first so their RAM is in the
 * pool the gate reads. */
#define PYTHON_APP_MIN_FREE_INTERNAL    (40 * 1024)
#define PYTHON_APP_MIN_LARGEST_INTERNAL (16 * 1024)
/* T-Embed (PSRAM): the app object, script source and MicroPython GC heap live
 * in PSRAM and the worker stack is PSRAM-first; internal RAM only holds the UI
 * stripe, runtime struct and small TCBs. */
#define PYTHON_APP_PSRAM_MIN_FREE_INTERNAL (12 * 1024)
#define PYTHON_APP_PSRAM_MIN_LARGEST_INTERNAL (6 * 1024)

static void python_app_input_callback(const void* value, void* context) {
    PythonApp* app = context;
    if(!app || !value) return;
    furi_message_queue_put(app->events, value, 0);
}

static void python_app_suspend_radios(void) {
    if(wlan_hal_is_started()) {
        wlan_hal_disconnect();
        wlan_hal_stop();
        wlan_hal_worker_release();
    }

    /* wlan_hal_stop() restores the BT stack asynchronously when WiFi had
     * taken the radio over. Let that request land before suspending, or the
     * stack would come back up behind Python app. */
    for(int i = 0; i < 200 && bt_start_async_pending(); i++) {
        furi_delay_ms(10);
    }

    bt_suspend_for_heavy_app();
}

static bool python_app_have_ram(FuriHalMemoryFootprintResult* result) {
    const FuriHalMemoryFootprint footprint = {
        .name = "python-app",
        .sram_bytes = furi_hal_internal_budget(
            PYTHON_APP_MIN_FREE_INTERNAL, PYTHON_APP_PSRAM_MIN_FREE_INTERNAL),
        .sram_largest = furi_hal_internal_budget(
            PYTHON_APP_MIN_LARGEST_INTERNAL, PYTHON_APP_PSRAM_MIN_LARGEST_INTERNAL),
    };
    return furi_hal_memory_footprint_check(&footprint, result);
}

static void python_app_show_low_ram(const FuriHalMemoryFootprintResult* result) {
    char text[128];
    if(result) {
        furi_hal_memory_footprint_format_refusal(result, text, sizeof(text));
    } else {
        snprintf(
            text,
            sizeof(text),
            "Not enough free RAM to\nstart MicroPython.\nClose apps and retry.");
    }
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogMessage* message = dialog_message_alloc();
    dialog_message_set_header(message, "Python Unavailable", 64, 8, AlignCenter, AlignTop);
    dialog_message_set_text(message, text, 64, 34, AlignCenter, AlignCenter);
    dialog_message_set_buttons(message, NULL, NULL, "OK");
    dialog_message_show(dialogs, message);
    dialog_message_free(message);
    furi_record_close(RECORD_DIALOGS);
}

static bool python_app_ends_with_py(const char* name) {
    const size_t length = strlen(name);
    if(length < 4) return false;
    const char* tail = name + length - 3;
    return tail[0] == '.' &&
           (tail[1] == 'p' || tail[1] == 'P') &&
           (tail[2] == 'y' || tail[2] == 'Y');
}

#define PYTHON_APP_SEED_MARKER PYTHON_APP_DIR "/.examples_v1"

static bool python_app_write_text_file(Storage* storage, const char* path, const char* text) {
    File* file = storage_file_alloc(storage);
    if(!file) return false;
    bool ok = false;
    if(storage_file_open(file, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        const size_t len = strlen(text);
        ok = storage_file_write(file, text, len) == len;
        if(ok) ok = storage_file_sync(file);
        if(!storage_file_close(file)) ok = false;
    }
    storage_file_free(file);
    return ok;
}

/* Seed the built-in examples once onto a writable card. The hidden marker
 * keeps subsequent boots from recreating files the user deleted. */
static bool python_app_seed_examples(Storage* storage) {
    if(storage_file_exists(storage, PYTHON_APP_SEED_MARKER)) return true;

    size_t count = 0;
    const PythonBuiltinScript* scripts = python_builtin_scripts(&count);
    for(size_t i = 0; i < count; i++) {
        char path[PYTHON_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", PYTHON_APP_DIR, scripts[i].name);
        if(storage_file_exists(storage, path)) continue;
        if(!python_app_write_text_file(storage, path, scripts[i].source)) {
            FURI_LOG_W(TAG, "cannot seed %s", path);
            return false;
        }
    }
    if(!python_app_write_text_file(storage, PYTHON_APP_SEED_MARKER, "1\n")) {
        FURI_LOG_W(TAG, "cannot write marker %s", PYTHON_APP_SEED_MARKER);
        return false;
    }
    return true;
}

static void python_app_use_builtin_files(PythonApp* app) {
    size_t count = 0;
    const PythonBuiltinScript* scripts = python_builtin_scripts(&count);
    app->file_count = 0;
    for(size_t i = 0; i < count && app->file_count < PYTHON_APP_MAX_FILES; i++) {
        snprintf(
            app->files[app->file_count],
            PYTHON_APP_NAME_MAX,
            "%s",
            scripts[i].name);
        app->file_count++;
    }
    app->builtin_count = app->file_count;
    FURI_LOG_I(TAG, "using %u built-in scripts", (unsigned)app->builtin_count);
}

void python_app_refresh_files(PythonApp* app) {
    if(!app) return;
    app->file_count = 0;
    app->builtin_count = 0;
    app->selected = 0;
    app->scroll = 0;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, PYTHON_APP_DIR);

    File* dir = storage_file_alloc(storage);
    bool have_dir = dir && storage_dir_open(dir, PYTHON_APP_DIR);
    bool examples_ready = false;
    if(have_dir) {
        storage_dir_close(dir);
        examples_ready = python_app_seed_examples(storage);
        have_dir = storage_dir_open(dir, PYTHON_APP_DIR);
    }

    if(have_dir) {
        char name[PYTHON_APP_NAME_MAX];
        FileInfo info;
        while(app->file_count < PYTHON_APP_MAX_FILES &&
              storage_dir_read(dir, &info, name, sizeof(name))) {
            if(info.flags & FSF_DIRECTORY) continue;
            if(name[0] == '.') continue;
            if(!python_app_ends_with_py(name)) continue;
            snprintf(
                app->files[app->file_count],
                PYTHON_APP_NAME_MAX,
                "%s",
                name);
            app->file_count++;
        }
        storage_dir_close(dir);
    } else {
        FURI_LOG_W(TAG, "cannot open %s", PYTHON_APP_DIR);
    }
    if(dir) storage_file_free(dir);
    furi_record_close(RECORD_STORAGE);

    if(!have_dir || (!examples_ready && app->file_count == 0)) {
        python_app_use_builtin_files(app);
    } else {
        FURI_LOG_I(TAG, "found %u .py files in %s", (unsigned)app->file_count, PYTHON_APP_DIR);
    }
}

void python_app_run_selected(PythonApp* app) {
    if(!app || app->file_count == 0) return;
    if(app->selected >= app->file_count) app->selected = 0;

    if(!app->runtime) app->runtime = python_runtime_alloc();

    bool started = false;
    if(app->selected < app->builtin_count) {
        size_t count = 0;
        const PythonBuiltinScript* scripts = python_builtin_scripts(&count);
        if(app->selected < count) {
            started = python_runtime_start_source(
                app->runtime, app->files[app->selected], scripts[app->selected].source);
        }
    } else {
        char path[PYTHON_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", PYTHON_APP_DIR, app->files[app->selected]);
        started = python_runtime_start(app->runtime, path);
    }

    app->output_scroll = 0;
    app->screen = PythonScreenRun;
    app->last_state = PythonRunRunning;
    if(!app->runtime || !started) {
        app->last_state = PythonRunError;
    }
    app->dirty = true;
}

int32_t python_app(void* p) {
    UNUSED(p);

    /* Stop BLE/WiFi first so their RAM is in the freed pool the gate reads,
     * and nothing of either stack runs while the script worker is up. */
    python_app_suspend_radios();

    FuriHalMemoryFootprintResult ram_result;
    if(!python_app_have_ram(&ram_result)) {
        FURI_LOG_W(
            TAG,
            "launch refused by memory gate: %s",
            furi_hal_memory_footprint_status_text(ram_result.status));
        python_app_show_low_ram(&ram_result);
        bt_resume_after_heavy_app();
        return 0;
    }

    bool app_psram = false;
    PythonApp* app =
        furi_hal_psram_calloc_gate(1, sizeof(PythonApp), 1, &app_psram, NULL, NULL);
    if(!app) {
        FURI_LOG_W(TAG, "PythonApp alloc (%u B) failed", (unsigned)sizeof(PythonApp));
        python_app_show_low_ram(&ram_result);
        bt_resume_after_heavy_app();
        return 0;
    }

    bool ready = false;
    do {
        app->gui = furi_record_open(RECORD_GUI);
        app->events = furi_message_queue_alloc(PYTHON_APP_QUEUE, sizeof(InputEvent));
        if(!app->events) break;
        app->input = furi_record_open(RECORD_INPUT_EVENTS);
        app->input_sub = furi_pubsub_subscribe(app->input, python_app_input_callback, app);
        app->runtime = python_runtime_alloc();
        if(!app->runtime) break;
        app->screen = PythonScreenList;
        app->last_state = PythonRunIdle;

        python_app_refresh_files(app);
        if(!python_ui_alloc(app)) break;
        ready = true;
    } while(false);

    if(!ready) {
        if(app->runtime) {
            python_runtime_free(app->runtime);
            app->runtime = NULL;
        }
        python_ui_free(app);
        if(app->input_sub) furi_pubsub_unsubscribe(app->input, app->input_sub);
        if(app->events) furi_message_queue_free(app->events);
        if(app->input) furi_record_close(RECORD_INPUT_EVENTS);
        if(app->gui) furi_record_close(RECORD_GUI);
        furi_hal_psram_free(app);
        python_app_show_low_ram(&ram_result);
        bt_resume_after_heavy_app();
        return 0;
    }

    python_ui_draw(app);

    uint32_t last_anim = furi_get_tick();
    bool running = true;

    while(running && !app->quit) {
        InputEvent event;
        if(furi_message_queue_get(
               app->events, &event, furi_ms_to_ticks(PYTHON_APP_LOOP_MS)) == FuriStatusOk) {
            do {
                if(!python_ui_input(app, &event)) {
                    running = false;
                    break;
                }
            } while(furi_message_queue_get(app->events, &event, 0) == FuriStatusOk);
        }
        if(!running || app->quit) break;

        if(app->runtime) {
            const PythonRunState state = python_runtime_state(app->runtime);
            if(state != app->last_state) {
                app->last_state = state;
                app->dirty = true;
            }
            if(state == PythonRunRunning) {
                const uint32_t now = furi_get_tick();
                if(now - last_anim >= furi_ms_to_ticks(100)) {
                    last_anim = now;
                    app->anim_frame++;
                    app->dirty = true;
                }
            }
        }

        if(app->dirty) {
            app->dirty = false;
            python_ui_draw(app);
        }
    }

    if(app->runtime) {
        python_runtime_free(app->runtime);
        app->runtime = NULL;
    }
    python_ui_free(app);

    furi_pubsub_unsubscribe(app->input, app->input_sub);
    furi_message_queue_free(app->events);
    furi_record_close(RECORD_INPUT_EVENTS);
    furi_record_close(RECORD_GUI);
    furi_hal_psram_free(app);

    bt_resume_after_heavy_app();
    return 0;
}
