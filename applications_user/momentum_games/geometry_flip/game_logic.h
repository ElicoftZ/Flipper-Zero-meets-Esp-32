#pragma once
#include "constants.h"
#include "player.h"
#include "obstacles.h"

// Function prototypes for game logic
void geometry_dash_process_game_logic(GeometryDashApp* app, uint32_t dt_ms);
bool geometry_dash_check_collision(GeometryDashApp* app, float scroll_offset);