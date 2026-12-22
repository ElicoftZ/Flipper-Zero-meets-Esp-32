#include "wifi_settings.h"

#include <furi.h>
#include <nvs.h>
#include <string.h>

#define TAG "WifiSettings"

/* The preference lives in NVS, not on the SD card: /int is aliased to the SD
 * card on this port, so a file-backed switch silently vanished without a card.
 * NVS is available from boot and survives a card-less device too. */
#define WIFI_NVS_NAMESPACE "wifi"
#define WIFI_NVS_ENABLED   "enabled"
#define WIFI_NVS_LAST_SSID "last_ssid"
#define WIFI_NVS_LAST_OPEN "last_open"

void wifi_settings_load(WifiSettings* settings) {
    furi_assert(settings);
    memset(settings, 0, sizeof(*settings));

    nvs_handle_t nvs;
    if(nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }

    uint8_t enabled = 0;
    if(nvs_get_u8(nvs, WIFI_NVS_ENABLED, &enabled) == ESP_OK) {
        settings->enabled = enabled != 0;
    }
    size_t length = sizeof(settings->last_ssid);
    if(nvs_get_str(nvs, WIFI_NVS_LAST_SSID, settings->last_ssid, &length) != ESP_OK) {
        settings->last_ssid[0] = '\0';
    }
    uint8_t last_open = 0;
    if(nvs_get_u8(nvs, WIFI_NVS_LAST_OPEN, &last_open) == ESP_OK) {
        settings->last_open = last_open != 0;
    }
    nvs_close(nvs);
}

void wifi_settings_save(const WifiSettings* settings) {
    furi_assert(settings);

    nvs_handle_t nvs;
    if(nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        FURI_LOG_W(TAG, "Cannot open NVS, switch not persisted");
        return;
    }

    nvs_set_u8(nvs, WIFI_NVS_ENABLED, settings->enabled ? 1 : 0);
    nvs_set_str(nvs, WIFI_NVS_LAST_SSID, settings->last_ssid);
    nvs_set_u8(nvs, WIFI_NVS_LAST_OPEN, settings->last_open ? 1 : 0);
    const esp_err_t err = nvs_commit(nvs);
    if(err != ESP_OK) {
        FURI_LOG_W(TAG, "NVS commit failed: %s", esp_err_to_name(err));
    }
    nvs_close(nvs);
}
