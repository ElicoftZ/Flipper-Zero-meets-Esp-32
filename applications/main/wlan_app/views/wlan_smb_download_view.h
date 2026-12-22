#pragma once

#include <gui/view.h>
#include <stdbool.h>
#include <stdint.h>

#include "../wlan_smb.h"

typedef struct {
    char dest[WLAN_SMB_PATH_MAX];
    char file[WLAN_SMB_NAME_MAX];
    char status[WLAN_SMB_ERR_MAX];
    uint32_t files_done;
    uint64_t bytes_done;
    bool running;
} WlanSmbDownloadViewModel;

View* wlan_smb_download_view_alloc(void);
void wlan_smb_download_view_free(View* view);

void wlan_smb_download_view_update(
    View* view,
    const char* dest,
    const char* file,
    const char* status,
    uint32_t files_done,
    uint64_t bytes_done,
    bool running);
