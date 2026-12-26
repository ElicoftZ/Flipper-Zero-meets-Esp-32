#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Debounced low-SRAM warning state machine. Kept pure (no allocations, no
 * side effects) so the background monitor's timing and hysteresis can be
 * tested on the host. */
typedef struct {
    bool warning_active;
    bool low_pending;
    bool recover_pending;
    uint32_t low_since_tick;
    uint32_t recover_since_tick;
} PowerSramMonitor;

typedef struct {
    bool low;
    bool warning_activated;
    bool warning_cleared;
    size_t free_sram;
} PowerSramMonitorResult;

static inline void power_sram_monitor_reset(PowerSramMonitor* monitor) {
    *monitor = (PowerSramMonitor){0};
}

static inline void power_sram_monitor_check(
    PowerSramMonitor* monitor,
    uint32_t now_tick,
    uint32_t hold_ticks,
    size_t free_sram,
    size_t dma_reserve,
    size_t sram_floor,
    PowerSramMonitorResult* result) {
    result->low = free_sram < dma_reserve || free_sram < sram_floor;
    result->warning_activated = false;
    result->warning_cleared = false;
    result->free_sram = free_sram;

    if(result->low) {
        monitor->recover_pending = false;
        monitor->recover_since_tick = 0;
        if(!monitor->warning_active) {
            if(!monitor->low_pending) {
                monitor->low_pending = true;
                monitor->low_since_tick = now_tick;
            } else if((uint32_t)(now_tick - monitor->low_since_tick) >= hold_ticks) {
                monitor->low_pending = false;
                monitor->low_since_tick = 0;
                monitor->warning_active = true;
                result->warning_activated = true;
            }
        }
    } else {
        monitor->low_pending = false;
        monitor->low_since_tick = 0;
        if(monitor->warning_active) {
            if(!monitor->recover_pending) {
                monitor->recover_pending = true;
                monitor->recover_since_tick = now_tick;
            } else if((uint32_t)(now_tick - monitor->recover_since_tick) >= hold_ticks) {
                monitor->recover_pending = false;
                monitor->recover_since_tick = 0;
                monitor->warning_active = false;
                result->warning_cleared = true;
            }
        }
    }
}
