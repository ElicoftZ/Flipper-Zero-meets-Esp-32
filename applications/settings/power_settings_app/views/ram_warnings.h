#pragma once

#include <gui/view.h>
#include <power/power_service/power_sram_monitor.h>

typedef struct RamWarnings RamWarnings;

RamWarnings* ram_warnings_alloc(void);

void ram_warnings_free(RamWarnings* ram_warnings);

View* ram_warnings_get_view(RamWarnings* ram_warnings);

void ram_warnings_reset(RamWarnings* ram_warnings);

void ram_warnings_update(
    RamWarnings* ram_warnings,
    const PowerSramWarningHistory* history);
