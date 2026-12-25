#include "python_runtime.h"

#include <furi.h>
#include <furi_hal_memory.h>
#include <storage/storage.h>


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if __has_include("port/micropython_embed.h")
#include "port/micropython_embed.h"
#include "py/compile.h"
#include "py/gc.h"
#include "py/lexer.h"
#include "py/mphal.h"
#include "py/nlr.h"
#include "py/obj.h"
#include "py/runtime.h"
#define PYTHON_HAVE_MICROPYTHON 1
#else
#define PYTHON_HAVE_MICROPYTHON 0
#endif

#define TAG "PythonApp"

struct PythonRuntime {
    FuriThread* thread;
    FuriMutex* lock;

    volatile PythonRunState state;
    volatile bool stop_requested;
    volatile uint32_t heartbeat;

    char path[PYTHON_PATH_MAX];
    /* Non-NULL when running an embedded script; points at static storage. */
    const char* source;
    char output[PYTHON_OUTPUT_SIZE];
    size_t output_head;
    size_t output_count;
};

static void python_runtime_output_push_locked(PythonRuntime* runtime, char ch) {
    if(runtime->output_count < PYTHON_OUTPUT_SIZE) {
        const size_t slot = (runtime->output_head + runtime->output_count) % PYTHON_OUTPUT_SIZE;
        runtime->output[slot] = ch;
        runtime->output_count++;
    } else {
        runtime->output[runtime->output_head] = ch;
        runtime->output_head = (runtime->output_head + 1) % PYTHON_OUTPUT_SIZE;
    }
}

void python_runtime_output_push(PythonRuntime* runtime, const char* str, size_t len) {
    if(!runtime || !str || len == 0) return;
    furi_mutex_acquire(runtime->lock, FuriWaitForever);
    for(size_t i = 0; i < len; i++) {
        python_runtime_output_push_locked(runtime, str[i]);
    }
    runtime->heartbeat = furi_get_tick();
    furi_mutex_release(runtime->lock);
}

#if PYTHON_HAVE_MICROPYTHON
/* MicroPython's embed port ships a printf-based mphalport.c. We compile that
 * file out (see components/micropython_embed/CMakeLists.txt) and provide the
 * HAL here so every print() lands in the colour console instead of UART0.
 * Only one Python app runs at a time, so one active pointer is enough. */
static PythonRuntime* s_output_runtime = NULL;

mp_uint_t mp_hal_stdout_tx_strn(const char* str, size_t len) {
    if(s_output_runtime) python_runtime_output_push(s_output_runtime, str, len);
    return (mp_uint_t)len;
}

void mp_hal_stdout_tx_strn_cooked(const char* str, size_t len) {
    if(s_output_runtime) python_runtime_output_push(s_output_runtime, str, len);
}

int mp_hal_stdin_rx_chr(void) {
    return 0;
}

uintptr_t mp_hal_stdio_poll(uintptr_t poll_flags) {
    (void)poll_flags;
    return 0;
}

static bool python_exec_source(PythonRuntime* runtime, const char* src, size_t src_len) {
    nlr_buf_t nlr;
    if(nlr_push(&nlr) == 0) {
        mp_lexer_t* lex = mp_lexer_new_from_str_len(MP_QSTR__lt_stdin_gt_, src, src_len, 0);
        qstr source_name = lex->source_name;
        mp_parse_tree_t parse_tree = mp_parse(lex, MP_PARSE_FILE_INPUT);
        mp_obj_t module_fun = mp_compile(&parse_tree, source_name, true);
        mp_call_function_0(module_fun);
        nlr_pop();
        return true;
    }

    mp_obj_print_exception(&mp_plat_print, (mp_obj_t)nlr.ret_val);
    (void)runtime;
    return false;
}
#endif

