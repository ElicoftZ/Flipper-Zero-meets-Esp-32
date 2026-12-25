#include <gui/scene_manager.h>
#include <stdio.h>
#include <string.h>

#include "../desktop_settings_app.h"
#include "../desktop_settings_custom_event.h"
#include "desktop_settings_scene.h"
#include "desktop_settings_scene_i.h"

#define CC_EDITOR_LIST_PREVIEW (DESKTOP_CONTROL_CENTER_TILE_COUNT)
#define CC_EDITOR_LIST_CANCEL  (DESKTOP_CONTROL_CENTER_TILE_COUNT + 1)
#define CC_EDITOR_LIST_RESET   (DESKTOP_CONTROL_CENTER_TILE_COUNT + 2)
#define CC_EDITOR_CONFIRM_REPLACE DesktopControlCenterChoiceCount
#define CC_EDITOR_CONFIRM_CANCEL  (DesktopControlCenterChoiceCount + 1)
#define CC_EDITOR_MOVE_BASE       (DesktopControlCenterChoiceCount + 2)

static void desktop_settings_scene_control_center_list_callback(
    void* context,
    uint32_t index);
static void desktop_settings_scene_control_center_tile_callback(
    void* context,
    uint32_t index);
static void desktop_settings_scene_control_center_confirm_callback(
    void* context,
    uint32_t index);
static void desktop_settings_scene_control_center_show_tile(DesktopSettingsApp* app);

static void desktop_settings_scene_control_center_save(DesktopSettingsApp* app) {
    app->settings.control_center_custom = app->cc_editor_custom ? 1 : 0;
    if(app->cc_editor_custom) {
        memcpy(
            app->settings.control_center_layout,
            app->cc_editor_layout,
            sizeof(app->settings.control_center_layout));
    } else {
        memset(
            app->settings.control_center_layout,
            0,
            sizeof(app->settings.control_center_layout));
    }
    desktop_settings_save(&app->settings);
    app->cc_editor_dirty = false;
}

static void desktop_settings_scene_control_center_restore(DesktopSettingsApp* app) {
    if(app->settings.control_center_custom) {
        memcpy(
            app->cc_editor_layout,
            app->settings.control_center_layout,
            sizeof(app->cc_editor_layout));
        app->cc_editor_custom = true;
    } else {
        desktop_control_center_default_layout(app->cc_editor_layout);
        app->cc_editor_custom = false;
    }
    app->cc_editor_dirty = false;
}

static void desktop_settings_scene_control_center_preview_changed(
    void* context,
    const uint8_t layout[DESKTOP_CONTROL_CENTER_TILE_COUNT]) {
    DesktopSettingsApp* app = context;
    if(!app || !layout) return;
    memcpy(app->cc_editor_layout, layout, sizeof(app->cc_editor_layout));
    app->cc_editor_custom = true;
    app->cc_editor_dirty = true;
}

static void desktop_settings_scene_control_center_preview_apply(void* context) {
    DesktopSettingsApp* app = context;
    if(!app) return;
    app->cc_editor_preview = false;
    view_dispatcher_send_custom_event(
        app->view_dispatcher, DesktopSettingsCustomEventControlCenterSave);
}

static void desktop_settings_scene_control_center_show_preview(DesktopSettingsApp* app) {
    app->cc_editor_menu_tile = false;
    app->cc_editor_confirm_replace = false;
    app->cc_editor_preview = true;
    desktop_settings_view_cc_preview_set_layout(
        app->cc_preview_view, app->cc_editor_layout, app->cc_editor_selected);
    view_dispatcher_switch_to_view(app->view_dispatcher, DesktopSettingsAppViewCcPreview);
}

static void desktop_settings_scene_control_center_show_list(DesktopSettingsApp* app) {
    app->cc_editor_menu_tile = false;
    app->cc_editor_confirm_replace = false;
    app->cc_editor_preview = false;
    Submenu* submenu = app->submenu;
    submenu_reset(submenu);
    submenu_set_header(submenu, "Customize CC");

    char label[40];
    for(uint8_t i = 0; i < DESKTOP_CONTROL_CENTER_TILE_COUNT; i++) {
        snprintf(
            label,
            sizeof(label),
            "Tile %u: %s",
            (unsigned)(i + 1U),
            desktop_control_center_tile_name(app->cc_editor_layout[i]));
        submenu_add_item(
            submenu,
            label,
            i,
            desktop_settings_scene_control_center_list_callback,
            app);
    }
    submenu_add_item(
        submenu,
        app->cc_editor_dirty ? "Preview & Apply *" : "Preview & Apply",
        CC_EDITOR_LIST_PREVIEW,
        desktop_settings_scene_control_center_list_callback,
        app);
    submenu_add_item(
        submenu,
        "Cancel",
        CC_EDITOR_LIST_CANCEL,
        desktop_settings_scene_control_center_list_callback,
        app);
    submenu_add_item(
        submenu,
        "Use fixed layout",
        CC_EDITOR_LIST_RESET,
        desktop_settings_scene_control_center_list_callback,
        app);

    submenu_set_selected_item(
        submenu,
        app->cc_editor_selected < DESKTOP_CONTROL_CENTER_TILE_COUNT ?
            app->cc_editor_selected :
            0);
    view_dispatcher_switch_to_view(app->view_dispatcher, DesktopSettingsAppViewMenu);
}

