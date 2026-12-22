#pragma once

// SMB browser client wrapper for the WiFi app.
//
// Ported from Sor3nt v2.0.0 (GPL-3.0) and built on libsmb2 (LGPL-2.1).
// All blocking libsmb2 work runs on a dedicated worker task; scenes start an
// async operation and poll wlan_smb_state() from their tick handler.  The
// buffers are sized for both the PSRAM T-Embed and the no-PSRAM Cardputer.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WLAN_SMB_MAX_ENTRIES 512
#define WLAN_SMB_NAME_MAX 256
#define WLAN_SMB_SHARE_MAX 80
#define WLAN_SMB_USER_MAX 64
#define WLAN_SMB_PASS_MAX 64
#define WLAN_SMB_PATH_MAX 640
#define WLAN_SMB_ERR_MAX 128

typedef enum {
    WlanSmbStateIdle = 0, // nothing running, no result
    WlanSmbStateBusy,     // an op is running on the worker
    WlanSmbStateReady,    // last op succeeded (entries / progress valid)
    WlanSmbStateError,    // last op failed (wlan_smb_error() has the message)
} WlanSmbState;

typedef struct {
    char name[WLAN_SMB_NAME_MAX];
    bool is_dir;
    uint64_t size;
} WlanSmbEntry;

typedef struct WlanSmb WlanSmb;

WlanSmb* wlan_smb_alloc(void);
void wlan_smb_free(WlanSmb* smb);

/** Why wlan_smb_alloc() returned NULL (valid after a failed alloc). */
const char* wlan_smb_alloc_error(void);

// --- Async operations (enqueue on the worker; poll state afterwards) ---

/** Connect to server_ip ("a.b.c.d"), authenticate and validate the login.
 *  user/pass empty => anonymous/guest attempt. */
void wlan_smb_op_connect(WlanSmb* smb, const char* server_ip, const char* user, const char* pass);

/** List the contents of share:/path. path uses '/' separators, "" = root.
 *  An empty share enumerates the server's disk shares. */
void wlan_smb_op_list(WlanSmb* smb, const char* share, const char* path);

/** Download share:/remote_path (a single file, or a whole tree if is_dir)
 *  into local_base, preserving the share/path structure below it. */
void wlan_smb_op_download(
    WlanSmb* smb,
    const char* share,
    const char* remote_path,
    bool is_dir,
    const char* local_base);

// --- Status / results (poll from a scene tick) ---

WlanSmbState wlan_smb_state(WlanSmb* smb);
const char* wlan_smb_error(WlanSmb* smb); // valid when state == Error

uint16_t wlan_smb_entry_count(WlanSmb* smb);
bool wlan_smb_entry(WlanSmb* smb, uint16_t idx, WlanSmbEntry* out);

/** Free the listing table while a download runs; the next list op
 *  re-allocates it.  This leaves room for the recursive snapshot on the
 *  no-PSRAM Cardputer. */
void wlan_smb_release_entries(WlanSmb* smb);

// --- Download progress (poll while a download runs) ---

uint32_t wlan_smb_dl_files_done(WlanSmb* smb);
uint32_t wlan_smb_dl_files_total(WlanSmb* smb); // 0 = not known yet
uint64_t wlan_smb_dl_bytes_done(WlanSmb* smb);
void wlan_smb_dl_current(WlanSmb* smb, char* out, size_t sz);

/** Ask the running operation to stop without blocking the UI. */
void wlan_smb_request_cancel(WlanSmb* smb);

/** Request cancellation and wait (bounded) for the worker to finish. */
void wlan_smb_cancel(WlanSmb* smb);

/** Tear down the SMB session/socket and libsmb2 context. */
void wlan_smb_disconnect(WlanSmb* smb);

/** Compute the local destination for a download:
 *  local_base/<share>/<parent>/<name>, with each component sanitized for
 *  FatFS.  Returns false if the buffers are too small. */
bool wlan_smb_local_target(
    const char* share,
    const char* remote_path,
    bool is_dir,
    const char* local_base,
    char* out,
    size_t sz);

/** True when the local destination already exists on the SD card. */
bool wlan_smb_local_exists(
    WlanSmb* smb,
    const char* share,
    const char* remote_path,
    bool is_dir,
    const char* local_base);
