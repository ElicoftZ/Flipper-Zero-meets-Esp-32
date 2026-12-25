
#include "../animation_manager.h"
#include "bubble_animation_view.h"

#include <furi_hal.h>
#include <furi.h>
#include <gui/canvas.h>
#include <gui/elements.h>
#include <gui/view.h>
#include <gui/icon_i.h>
#include <input/input.h>
#include <stdint.h>
#include <core/dangerous_defines.h>

#define ACTIVE_SHIFT 2

typedef struct {
    const BubbleAnimation* current;
    const FrameBubble* current_bubble;
    uint8_t current_frame;
    uint8_t active_cycle;
    uint8_t active_bubbles;
    uint8_t passive_bubbles;
    uint8_t active_shift;
    uint32_t active_ended_at;
    Icon* freeze_frame;
} BubbleAnimationViewModel;

struct BubbleAnimationView {
    View* view;
    FuriTimer* timer;
    BubbleAnimationInteractCallback interact_callback;
    void* interact_callback_context;
    /* True while a blocking animation is waiting to be dismissed. */
    bool interact_pending;
};

static void bubble_animation_activate(BubbleAnimationView* view, bool force);
static void bubble_animation_activate_right_now(BubbleAnimationView* view);

static uint8_t bubble_animation_get_frame_index(BubbleAnimationViewModel* model) {
    if(!model || !model->current || !model->current->frame_order) return 0;
    uint8_t icon_index = 0;
    const BubbleAnimation* animation = model->current;
    const uint16_t frame_total = animation->passive_frames + animation->active_frames;
    if(frame_total == 0) return 0;

    if(model->current_frame < animation->passive_frames) {
        icon_index = model->current_frame;
    } else if(animation->active_frames > 0) {
        icon_index =
            (model->current_frame - animation->passive_frames) % animation->active_frames +
            animation->passive_frames;
    } else {
        icon_index = 0;
    }
    if(icon_index >= frame_total) icon_index = frame_total - 1;

    return animation->frame_order[icon_index];
}

static void bubble_animation_draw_callback(Canvas* canvas, void* model_) {
    if(!canvas || !model_) return;

    BubbleAnimationViewModel* model = model_;
    const BubbleAnimation* animation = model->current;

    if(model->freeze_frame) {
        uint8_t y_offset = canvas_height(canvas) - icon_get_height(model->freeze_frame);
        canvas_draw_icon(canvas, 0, y_offset, model->freeze_frame);
        return;
    }

    if(!animation || !animation->icon_animation.frames ||
       animation->icon_animation.frame_count == 0) {
        return;
    }

    uint8_t index = bubble_animation_get_frame_index(model);
    if(index >= animation->icon_animation.frame_count ||
       !animation->icon_animation.frames[index]) {
        return;
    }
    uint8_t width = icon_get_width(&animation->icon_animation);
    uint8_t height = icon_get_height(&animation->icon_animation);
    uint8_t y_offset = canvas_height(canvas) - height;
    canvas_draw_bitmap(
        canvas, 0, y_offset, width, height, animation->icon_animation.frames[index]);

    const FrameBubble* bubble = model->current_bubble;
    if(bubble) {
        if((model->current_frame >= bubble->start_frame) &&
           (model->current_frame <= bubble->end_frame)) {
            const Bubble* b = &bubble->bubble;
            elements_bubble_str(canvas, b->x, b->y, b->text, b->align_h, b->align_v);
        }
    }
}

static const FrameBubble*
    bubble_animation_pick_bubble(BubbleAnimationViewModel* model, bool active) {
    const FrameBubble* bubble = NULL;

    // Check for division by zero based on the active parameter
    if((active && model->active_bubbles == 0) || (!active && model->passive_bubbles == 0)) {
        return NULL;
    }

    uint8_t random_value = furi_hal_random_get();
    // In case random generator return zero lets set it to 3
    if(random_value == 0) {
        random_value = 3;
    }
    uint8_t index = random_value % (active ? model->active_bubbles : model->passive_bubbles);
    const BubbleAnimation* animation = model->current;

    for(int i = 0; i < animation->frame_bubble_sequences_count; ++i) {
        if((animation->frame_bubble_sequences[i]->start_frame < animation->passive_frames) ^
           active) {
            if(!index) {
                bubble = animation->frame_bubble_sequences[i];
            }
            --index;
        }
    }

    return bubble;
}