static bool python_read_file(const char* path, char** out_src, size_t* out_size, char* err, size_t err_size) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool ok = false;
    bool opened = false;
    char* src = NULL;

    do {
        if(!storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
            snprintf(err, err_size, "cannot open %.64s", path);
            break;
        }
        opened = true;

        const uint64_t size = storage_file_size(file);
        if(size == 0 || size > PYTHON_SCRIPT_MAX) {
            snprintf(err, err_size, "script must be 1..%u bytes", (unsigned)PYTHON_SCRIPT_MAX);
            break;
        }

        bool src_psram = false;
        src = furi_hal_psram_alloc_prefer((size_t)size + 1, &src_psram);
        if(!src) {
            snprintf(err, err_size, "not enough RAM for script");
            break;
        }

        size_t total = 0;
        while(total < (size_t)size) {
            size_t want = (size_t)size - total;
            if(want > 0xF000) want = 0xF000;
            const uint16_t got = storage_file_read(file, src + total, (uint16_t)want);
            if(got == 0) break;
            total += got;
        }
        if(total != (size_t)size) {
            snprintf(err, err_size, "short read (%u/%u)", (unsigned)total, (unsigned)size);
            furi_hal_psram_free(src);
            src = NULL;
            break;
        }
        src[total] = '\0';
        *out_src = src;
        *out_size = total;
        ok = true;
    } while(false);

    if(opened) storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static int32_t python_worker(void* context) {
    PythonRuntime* runtime = context;
    runtime->heartbeat = furi_get_tick();

#if PYTHON_HAVE_MICROPYTHON
    char error[80] = {0};
    char* file_src = NULL;
    size_t src_size = 0;
    const char* src = runtime->source;

    if(src) {
        src_size = strlen(src);
    } else if(python_read_file(runtime->path, &file_src, &src_size, error, sizeof(error))) {
        src = file_src;
    } else {
        python_runtime_output_push(runtime, error, strlen(error));
        python_runtime_output_push(runtime, "\n", 1);
        runtime->state = PythonRunError;
        runtime->heartbeat = furi_get_tick();
        return 0;
    }

    /* MicroPython needs one contiguous GC heap, and on this no-PSRAM board the
     * largest free block is often well under the preferred 48 KB once the
     * worker stack and source buffer are live. Step down through fixed sizes
     * rather than failing outright; a smaller heap still runs small scripts
     * and MemoryError is reported through the normal script exception path. */
    const bool use_psram = furi_hal_psram_available();
    static const size_t heap_candidates_psram[] = {
        128 * 1024,
        96 * 1024,
        64 * 1024,
        48 * 1024,
        32 * 1024,
        24 * 1024,
    };
    static const size_t heap_candidates_internal[] = {
        48 * 1024,
        40 * 1024,
        32 * 1024,
        24 * 1024,
        16 * 1024,
        12 * 1024,
    };
    const size_t* heap_candidates =
        use_psram ? heap_candidates_psram : heap_candidates_internal;
    const size_t heap_candidates_count =
        use_psram ? sizeof(heap_candidates_psram) / sizeof(heap_candidates_psram[0]) :
                    sizeof(heap_candidates_internal) / sizeof(heap_candidates_internal[0]);
    void* heap = NULL;
    size_t heap_size = 0;
    bool heap_in_psram = false;
    for(size_t i = 0; i < heap_candidates_count; i++) {
        bool used_psram = false;
        FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
        heap = furi_hal_psram_alloc_gate(
            heap_candidates[i],
            heap_candidates[i],
            &used_psram,
            NULL,
            &psram_status);
        if(heap) {
            heap_size = heap_candidates[i];
            heap_in_psram = used_psram;
            break;
        }
    }
    if(!heap) {
        furi_hal_psram_free(file_src);
        char msg[160];
        snprintf(
            msg,
            sizeof(msg),
            "not enough contiguous RAM for MicroPython\n"
            "need %u KB heap, largest free block %u KB (SRAM) / %u KB (PSRAM)\n",
            (unsigned)(PYTHON_HEAP_MIN / 1024),
            (unsigned)(furi_hal_memory_sram_largest() / 1024),
            (unsigned)(furi_hal_psram_largest() / 1024));
        python_runtime_output_push(runtime, msg, strlen(msg));
        runtime->state = PythonRunError;
        runtime->heartbeat = furi_get_tick();
        return 0;
    }

    FURI_LOG_I(
        TAG,
        "MicroPython heap %u KB in %s (free SRAM %u KB, PSRAM %u KB)",
        (unsigned)(heap_size / 1024),
        heap_in_psram ? "PSRAM" : "internal",
        (unsigned)(furi_hal_memory_sram_free() / 1024),
        (unsigned)(furi_hal_psram_free_size() / 1024));

    volatile uint32_t stack_marker = 0;
    mp_embed_init(heap, heap_size, (void*)&stack_marker);
    s_output_runtime = runtime;

    const bool ok = python_exec_source(runtime, src, src_size);

    s_output_runtime = NULL;
    mp_embed_deinit();
    furi_hal_psram_free(file_src);
    furi_hal_psram_free(heap);

    if(runtime->stop_requested) {
        runtime->state = PythonRunStopped;
    } else {
        runtime->state = ok ? PythonRunDone : PythonRunError;
    }
#else
    const char* msg =
        "MicroPython core not built.\nRun tools/micropython_embed.sh once,\nthen rebuild.\n";
    python_runtime_output_push(runtime, msg, strlen(msg));
    runtime->state = PythonRunError;
#endif

    runtime->heartbeat = furi_get_tick();
    return 0;
}

