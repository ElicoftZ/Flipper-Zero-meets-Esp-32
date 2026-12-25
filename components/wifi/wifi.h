#pragma once

#include <stdbool.h>
#include "wifi_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RECORD_WIFI "wifi"

typedef struct Wifi Wifi;

/** Remember the last successful SSID/open flag for app pickers. WiFi itself
 *  is app-local now: this does not start/stop the radio or change Bluetooth. */
void wifi_mark_connected(Wifi* wifi, const char* ssid);

#ifdef __cplusplus
}
#endif