static void desktop_settings_scene_control_center_show_tile(DesktopSettingsApp* app) {
    app->cc_editor_menu_tile = true;
    app->cc_editor_confirm_replace = false;
    app->cc_editor_preview = false;
    const uint8_t tile = app->cc_editor_tile;
    Submenu* submenu = app->submenu;
    submenu_reset(submenu);

    char header[24];
    snprintf(header, sizeof(header), "Tile %u", (unsigned)(tile + 1U));
    submenu_set_header(submenu, header);

    char label[40];
    for(uint8_t id = 0; id < DesktopControlCenterChoiceCount; id++) {
        const bool current = app->cc_editor_layout[tile] == id;
        snprintf(
            label,
            sizeof(label),
            "%s%s",
            current ? "* " : "  ",
            desktop_control_center_tile_name(id));
        submenu_add_item(
            submenu,
            label,
            id,
            desktop_settings_scene_control_center_tile_callback,
            app);
    }
    for(uint8_t slot = 0; slot < DESKTOP_CONTROL_CENTER_TILE_COUNT; slot++) {
        snprintf(label, sizeof(label), "Move to slot %u", (unsigned)(slot + 1U));
        submenu_add_item(
            submenu,
            label,
            CC_EDITOR_MOVE_BASE + slot,
            desktop_settings_scene_control_center_tile_callback,
            app);
    }

    submenu_set_selected_item(
        submenu,
        app->cc_editor_layout[tile] < DesktopControlCenterChoiceCount ?
            app->cc_editor_layout[tile] :
            0);
    view_dispatcher_switch_to_view(app->view_dispatcher, DesktopSettingsAppViewMenu);
}

static void desktop_settings_scene_control_center_show_confirm(DesktopSettingsApp* app) {
    const uint8_t tile = app->cc_editor_tile;
    const uint8_t chosen = app->cc_editor_pending_choice;
    app->cc_editor_menu_tile = false;
    app->cc_editor_confirm_replace = true;
    app->cc_editor_preview = false;

    Submenu* submenu = app->submenu;
    submenu_reset(submenu);

    char header[24];
    snprintf(header, sizeof(header), "Replace Tile %u?", (unsigned)(tile + 1U));
    submenu_set_header(submenu, header);

    char label[64];
    snprintf(
        label,
        sizeof(label),
        "OK: Replace with %s",
        desktop_control_center_tile_name(chosen));
    submenu_add_item(
        submenu,
        label,
        CC_EDITOR_CONFIRM_REPLACE,
        desktop_settings_scene_control_center_confirm_callback,
        app);
    submenu_add_item(
        submenu,
        "Cancel",
        CC_EDITOR_CONFIRM_CANCEL,
        desktop_settings_scene_control_center_confirm_callback,
        app);
    submenu_set_selected_item(submenu, 0);
    view_dispatcher_switch_to_view(app->view_dispatcher, DesktopSettingsAppViewMenu);
}

static void desktop_settings_scene_control_center_list_callback(
    void* context,
    uint32_t index) {
    DesktopSettingsApp* app = context;

    if(index < DESKTOP_CONTROL_CENTER_TILE_COUNT) {
        app->cc_editor_tile = (uint8_t)index;
        app->cc_editor_selected = (uint8_t)index;
        desktop_settings_scene_control_center_show_tile(app);
        return;
    }

    if(index == CC_EDITOR_LIST_PREVIEW) {
        desktop_settings_scene_control_center_show_preview(app);
        return;
    }

    if(index == CC_EDITOR_LIST_CANCEL) {
        app->cc_editor_preview = false;
        view_dispatcher_send_custom_event(
            app->view_dispatcher, DesktopSettingsCustomEventControlCenterCancel);
        return;
    }

    if(index == CC_EDITOR_LIST_RESET) {
        desktop_control_center_default_layout(app->cc_editor_layout);
        app->cc_editor_custom = false;
        app->cc_editor_dirty = true;
        app->cc_editor_selected = 0;
        desktop_settings_scene_control_center_show_list(app);
    }
}

static void desktop_settings_scene_control_center_tile_callback(
    void* context,
    uint32_t index) {
    DesktopSettingsApp* app = context;
    const uint8_t tile = app->cc_editor_tile;
    if(tile >= DESKTOP_CONTROL_CENTER_TILE_COUNT) return;

    if(index < DesktopControlCenterChoiceCount) {
        app->cc_editor_pending_choice = (uint8_t)index;
        desktop_settings_scene_control_center_show_confirm(app);
        return;
    }

    if(index >= CC_EDITOR_MOVE_BASE) {
        const uint8_t other = (uint8_t)(index - CC_EDITOR_MOVE_BASE);
        if(other < DESKTOP_CONTROL_CENTER_TILE_COUNT && other != tile) {
            const uint8_t moved = app->cc_editor_layout[tile];
            app->cc_editor_layout[tile] = app->cc_editor_layout[other];
            app->cc_editor_layout[other] = moved;
            app->cc_editor_custom = true;
            app->cc_editor_dirty = true;
            app->cc_editor_selected = other;
            desktop_settings_scene_control_center_show_preview(app);
        }
    }
}

