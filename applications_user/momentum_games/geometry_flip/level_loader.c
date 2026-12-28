#include "level_loader.h"
#include <furi.h>
#include <storage/storage.h>
#include <toolbox/stream/file_stream.h>
#include <string.h>
#include <stdlib.h>

#define BUILTIN_DEMO_LEVEL_NAME "Demo Level.gflvl"

static const char* const k_builtin_demo_lines[] = {
    "1,5,0",   "1,6,0",   "2,8,0",   "b,10,0,15", "2,25,0",  "w,30,0,8",
    "2,30,8",  "b,35,0,5", "6,37,0", "b,40,0,3",  "b,45,1,3", "b,50,0,2",
    "8,51,1",  "b,55,2,2", "7,60,0", "b,65,0,3",  "3,66,1",   "2,70,0",
    "6,75,0",  "b,80,0,3", "9,81,1", "b,85,2,2",  "7,90,0",   "b,95,0,5",
    "2,100,0",
};

static void parse_level_line(GeometryDashApp* app, const char* raw_line, int* index, int* max_x) {
    if(!app || !raw_line || !index || !max_x || !app->current_level.obstacles ||
       *index >= app->current_level.obstacle_cap)
        return;
    if(raw_line[0] == '\0' || raw_line[0] == '#' || raw_line[0] == '\n' || raw_line[0] == '\r') {
        return;
    }

    char line_buf[96];
    strncpy(line_buf, raw_line, sizeof(line_buf) - 1);
    line_buf[sizeof(line_buf) - 1] = '\0';

    char command_char = line_buf[0];
    char* commas[4] = {0};
    int comma_count = 0;
    char* temp = strchr(line_buf, ',');
    while(temp && comma_count < 3) {
        commas[comma_count++] = temp;
        temp = strchr(temp + 1, ',');
    }

    if(comma_count < 2) return;

    *commas[0] = '\0';
    *commas[1] = '\0';

    int x = geometry_dash_safe_atoi(commas[0] + 1);
    int y = geometry_dash_safe_atoi(commas[1] + 1);
    int length_or_height = 1;
    if(comma_count >= 3) {
        *commas[2] = '\0';
        length_or_height = geometry_dash_safe_atoi(commas[2] + 1);
    }

    if(length_or_height < 1) length_or_height = 1;
    if(length_or_height > 100) length_or_height = 100;

    if(command_char == 'b' || command_char == 'w') {
        Obstacle* obs = &app->current_level.obstacles[*index];
        obs->type = ObstacleTypeBlock;
        obs->grid_x = x;
        obs->grid_y = y;
        obs->length = length_or_height;
        (*index)++;
        int last_x = x + length_or_height - 1;
        if(last_x > *max_x) *max_x = last_x;
    } else {
        ObstacleType type = geometry_dash_char_to_obstacle_type(command_char);
        if(type != ObstacleTypeNone) {
            Obstacle* obs = &app->current_level.obstacles[*index];
            obs->type = type;
            obs->grid_x = x;
            obs->grid_y = y;
            obs->length = 1;
            (*index)++;
            if(x > *max_x) *max_x = x;
        }
    }
}

static void finish_loaded_level(
    GeometryDashApp* app,
    const char* filename,
    int index,
    int max_x) {
    app->current_level.length = index;
    app->current_level.max_grid_x = max_x + 10;
    if(filename) {
        strncpy(app->current_level.name, filename, sizeof(app->current_level.name) - 1);
        app->current_level.name[sizeof(app->current_level.name) - 1] = '\0';
        char* dot = strrchr(app->current_level.name, '.');
        if(dot) *dot = '\0';
    }
}

