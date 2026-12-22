#pragma once

#include <stdbool.h>
#include "streaming.h"

/* Cast UI for the Streaming app: WiFi pick/connect, discovery list and the
 * cast player (play/pause/stop). All state lives in this module; the app
 * routes input/render/tick while app->view == StreamingViewCast.
 *
 * Entry: streaming_cast_ui_start() from the browser (Hold OK on a file).
 * Exit:  Back from the cast player/notice returns to the browser and releases
 *        the cast, sockets and WiFi (streaming_cast_ui_deinit() on app exit). */

bool streaming_cast_ui_start(StreamingApp* app);
bool streaming_cast_ui_handle_input(StreamingApp* app, const InputEvent* in);
bool streaming_cast_ui_tick(StreamingApp* app);
void streaming_cast_ui_render(Canvas* canvas, StreamingApp* app);
void streaming_cast_ui_deinit(StreamingApp* app);
