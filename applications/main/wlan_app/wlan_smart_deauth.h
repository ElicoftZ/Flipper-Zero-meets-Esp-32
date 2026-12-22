#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Smart Deauth for the WiFi app.
 *
 * Ported from Sor3nt v2.0.0's Smart Deauth
 * (applications/main/wlan_app/scenes/scene_smart_deauth.c,
 *  https://github.com/Sor3nt/Flipper-Zero-ESP32-Port, GPL-3.0).
 * GPLv3 attribution retained.
 */

struct WlanApp;

#define WLAN_SMART_DEAUTH_VERIFY_MS      15000u
#define WLAN_SMART_DEAUTH_BURST_ROUNDS   8u
#define WLAN_SMART_DEAUTH_TX_GAP_MS      5u
#define WLAN_SMART_DEAUTH_BURST_PAUSE_MS 3000u

typedef enum {
    WlanSmartDeauthModeTargeted = 0,
    WlanSmartDeauthModeBroadcast,
} WlanSmartDeauthMode;

typedef enum {
    WlanSmartDeauthTimingBurst = 0,
    WlanSmartDeauthTimingContinuous,
} WlanSmartDeauthTiming;

typedef enum {
    WlanSmartDeauthStatusIdle = 0,
    WlanSmartDeauthStatusRunning,
    WlanSmartDeauthStatusBurstPause,
    WlanSmartDeauthStatusCheckingAp,
    WlanSmartDeauthStatusWifiOff,
    WlanSmartDeauthStatusApGone,
    WlanSmartDeauthStatusRadioBusy,
    WlanSmartDeauthStatusNoClients,
} WlanSmartDeauthStatus;

typedef struct {
    uint8_t mode; /** WlanSmartDeauthMode */
    uint8_t reason_index;
    uint8_t timing; /** WlanSmartDeauthTiming */
} WlanSmartDeauthConfig;

const char* wlan_smart_deauth_mode_name(uint8_t mode);
const char* wlan_smart_deauth_timing_name(uint8_t timing);
const char* wlan_smart_deauth_reason_name(uint8_t index);
uint8_t wlan_smart_deauth_reason_code(uint8_t index);
uint8_t wlan_smart_deauth_reason_count(void);
const char* wlan_smart_deauth_status_name(uint8_t status);

/** Remember the current STA connection so exiting Smart Deauth can restore it. */
void wlan_smart_deauth_remember_connection(struct WlanApp* app);
/** Reconnect the remembered STA network when the feature is left. */
void wlan_smart_deauth_restore_connection(void);

bool wlan_smart_deauth_start(struct WlanApp* app);
void wlan_smart_deauth_stop(void);
/** Stop the worker and drop any remembered connection (app exit). */
void wlan_smart_deauth_reset(void);

bool wlan_smart_deauth_is_running(void);
uint32_t wlan_smart_deauth_frames(void);
uint8_t wlan_smart_deauth_status(void);
uint8_t wlan_smart_deauth_channel(void);
