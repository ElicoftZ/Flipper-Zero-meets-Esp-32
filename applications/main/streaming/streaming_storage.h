#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include <storage/storage.h>
#include "streaming.h"

/* SD-card browser helpers for the Streaming app: list folders and .mp3 /
 * .mp4 files, navigate paths and build the folder playback queue. Entries
 * and queue are fixed-size arrays owned by the app (heap allocated once at
 * app open, freed at exit). */

/* Scan dir non-recursively into entries (folders first, then names). Returns
 * the number of entries, or -1 when the directory could not be opened (no SD
 * card or a removed folder). */
int streaming_storage_scan(
    Storage* storage,
    const char* dir,
    StreamingEntry* entries,
    size_t max);

bool streaming_storage_join(
    const char* dir,
    const char* name,
    char* out,
    size_t out_size);

bool streaming_storage_parent(const char* dir, char* out, size_t out_size);

bool streaming_storage_is_root(const char* dir);

bool streaming_storage_kind_of(const char* name, StreamingKind* kind);

/* Build the queue from the media entries of the current folder, marking
 * selected_name as the current track (index 0 when it is not found). */
void streaming_queue_build(
    StreamingQueue* queue,
    const char* dir,
    const StreamingEntry* entries,
    size_t entry_count,
    const char* selected_name);

bool streaming_queue_path(
    const StreamingQueue* queue,
    uint8_t index,
    char* out,
    size_t out_size);
