/* MicroPython embed-port configuration for the Python app.
 *
 * The generated sources in this directory come from tools/micropython_embed.sh;
 * this header is the project's configuration and is not overwritten. */

#include <port/mpconfigport_common.h>

/* Identity strings required by py/mpconfig.h for the banner and sys.platform. */
#define MICROPY_HW_BOARD_NAME             "M5Stack Cardputer ADV"
#define MICROPY_HW_MCU_NAME               "ESP32-S3"
#define MICROPY_PY_SYS_PLATFORM           "esp32"

/* Minimal core: the language, compiler and GC. Hardware modules are left out
 * because the app only runs plain .py files. */
#define MICROPY_CONFIG_ROM_LEVEL          (MICROPY_CONFIG_ROM_LEVEL_MINIMUM)

#define MICROPY_ENABLE_COMPILER           (1)
#define MICROPY_ENABLE_GC                 (1)
/* Xtensa is not one of the hand-written GC register helpers; use setjmp. */
#define MICROPY_GCREGS_SETJMP              (1)
/* Xtensa inline-asm NLR emits a range-limited `j` that the ESP-IDF layout
 * cannot satisfy; the portable setjmp/longjmp implementation is equivalent. */
#define MICROPY_NLR_SETJMP                 (1)
#define MICROPY_ENABLE_SOURCE_LINE        (1)
#define MICROPY_ENABLE_SCHEDULER          (1)
/* Allows python_runtime_stop() to raise KeyboardInterrupt in the worker. */
#define MICROPY_KBD_EXCEPTION             (1)
#define MICROPY_PY_GC                     (1)
#define MICROPY_PY_SYS                    (1)
#define MICROPY_PY_MATH                   (1)
#define MICROPY_FLOAT_IMPL                (MICROPY_FLOAT_IMPL_FLOAT)

/* No threads, radios, filesystem, stdin or persistent .mpy loader. */
#define MICROPY_PY_THREAD                 (0)
#define MICROPY_PY_THREAD_GIL             (0)
#define MICROPY_PY_TIME                   (0)
#define MICROPY_PY_OS                     (0)
#define MICROPY_PY_IO                     (0)
#define MICROPY_PY_NETWORK                (0)
#define MICROPY_PY_BLUETOOTH              (0)
#define MICROPY_PY_ESPNOW                 (0)
#define MICROPY_PY_ASYNCIO                (0)
#define MICROPY_PY_JSON                   (0)
#define MICROPY_PY_VFS                    (0)
#define MICROPY_PY_BUILTINS_INPUT         (0)
#define MICROPY_PY_BUILTINS_EXECFILE      (0)
#define MICROPY_PY_BUILTINS_HELP          (0)
#define MICROPY_PERSISTENT_CODE_LOAD      (0)
#define MICROPY_PY_BUILTINS_STR_UNICODE   (1)
