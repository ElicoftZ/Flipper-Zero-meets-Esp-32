#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Web-Filesystem: HTTP file server for the SD (/ext), ported from Sor3nt
 * v2.0.0 (GPL-3.0). Serves a browser file manager from /ext/webfs/index.html
 * over either a dedicated SoftAP or the current wlan_hal STA connection.
 *
 * The server runs on its own lwIP task (bounded request/chunk buffers) and is
 * started/stopped through the wlan_hal worker; no file is ever buffered whole
 * in RAM. */

#define WLAN_WEBFS_SSID_MAX     32
#define WLAN_WEBFS_PW_MAX       63
#define WLAN_WEBFS_DEFAULT_SSID "Flipper32"
#define WLAN_WEBFS_DEFAULT_PW   "esp32ftw"

typedef enum {
    WlanWebFsActivityNone = 0,
    WlanWebFsActivityServe,
    WlanWebFsActivityList,
    WlanWebFsActivityDownload,
    WlanWebFsActivityUpload,
    WlanWebFsActivityRename,
    WlanWebFsActivityDelete,
    WlanWebFsActivityMkdir,
} WlanWebFsActivity;

typedef enum {
    WlanWebFsErrorNone = 0,
    WlanWebFsErrorBusy,
    WlanWebFsErrorPortal,
    WlanWebFsErrorHttpBusy,
    WlanWebFsErrorNoWifi,
    WlanWebFsErrorHeap,
    WlanWebFsErrorWifiInit,
    WlanWebFsErrorWifiStart,
    WlanWebFsErrorApStart,
    WlanWebFsErrorHttpStart,
    WlanWebFsErrorDispatch,
    WlanWebFsErrorSdOpen,
    WlanWebFsErrorSdRead,
    WlanWebFsErrorSdWrite,
    WlanWebFsErrorSdDelete,
    WlanWebFsErrorSdRename,
    WlanWebFsErrorSdMkdir,
    WlanWebFsErrorHttpRecv,
    WlanWebFsErrorHttpSend,
    WlanWebFsErrorBadPath,
    WlanWebFsErrorBadRequest,
} WlanWebFsError;

typedef struct {
    bool running;
    bool is_ap;
    uint8_t clients;
    WlanWebFsActivity activity;
    WlanWebFsError error;
    uint32_t done;
    uint32_t total;
    uint8_t percent;
    char ip[16];
} WlanWebFsSnapshot;

/* Dedicated-AP SSID/password persistence (/ext/webfs/config.txt). Missing file
 * or field falls back to the default; load always returns true. */
bool wlan_webfs_config_load(char* ssid_out, char* pw_out);
bool wlan_webfs_config_save(const char* ssid, const char* pw);

/* Start a dedicated SoftAP (password < 8 chars = open) + file server. Blocks
 * until up or failed. Refuses while Evil Portal or another WiFi server runs. */
bool wlan_webfs_start_ap(const char* ssid, const char* password);

/* Start the file server on the current wlan_hal STA connection. Requires
 * wlan_hal_is_connected(). Blocks until up or failed. */
bool wlan_webfs_start_sta(void);

void wlan_webfs_stop(void);
bool wlan_webfs_is_running(void);
bool wlan_webfs_is_ap(void);
bool wlan_webfs_get_ip(char* out, size_t len);
uint8_t wlan_webfs_get_client_count(void);

void wlan_webfs_get_snapshot(WlanWebFsSnapshot* out);
const char* wlan_webfs_activity_text(WlanWebFsActivity activity);
const char* wlan_webfs_error_text(WlanWebFsError error);
