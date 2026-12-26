#pragma once

#include <gui/view.h>

typedef struct RadioStatus RadioStatus;

RadioStatus* radio_status_alloc(void);

void radio_status_free(RadioStatus* radio_status);

View* radio_status_get_view(RadioStatus* radio_status);

void radio_status_reset(RadioStatus* radio_status);

void radio_status_update(RadioStatus* radio_status);
