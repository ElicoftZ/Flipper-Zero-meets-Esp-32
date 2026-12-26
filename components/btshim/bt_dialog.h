/**
 * @file bt_dialog.h
 * Coalesced on-screen BLE refusal dialogs for the BT service.
 *
 * Refusal paths in btshim run on the BT service thread; showing a modal dialog
 * there blocks the BT message loop until the user presses OK. This helper binds
 * the service thread and defers dialogs raised from it to a worker thread,
 * while calls from app/borrower context still show the modal synchronously.
 */

#pragma once

#include <furi.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Bind the BT service thread. Must be called from the BT service thread at
 * startup: dialogs requested from this thread are queued to the worker thread
 * instead of blocking the service loop. */
void bt_dialog_bind_service_thread(void);

/** Show a coalesced refusal dialog. A dialog that is already visible, or one
 * shown within the last 2 seconds, coalesces back-to-back refusals into a
 * single modal. No-op if header/text is NULL or the dialogs service record is
 * not up yet. Never blocks the bound BT service thread in the modal dialog. */
void bt_dialog_show(const char* header, const char* text);

#ifdef __cplusplus
}
#endif
