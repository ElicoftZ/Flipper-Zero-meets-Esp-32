#pragma once
#include "constants.h"

// Function prototypes for player management
void geometry_dash_player_init(PlayerState* player);
void geometry_dash_player_update(PlayerState* player, uint32_t dt_ms, bool input_pressed, GameState state);
void geometry_dash_player_handle_input(PlayerState* player, bool input_pressed);
void geometry_dash_player_reset(PlayerState* player);