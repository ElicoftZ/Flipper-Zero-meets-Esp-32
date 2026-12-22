#pragma once

#include <stddef.h>

typedef struct {
    const char* name;
    const char* source;
} PythonBuiltinScript;

/* Built-in demo/test scripts compiled into the Python app. They are seeded
 * into /ext/python once on a writable SD card so the user can delete them;
 * when no SD card is present the app lists and runs them from firmware. */
const PythonBuiltinScript* python_builtin_scripts(size_t* count);