PythonRuntime* python_runtime_alloc(void) {
    bool used_psram = false;
    FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
    PythonRuntime* runtime = furi_hal_psram_calloc_gate(
        1, sizeof(PythonRuntime), 1, &used_psram, NULL, &psram_status);
    if(!runtime) return NULL;
    runtime->lock = furi_mutex_alloc(FuriMutexTypeNormal);
    if(!runtime->lock) {
        furi_hal_psram_free(runtime);
        return NULL;
    }
    runtime->state = PythonRunIdle;
    return runtime;
}

void python_runtime_reset(PythonRuntime* runtime) {
    if(!runtime) return;
    if(runtime->thread) {
        furi_thread_join(runtime->thread);
        furi_thread_free(runtime->thread);
        runtime->thread = NULL;
    }
    runtime->stop_requested = false;
    runtime->source = NULL;
    runtime->output_head = 0;
    runtime->output_count = 0;
    runtime->heartbeat = furi_get_tick();
    runtime->state = PythonRunIdle;
}

void python_runtime_free(PythonRuntime* runtime) {
    if(!runtime) return;
    python_runtime_reset(runtime);
    if(runtime->lock) {
        furi_mutex_free(runtime->lock);
        runtime->lock = NULL;
    }
    furi_hal_psram_free(runtime);
}

static bool python_runtime_launch(
    PythonRuntime* runtime,
    const char* path,
    const char* source) {
    if(!runtime) return false;
    python_runtime_reset(runtime);

    if(path) {
        snprintf(runtime->path, sizeof(runtime->path), "%s", path);
    } else {
        runtime->path[0] = '\0';
    }
    runtime->source = source;

    /* Prefer PSRAM for the script worker stack on PSRAM boards so the 12 KB
     * does not come out of the internal pool WiFi/BLE need; falls back to
     * internal on the no-PSRAM Cardputer. Scripts use SD storage (SPI), not
     * internal NVS/flash writes, so a PSRAM stack is safe here. */
    runtime->thread =
        furi_thread_alloc_ex_psram("PythonWorker", 12 * 1024, python_worker, runtime);
    if(!runtime->thread) {
        runtime->source = NULL;
        runtime->state = PythonRunError;
        static const char msg[] = "Not enough RAM for script worker\n";
        python_runtime_output_push(runtime, msg, sizeof(msg) - 1);
        return false;
    }

    runtime->state = PythonRunRunning;
    furi_thread_start(runtime->thread);
    return true;
}

bool python_runtime_start(PythonRuntime* runtime, const char* path) {
    if(!path) return false;
    return python_runtime_launch(runtime, path, NULL);
}

bool python_runtime_start_source(PythonRuntime* runtime, const char* name, const char* source) {
    if(!source) return false;
    return python_runtime_launch(runtime, name, source);
}

void python_runtime_stop(PythonRuntime* runtime) {
    if(!runtime) return;
    runtime->stop_requested = true;
#if PYTHON_HAVE_MICROPYTHON
    if(runtime->state == PythonRunRunning) {
        mp_sched_keyboard_interrupt();
    }
#endif
}

PythonRunState python_runtime_state(const PythonRuntime* runtime) {
    if(!runtime) return PythonRunIdle;
    return runtime->state;
}

uint32_t python_runtime_heartbeat(const PythonRuntime* runtime) {
    if(!runtime) return 0;
    return runtime->heartbeat;
}

size_t python_runtime_output(const PythonRuntime* runtime, char* out, size_t out_size) {
    if(!runtime || !out || out_size == 0) return 0;
    PythonRuntime* rt = (PythonRuntime*)runtime;

    furi_mutex_acquire(rt->lock, FuriWaitForever);
    size_t count = rt->output_count;
    if(count > out_size) count = out_size;
    /* If the caller asked for less than the whole ring, give the newest bytes. */
    const size_t skip = rt->output_count - count;
    for(size_t i = 0; i < count; i++) {
        const size_t slot = (rt->output_head + skip + i) % PYTHON_OUTPUT_SIZE;
        out[i] = rt->output[slot];
    }
    furi_mutex_release(rt->lock);
    return count;
}
