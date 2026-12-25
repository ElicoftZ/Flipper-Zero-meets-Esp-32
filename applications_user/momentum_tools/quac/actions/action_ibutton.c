// Methods for iButton transmission

#include <furi.h>
#include <furi_hal.h>

#include "action_i.h"
#include "quac.h"

/* This local firmware does not include the Flipper iButton subsystem.
 * Keep the action wired so .ibtn items in playlists fail gracefully instead
 * of breaking the FAP build; all other Quac transports remain functional. */
void action_ibutton_tx(void* context, const FuriString* action_path, FuriString* error) {
    UNUSED(context);
    const char* cpath = furi_string_get_cstr(action_path);
    FURI_LOG_W(TAG, "iButton: unsupported on this firmware (%s)", cpath);
    ACTION_SET_ERROR("iButton is not supported on this firmware");
}