static bool bubble_animation_input_callback(InputEvent* event, void* context) {
    if(!context || !event) return false;

    BubbleAnimationView* animation_view = context;
    bool consumed = false;

    esp_rom_printf("\r\n[BANIM] key=%d type=%d\r\n", event->key, event->type);

    if(event->type == InputTypePress) {
        bubble_animation_activate(animation_view, false);
    }

    /* Right short is the original gesture; this board has no reachable Right,
     * so a plain OK stands in -- but only while something is actually waiting
     * to be claimed.
     *
     * The gate is what makes a SHORT press safe here. This view sits ABOVE the
     * desktop main view in the view stack, so an ungated OK would swallow the
     * main menu for the rest of the session. With the flag, OK is borrowed for
     * exactly as long as the blocking animation is on screen and hands itself
     * straight back afterwards. */
    const bool interact_key =
        (event->key == InputKeyRight && event->type == InputTypeShort) ||
        (event->key == InputKeyOk && event->type == InputTypeShort &&
         animation_view->interact_pending);
    if(interact_key) {
        /* Right button reserved for animation activation, so consume */
        consumed = true;
        if(animation_view->interact_callback) {
            animation_view->interact_callback(animation_view->interact_callback_context);
        }
    }

    return consumed;
}

static void bubble_animation_activate(BubbleAnimationView* view, bool force) {
    if(!view || !view->view) return;
    bool activate = true;
    BubbleAnimationViewModel* model = view_get_model(view->view);
    if(model->current == NULL) {
        activate = false;
    } else if(model->freeze_frame) {
        activate = false;
    } else if(model->current->active_frames == 0) {
        activate = false;
    }

    if(model->current != NULL) {
        if(!force) {
            if((model->active_ended_at + model->current->active_cooldown * 1000) >
               furi_get_tick()) {
                activate = false;
            } else if(model->active_shift) {
                activate = false;
            } else if(model->current_frame >= model->current->passive_frames) {
                activate = false;
            }
        }
    }
    view_commit_model(view->view, false);

    if(!activate && !force) {
        return;
    }

    if(ACTIVE_SHIFT > 0) {
        BubbleAnimationViewModel* model = view_get_model(view->view);
        model->active_shift = ACTIVE_SHIFT;
        view_commit_model(view->view, false);
    } else {
        bubble_animation_activate_right_now(view);
    }
}

static void bubble_animation_activate_right_now(BubbleAnimationView* view) {
    if(!view || !view->view) return;

    uint8_t frame_rate = 0;

    BubbleAnimationViewModel* model = view_get_model(view->view);
    if(model->current && (model->current->active_frames > 0) && (!model->freeze_frame)) {
        model->current_frame = model->current->passive_frames;
        model->current_bubble = bubble_animation_pick_bubble(model, true);
        frame_rate = model->current->icon_animation.frame_rate;
    }
    view_commit_model(view->view, true);

    if(frame_rate) {
        furi_timer_start(view->timer, 1000 / frame_rate);
    }
}

static void bubble_animation_next_frame(BubbleAnimationViewModel* model) {
    if(!model || !model->current) {
        return;
    }

    if(model->current_frame < model->current->passive_frames) {
        if(model->current->passive_frames > 0) {
            model->current_frame = (model->current_frame + 1) % model->current->passive_frames;
        } else {
            model->current_frame = 0;
        }
    } else if(model->current->active_frames == 0) {
        model->current_frame = 0;
        model->current_bubble = bubble_animation_pick_bubble(model, false);
        model->active_ended_at = furi_get_tick();
    } else {
        ++model->current_frame;
        model->active_cycle +=
            !((model->current_frame - model->current->passive_frames) %
              model->current->active_frames);
        if(model->active_cycle >= model->current->active_cycles) {
            // switch to passive
            model->active_cycle = 0;
            model->current_frame = 0;
            model->current_bubble = bubble_animation_pick_bubble(model, false);
            model->active_ended_at = furi_get_tick();
        }

        if(model->current_bubble) {
            if(model->current_frame > model->current_bubble->end_frame) {
                model->current_bubble = model->current_bubble->next_bubble;
            }
        }
    }
}

