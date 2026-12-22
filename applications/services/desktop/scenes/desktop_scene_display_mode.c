#include <furi_hal.h>
#include <gui/modules/dialog_ex.h>

#include "../desktop_i.h"
#include "desktop_scene.h"

static void display_mode_result_callback(DialogExResult result, void* context) {
    Desktop* desktop = context;
    view_dispatcher_send_custom_event(desktop->view_dispatcher, (uint32_t)result);
}

static void desktop_scene_display_mode_finish(Desktop* desktop, FuriHalDisplayMode mode) {
    furi_hal_display_set_mode(mode);
    /* Re-run the intro check on return so the first-boot slideshow can follow.
     * If NVS could not persist the choice, keep intro_checked set so the
     * chooser does not reopen in a loop this boot. */
    desktop->intro_checked = !furi_hal_display_mode_is_configured();
    scene_manager_previous_scene(desktop->scene_manager);
}

void desktop_scene_display_mode_on_enter(void* context) {
    Desktop* desktop = context;
    DialogEx* dialog = desktop->display_mode_dialog;

    dialog_ex_reset(dialog);
    dialog_ex_set_header(dialog, "Display Mode", 64, 8, AlignCenter, AlignTop);
    dialog_ex_set_text(
        dialog,
        "Original: 2:1 aspect\nFill: full screen",
        64,
        33,
        AlignCenter,
        AlignCenter);
    dialog_ex_set_left_button_text(dialog, "Original");
    dialog_ex_set_right_button_text(dialog, "Fill");
    dialog_ex_set_context(dialog, desktop);
    dialog_ex_set_result_callback(dialog, display_mode_result_callback);

    view_dispatcher_switch_to_view(desktop->view_dispatcher, DesktopViewIdDisplayMode);
}

bool desktop_scene_display_mode_on_event(void* context, SceneManagerEvent event) {
    Desktop* desktop = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeBack) {
        desktop_scene_display_mode_finish(desktop, FuriHalDisplayModeFill);
        return true;
    }

    if(event.type != SceneManagerEventTypeCustom) return false;

    if(event.event == DialogExResultLeft) {
        desktop_scene_display_mode_finish(desktop, FuriHalDisplayModeOriginal);
        consumed = true;
    } else if(event.event == DialogExResultRight) {
        desktop_scene_display_mode_finish(desktop, FuriHalDisplayModeFill);
        consumed = true;
    }
    return consumed;
}

void desktop_scene_display_mode_on_exit(void* context) {
    Desktop* desktop = context;
    dialog_ex_reset(desktop->display_mode_dialog);
}
