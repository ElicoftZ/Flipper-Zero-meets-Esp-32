/* SMB Browser step 4: download the selected file/folder to the SD card.
 *
 * Runs wlan_smb_op_download into /ext/wifi/smb/<server-ip>/<share>/...
 * The progress view keeps the destination visible, shows bytes and files,
 * and Back cancels (the scene waits for the worker to stop before returning).
 * If the destination already exists, a confirmation screen is shown first. */

#include "../wlan_app.h"

#include <string.h>
#include <stdio.h>

#pragma GCC diagnostic ignored "-Wformat-truncation"

#define SMB_DL_ROOT "/ext/wifi/smb"

typedef enum {
    SmbDlPhaseConfirm = 0,
    SmbDlPhaseRunning,
    SmbDlPhaseCancelling,
    SmbDlPhaseDone,
    SmbDlPhaseError,
} SmbDlPhase;

static SmbDlPhase s_phase;
static char s_local_base[80];
static char s_target[WLAN_SMB_PATH_MAX];

static void smb_dl_confirm_yes_cb(GuiButtonType result, InputType type, void* context) {
    WlanApp* app = context;
    if(type == InputTypeShort && result == GuiButtonTypeRight) {
        view_dispatcher_send_custom_event(app->view_dispatcher, WlanAppCustomEventSmbDownloadConfirm);
    }
}

static void smb_dl_confirm_no_cb(GuiButtonType result, InputType type, void* context) {
    WlanApp* app = context;
    if(type == InputTypeShort && result == GuiButtonTypeLeft) {
        view_dispatcher_send_custom_event(app->view_dispatcher, WlanAppCustomEventSmbDownloadCancel);
    }
}

static void smb_dl_show_confirm(WlanApp* app) {
    char tail[44];
    const char* src = s_target;
    size_t len = strlen(src);
    if(len > sizeof(tail) - 1) src += len - (sizeof(tail) - 1);
    strncpy(tail, src, sizeof(tail) - 1);
    tail[sizeof(tail) - 1] = '\0';

    widget_reset(app->widget);
    widget_add_string_element(
        app->widget, 64, 14, AlignCenter, AlignBottom, FontPrimary, "Overwrite on SD?");
    widget_add_text_box_element(
        app->widget, 0, 18, 128, 24, AlignCenter, AlignTop, tail, false);
    widget_add_button_element(
        app->widget, GuiButtonTypeLeft, "No", smb_dl_confirm_no_cb, app);
    widget_add_button_element(
        app->widget, GuiButtonTypeRight, "Yes", smb_dl_confirm_yes_cb, app);
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewWidget);
}

static void smb_dl_show_progress(
    WlanApp* app,
    const char* status,
    bool running) {
    char file[WLAN_SMB_NAME_MAX];
    wlan_smb_dl_current(app->smb, file, sizeof(file));
    wlan_smb_download_view_update(
        app->view_smb_download,
        s_target,
        file,
        status,
        wlan_smb_dl_files_done(app->smb),
        wlan_smb_dl_bytes_done(app->smb),
        running);
    view_dispatcher_switch_to_view(app->view_dispatcher, WlanAppViewSmbDownload);
}

static void smb_dl_start(WlanApp* app) {
    s_phase = SmbDlPhaseRunning;
    // The browser listing is not needed while downloading; free it so the
    // recursive snapshot fits on the no-PSRAM Cardputer.
    wlan_smb_release_entries(app->smb);
    smb_dl_show_progress(app, "Starting...", true);
    wlan_smb_op_download(
        app->smb, app->smb_dl_share, app->smb_dl_path, app->smb_dl_is_dir, s_local_base);
}

void wlan_app_scene_smb_download_on_enter(void* context) {
    WlanApp* app = context;

    s_phase = SmbDlPhaseConfirm;
    snprintf(s_local_base, sizeof(s_local_base), "%s/%s", SMB_DL_ROOT, app->smb_server_ip);

    if(!wlan_smb_local_target(
           app->smb_dl_share,
           app->smb_dl_path,
           app->smb_dl_is_dir,
           s_local_base,
           s_target,
           sizeof(s_target))) {
        s_phase = SmbDlPhaseError;
        s_target[0] = '\0';
        smb_dl_show_progress(app, "Download path too long", false);
        return;
    }

    if(wlan_smb_local_exists(
           app->smb,
           app->smb_dl_share,
           app->smb_dl_path,
           app->smb_dl_is_dir,
           s_local_base)) {
        smb_dl_show_confirm(app);
    } else {
        smb_dl_start(app);
    }
}

bool wlan_app_scene_smb_download_on_event(void* context, SceneManagerEvent event) {
    WlanApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == WlanAppCustomEventSmbDownloadConfirm) {
            smb_dl_start(app);
            consumed = true;
        } else if(event.event == WlanAppCustomEventSmbDownloadCancel) {
            scene_manager_previous_scene(app->scene_manager);
            consumed = true;
        }
    } else if(event.type == SceneManagerEventTypeTick) {
        if(s_phase == SmbDlPhaseRunning) {
            WlanSmbState st = wlan_smb_state(app->smb);
            if(st == WlanSmbStateReady) {
                s_phase = SmbDlPhaseDone;
                smb_dl_show_progress(app, "Done", false);
            } else if(st == WlanSmbStateError) {
                s_phase = SmbDlPhaseError;
                smb_dl_show_progress(app, wlan_smb_error(app->smb), false);
            } else {
                smb_dl_show_progress(app, "Downloading...", true);
            }
        } else if(s_phase == SmbDlPhaseCancelling) {
            WlanSmbState st = wlan_smb_state(app->smb);
            if(st != WlanSmbStateBusy) {
                s_phase = SmbDlPhaseDone;
                scene_manager_previous_scene(app->scene_manager);
                consumed = true;
                return consumed;
            }
            smb_dl_show_progress(app, "Cancelling...", true);
        }
        consumed = true;
    } else if(event.type == SceneManagerEventTypeBack) {
        if(s_phase == SmbDlPhaseRunning) {
            s_phase = SmbDlPhaseCancelling;
            wlan_smb_request_cancel(app->smb);
            smb_dl_show_progress(app, "Cancelling...", true);
            consumed = true;
        } else if(s_phase == SmbDlPhaseCancelling) {
            consumed = true;
        } else if(s_phase == SmbDlPhaseConfirm || s_phase == SmbDlPhaseDone ||
                  s_phase == SmbDlPhaseError) {
            scene_manager_previous_scene(app->scene_manager);
            consumed = true;
        }
    }
    return consumed;
}

void wlan_app_scene_smb_download_on_exit(void* context) {
    WlanApp* app = context;
    if(app->smb && wlan_smb_state(app->smb) == WlanSmbStateBusy) {
        wlan_smb_cancel(app->smb);
    }
    s_phase = SmbDlPhaseConfirm;
    s_target[0] = '\0';
}
