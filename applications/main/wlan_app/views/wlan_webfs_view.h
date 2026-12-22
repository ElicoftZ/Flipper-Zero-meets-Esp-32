#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    char ssid[16];
    char url[24];
    char status[24];
    char error[32];
    uint8_t percent;
    uint8_t clients;
    bool running;
    bool ap;
    bool progress_visible;
} WlanWebFsViewModel;

View* wlan_webfs_view_alloc(void);
void wlan_webfs_view_free(View* view);

void wlan_webfs_view_update(
    View* view,
    const char* ssid,
    const char* url,
    const char* status,
    const char* error,
    uint8_t percent,
    uint8_t clients,
    bool running,
    bool ap,
    bool progress_visible);