static void bubble_animation_timer_callback(void* context) {
    if(!context) return;
    BubbleAnimationView* view = context;
    bool activate = false;

    BubbleAnimationViewModel* model = view_get_model(view->view);

    if(model->active_shift > 0) {
        activate = (--model->active_shift == 0);
    }

    if(!model->freeze_frame && !activate) {
        bubble_animation_next_frame(model);
    }

    const bool restart = !activate && model->current &&
                         model->current->icon_animation.frame_rate > 0;

    view_commit_model(view->view, !activate);

    if(activate) {
        bubble_animation_activate_right_now(view);
    } else if(!restart) {
        furi_timer_stop(view->timer);
    }
}

/* always freeze first passive frame, because
 * animation is always activated at unfreezing and played
 * passive frame first, and 2 frames after - active
 */
static Icon* bubble_animation_clone_first_frame(const Icon* icon_orig) {
    if(!icon_orig || !icon_orig->frames || icon_orig->frame_count == 0 ||
       !icon_orig->frames[0]) return NULL;

    Icon* icon_clone = malloc(sizeof(Icon));
    if(!icon_clone) return NULL;
    memcpy(icon_clone, icon_orig, sizeof(Icon));

    icon_clone->frames = malloc(sizeof(uint8_t*));
    /* icon bitmap can be either compressed or not. It is compressed if
     * compressed size is less than original, so max size for bitmap is
     * uncompressed (width * height) + 1 byte (in uncompressed case)
     * for compressed header
     */
    size_t max_bitmap_size = ROUND_UP_TO(icon_orig->width, 8) * icon_orig->height + 1;
    void* bitmap = malloc(max_bitmap_size);
    if(!icon_clone->frames || !bitmap) {
        free(icon_clone->frames);
        free(bitmap);
        free(icon_clone);
        return NULL;
    }
    FURI_CONST_ASSIGN_PTR(icon_clone->frames[0], bitmap);
    memcpy((void*)icon_clone->frames[0], icon_orig->frames[0], max_bitmap_size);
    FURI_CONST_ASSIGN(icon_clone->frame_count, 1);

    return icon_clone;
}

static void bubble_animation_release_frame(Icon** icon) {
    if(!icon || !*icon) return;

    free((void*)(*icon)->frames[0]);
    free((void*)(*icon)->frames);
    free(*icon);
    *icon = NULL;
}

static void bubble_animation_enter(void* context) {
    if(!context) return;
    BubbleAnimationView* view = context;
    bubble_animation_activate(view, false);

    BubbleAnimationViewModel* model = view_get_model(view->view);
    uint8_t frame_rate = 0;
    if(model->current != NULL) {
        frame_rate = model->current->icon_animation.frame_rate;
    }
    view_commit_model(view->view, false);

    if(frame_rate) {
        furi_timer_start(view->timer, 1000 / frame_rate);
    }
}

static void bubble_animation_exit(void* context) {
    if(!context) return;
    BubbleAnimationView* view = context;
    if(!view->timer) return;
    furi_timer_stop(view->timer);
}

BubbleAnimationView* bubble_animation_view_alloc(void) {
    BubbleAnimationView* view = malloc(sizeof(BubbleAnimationView));
    view->view = view_alloc();
    view->interact_callback = NULL;
    view->interact_pending = false;
    view->timer = furi_timer_alloc(bubble_animation_timer_callback, FuriTimerTypePeriodic, view);

    view_allocate_model(view->view, ViewModelTypeLocking, sizeof(BubbleAnimationViewModel));
    view_set_context(view->view, view);
    view_set_draw_callback(view->view, bubble_animation_draw_callback);
    view_set_input_callback(view->view, bubble_animation_input_callback);
    view_set_enter_callback(view->view, bubble_animation_enter);
    view_set_exit_callback(view->view, bubble_animation_exit);

    return view;
}

