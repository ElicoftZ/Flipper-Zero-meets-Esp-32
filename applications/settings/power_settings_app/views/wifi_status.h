#pragma once

#include <gui/view.h>

typedef struct WifiStatus WifiStatus;

WifiStatus* wifi_status_alloc(void);

void wifi_status_free(WifiStatus* wifi_status);

View* wifi_status_get_view(WifiStatus* wifi_status);

void wifi_status_reset(WifiStatus* wifi_status);

void wifi_status_update(WifiStatus* wifi_status);
