#include "python_builtin_scripts.h"

static const char python_script_hello[] =
    "# Built-in demo script.\n"
    "# It is copied to /ext/python on first run and can be deleted there.\n"
    "print(\"Hello, World!\")\n";

static const char python_script_test[] =
    "# Built-in test script.\n"
    "# It is copied to /ext/python on first run and can be deleted there.\n"
    "print(\"MicroPython test\")\n"
    "print(\"1 + 2 =\", 1 + 2)\n"
    "for i in range(3):\n"
    "    print(\"tick\", i)\n"
    "print(\"done\")\n";

static const PythonBuiltinScript python_builtin_script_table[] = {
    {"hello.py", python_script_hello},
    {"test.py", python_script_test},
};

const PythonBuiltinScript* python_builtin_scripts(size_t* count) {
    if(count) *count = sizeof(python_builtin_script_table) / sizeof(python_builtin_script_table[0]);
    return python_builtin_script_table;
}