bool geometry_dash_load_level_from_file(GeometryDashApp* app, const char* filename) {
    if(!app || !filename) {
        FURI_LOG_E(TAG, "Invalid arguments to geometry_dash_load_level_from_file");
        return false;
    }

    if(strcmp(filename, BUILTIN_DEMO_LEVEL_NAME) == 0) {
        int index = 0;
        int max_x = 0;
        for(size_t i = 0; i < COUNT_OF(k_builtin_demo_lines); i++) {
            parse_level_line(app, k_builtin_demo_lines[i], &index, &max_x);
        }
        finish_loaded_level(app, filename, index, max_x);
        return true;
    }

    Storage* storage = furi_record_open(RECORD_STORAGE);
    if(!storage) {
        FURI_LOG_E(TAG, "Failed to open storage record");
        return false;
    }

    Stream* stream = file_stream_alloc(storage);
    if(!stream) {
        FURI_LOG_E(TAG, "Failed to allocate file stream");
        furi_record_close(RECORD_STORAGE);
        return false;
    }

    FURI_LOG_I(TAG, "Loading level: %s", filename);
    char full_path[256];
    int written = snprintf(full_path, sizeof(full_path), "%s/%s", GD_APP_DATA_PATH, filename);
    if(written < 0 || written >= (int)sizeof(full_path)) {
        FURI_LOG_E(TAG, "Path too long for level file: %s", filename);
        file_stream_close(stream);
        stream_free(stream);
        furi_record_close(RECORD_STORAGE);
        return false;
    }

    bool success = false;

    if(file_stream_open(stream, full_path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        FuriString* line = furi_string_alloc();
        if(!line) {
            FURI_LOG_E(TAG, "Failed to allocate FuriString");
            file_stream_close(stream);
            stream_free(stream);
            furi_record_close(RECORD_STORAGE);
            return false;
        }

        int index = 0;
        int max_x = 0;

        while(stream_read_line(stream, line) && index < app->current_level.obstacle_cap) {
            parse_level_line(app, furi_string_get_cstr(line), &index, &max_x);
        }

        finish_loaded_level(app, filename, index, max_x);

        furi_string_free(line);
        success = true;
        FURI_LOG_I(TAG, "Loaded level: %s (%d obstacles, max_x=%d)", filename, index, max_x);
    } else {
        FURI_LOG_E(TAG, "Failed to open level file: %s", full_path);
    }

    file_stream_close(stream);
    stream_free(stream);
    furi_record_close(RECORD_STORAGE);

    return success;
}

void geometry_dash_free_level_files(LevelFileArray_t* level_files) {
    if (!level_files) return;
    for(size_t i = 0; i < LevelFileArray_size(*level_files); i++) {
        char** filename_ptr = LevelFileArray_get(*level_files, i);
        if(filename_ptr) {
            free(*filename_ptr);
        }
    }
    LevelFileArray_clear(*level_files);
}

void geometry_dash_scan_level_files(GeometryDashApp* app) {
    if(!app) {
        FURI_LOG_E(TAG, "Invalid app pointer in geometry_dash_scan_level_files");
        return;
    }

    geometry_dash_free_level_files(&app->level_files);
    LevelFileArray_init(app->level_files);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    if(storage) {
        File* dir = storage_file_alloc(storage);
        if(dir) {
            if(storage_dir_open(dir, GD_APP_DATA_PATH)) {
                FileInfo fileinfo;
                char name[256];
                while(storage_dir_read(dir, &fileinfo, name, sizeof(name))) {
                    if(!(fileinfo.flags & FSF_DIRECTORY)) {
                        const char* dot = strrchr(name, '.');
                        if(dot && strcmp(dot, ".gflvl") == 0) {
                            char* name_copy = strdup(name);
                            if(name_copy) {
                                LevelFileArray_push_back(app->level_files, name_copy);
                            } else {
                                FURI_LOG_E(TAG, "Failed to allocate memory for filename: %s", name);
                            }
                        }
                    }
                }
                storage_dir_close(dir);
            }
            storage_file_free(dir);
        }
        furi_record_close(RECORD_STORAGE);
    }

    if(LevelFileArray_size(app->level_files) == 0) {
        char* builtin_copy = strdup(BUILTIN_DEMO_LEVEL_NAME);
        if(builtin_copy) {
            LevelFileArray_push_back(app->level_files, builtin_copy);
        }
    }

    FURI_LOG_I(TAG, "Found %zu level files", LevelFileArray_size(app->level_files));
}

void geometry_dash_reset_game(GeometryDashApp* app) {
    if (!app) return; // Добавлена проверка на NULL
    app->player.player_mode = PlayerModeCube;
    app->player.gravity_dir = GravityDirectionDown;
    app->player.cube_y = GROUND_Y - CUBE_SIZE;
    app->player.cube_velocity_y = 0.0f;
    app->scroll_offset = 0.0f;
    app->player.is_on_ground = true;
    app->input_pressed = false;
    app->player.ground_lost_time = furi_get_tick();
    app->last_tick = furi_get_tick();
    app->player.ball_flip_timer = 0;
    app->state = GameStatePlaying;
    FURI_LOG_I(TAG, "Game reset complete");
}