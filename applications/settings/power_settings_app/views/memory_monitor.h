#pragma once

#include <gui/view.h>

typedef struct MemoryMonitor MemoryMonitor;

MemoryMonitor* memory_monitor_alloc(void);

void memory_monitor_free(MemoryMonitor* monitor);

View* memory_monitor_get_view(MemoryMonitor* monitor);

void memory_monitor_reset(MemoryMonitor* monitor);

void memory_monitor_update(MemoryMonitor* monitor);
