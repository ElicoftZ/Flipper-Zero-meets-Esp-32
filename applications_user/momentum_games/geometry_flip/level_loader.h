#pragma once
#include "constants.h"
#include "obstacles.h"

// Function prototypes for level loading
bool geometry_dash_load_level_from_file(GeometryDashApp* app, const char* filename);
void geometry_dash_free_level_files(LevelFileArray_t* level_files);
void geometry_dash_scan_level_files(GeometryDashApp* app);
void geometry_dash_reset_game(GeometryDashApp* app);