void bubble_animation_view_free(BubbleAnimationView* view) {
    if(!view) return;

    if(view->timer) furi_timer_free(view->timer);
    if(view->view) {
        view_set_draw_callback(view->view, NULL);
        view_set_input_callback(view->view, NULL);
        view_set_context(view->view, NULL);
        view_free(view->view);
    }
    view->view = NULL;
    free(view);
}

void bubble_animation_view_set_interact_callback(
    BubbleAnimationView* view,
    BubbleAnimationInteractCallback callback,
    void* context) {
    if(!view) return;

    view->interact_callback_context = context;
    view->interact_callback = callback;
}

void bubble_animation_view_set_animation(
    BubbleAnimationView* view,
    const BubbleAnimation* new_animation) {
    if(!view || !new_animation || !new_animation->icon_animation.frames ||
       new_animation->icon_animation.frame_count == 0) return;

    BubbleAnimationViewModel* model = view_get_model(view->view);
    if(!model) {
        view_commit_model(view->view, false);
        return;
    }
    model->current = new_animation;

    model->active_ended_at = furi_get_tick() - (model->current->active_cooldown * 1000);
    model->active_bubbles = 0;
    model->passive_bubbles = 0;
    if(new_animation->frame_bubble_sequences) {
        for(int i = 0; i < new_animation->frame_bubble_sequences_count; ++i) {
            if(!new_animation->frame_bubble_sequences[i]) continue;
            if(new_animation->frame_bubble_sequences[i]->start_frame <
               new_animation->passive_frames) {
                ++model->passive_bubbles;
            } else {
                ++model->active_bubbles;
            }
        }
    }

    /* select bubble sequence */
    model->current_bubble = bubble_animation_pick_bubble(model, false);
    model->current_frame = 0;
    model->active_cycle = 0;
    const uint8_t frame_rate = new_animation->icon_animation.frame_rate;
    view_commit_model(view->view, true);

    furi_timer_stop(view->timer);
    if(frame_rate) furi_timer_start(view->timer, 1000 / frame_rate);
}

void bubble_animation_freeze(BubbleAnimationView* view) {
    if(!view) return;

    BubbleAnimationViewModel* model = view_get_model(view->view);
    if(!model || !model->current) {
        view_commit_model(view->view, false);
        furi_timer_stop(view->timer);
        return;
    }
    Icon* frozen =
        model->freeze_frame ? NULL : bubble_animation_clone_first_frame(&model->current->icon_animation);
    if(frozen) {
        model->freeze_frame = frozen;
    }
    /* current is dropped in BOTH cases: the caller frees the BubbleAnimation
     * right after this returns, so keeping the pointer would dangle. On OOM
     * (clone failed) the view draws nothing until load_and_continue selects
     * a fresh idle animation. */
    model->current = NULL;
    view_commit_model(view->view, false);
    furi_timer_stop(view->timer);
}

void bubble_animation_unfreeze(BubbleAnimationView* view) {
    if(!view) return;
    uint8_t frame_rate;

    BubbleAnimationViewModel* model = view_get_model(view->view);
    if(model->freeze_frame) {
        bubble_animation_release_frame(&model->freeze_frame);
    }
    /* frame_rate 0 when freeze ran under OOM and never captured an
     * animation — no timer is restarted and load_and_continue immediately
     * selects a new idle. */
    frame_rate = 0;
    if(model->current) {
        frame_rate = model->current->icon_animation.frame_rate;
    }
    view_commit_model(view->view, true);

    furi_timer_stop(view->timer);
    if(frame_rate) furi_timer_start(view->timer, 1000 / frame_rate);
    bubble_animation_activate(view, false);
}

View* bubble_animation_get_view(BubbleAnimationView* view) {
    if(!view) return NULL;

    return view->view;
}

void bubble_animation_view_set_interact_pending(BubbleAnimationView* view, bool pending) {
    if(!view) return;
    view->interact_pending = pending;
}
