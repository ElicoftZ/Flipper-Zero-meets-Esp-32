#pragma once
#include "constants.h"
#include "player.h"

// Function prototypes for rendering
void geometry_dash_render_callback(Canvas* canvas, void* ctx);
void geometry_dash_draw_cube(Canvas* canvas, float y);
void geometry_dash_draw_ship(Canvas* canvas, float y, GravityDirection gravity_dir);
void geometry_dash_draw_ball(Canvas* canvas, float y);
void geometry_dash_draw_ufo(Canvas* canvas, float y);
void geometry_dash_draw_vertical_special_object(Canvas* canvas, int screen_x, int base_grid_y, ObstacleType type);
void geometry_dash_draw_filled_spike(Canvas* canvas, int screen_x, int screen_y, ObstacleType type);
void geometry_dash_draw_obstacle(Canvas* canvas, int screen_x, int grid_y, ObstacleType type);
void geometry_dash_draw_ground(Canvas* canvas);
void geometry_dash_draw_player(GeometryDashApp* app, Canvas* canvas);
void geometry_dash_draw_ui(Canvas* canvas, GeometryDashApp* app);
void geometry_dash_draw_game_scene(Canvas* canvas, GeometryDashApp* app);