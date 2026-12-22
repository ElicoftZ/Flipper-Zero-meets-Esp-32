#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * Live Smart Deauth screen model.
 * Ported from Sor3nt v2.0.0's Smart Deauth (GPL-3.0) and extended with the
 * selected AP/clients, reason code and burst/continuous timing.
 */

typedef struct {
    char ssid[33];
    uint8_t channel;
    uint8_t mode;
    uint8_t timing;
    uint8_t reason_code;
    uint8_t clients;
    uint32_t frames;
    uint8_t status;
    bool running;
} WlanSmartDeauthViewModel;

View* wlan_smart_deauth_view_alloc(void);
void wlan_smart_deauth_view_free(View* view);