static void desktop_settings_scene_control_center_confirm_callback(
    void* context,
    uint32_t index) {
    DesktopSettingsApp* app = context;
    const uint8_t tile = app->cc_editor_tile;
    if(tile >= DESKTOP_CONTROL_CENTER_TILE_COUNT) return;

    if(index == CC_EDITOR_CONFIRM_REPLACE) {
        const uint8_t chosen = app->cc_editor_pending_choice;
        if(chosen < DesktopControlCenterChoiceCount) {
            const uint8_t old = app->cc_editor_layout[tile];
            if(old != chosen && chosen != 0) {
                /* A tile app lives in one slot: picking one already on the
                 * grid swaps it with this slot instead of duplicating it. */
                for(uint8_t i = 0; i < DESKTOP_CONTROL_CENTER_TILE_COUNT; i++) {
                    if(i != tile && app->cc_editor_layout[i] == chosen) {
                        app->cc_editor_layout[i] = old;
                        break;
                    }
                }
            }
            app->cc_editor_layout[tile] = chosen;
            app->cc_editor_custom = true;
            app->cc_editor_dirty = true;
            app->cc_editor_selected = tile;
            desktop_settings_scene_control_center_show_preview(app);
        }
    } else if(index == CC_EDITOR_CONFIRM_CANCEL) {
        app->cc_editor_confirm_replace = false;
        desktop_settings_scene_control_center_show_tile(app);
    }
}

static void desktop_settings_scene_control_center_apply(DesktopSettingsApp* app) {
    desktop_settings_scene_control_center_save(app);
    app->cc_editor_preview = false;
    app->cc_editor_menu_tile = false;
    app->cc_editor_confirm_replace = false;
    const bool has_parent = scene_manager_has_previous_scene(
        app->scene_manager, DesktopSettingsAppSceneStart);
    scene_manager_previous_scene(app->scene_manager);
    if(!has_parent) view_dispatcher_stop(app->view_dispatcher);
}

void desktop_settings_scene_control_center_on_enter(void* context) {
    DesktopSettingsApp* app = context;
    app->cc_editor_tile = 0;
    app->cc_editor_selected = 0;
    app->cc_editor_pending_choice = 0;
    app->cc_editor_menu_tile = false;
    app->cc_editor_confirm_replace = false;
    app->cc_editor_preview = false;
    desktop_settings_scene_control_center_restore(app);
    desktop_settings_view_cc_preview_set_change_callback(
        app->cc_preview_view,
        desktop_settings_scene_control_center_preview_changed,
        app);
    desktop_settings_view_cc_preview_set_apply_callback(
        app->cc_preview_view,
        desktop_settings_scene_control_center_preview_apply,
        app);
    desktop_settings_scene_control_center_show_list(app);
}

bool desktop_settings_scene_control_center_on_event(
    void* context,
    SceneManagerEvent event) {
    DesktopSettingsApp* app = context;
    bool consumed = false;

    if(event.type == SceneManagerEventTypeBack) {
        if(app->cc_editor_preview) {
            desktop_settings_scene_control_center_show_list(app);
            consumed = true;
        } else if(app->cc_editor_confirm_replace) {
            app->cc_editor_confirm_replace = false;
            desktop_settings_scene_control_center_show_tile(app);
            consumed = true;
        } else if(app->cc_editor_menu_tile) {
            desktop_settings_scene_control_center_show_list(app);
            consumed = true;
        }
    } else if(event.type == SceneManagerEventTypeCustom) {
        if(event.event == DesktopSettingsCustomEventControlCenterSave) {
            desktop_settings_scene_control_center_apply(app);
            consumed = true;
        } else if(event.event == DesktopSettingsCustomEventControlCenterCancel) {
            desktop_settings_scene_control_center_restore(app);
            app->cc_editor_preview = false;
            app->cc_editor_menu_tile = false;
            app->cc_editor_confirm_replace = false;
            const bool has_parent = scene_manager_has_previous_scene(
                app->scene_manager, DesktopSettingsAppSceneStart);
            scene_manager_previous_scene(app->scene_manager);
            if(!has_parent) view_dispatcher_stop(app->view_dispatcher);
            consumed = true;
        }
    }

    return consumed;
}

void desktop_settings_scene_control_center_on_exit(void* context) {
    DesktopSettingsApp* app = context;
    submenu_reset(app->submenu);
    app->cc_editor_menu_tile = false;
    app->cc_editor_confirm_replace = false;
    app->cc_editor_preview = false;
}
