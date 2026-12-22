#include "streaming_storage.h"

#include <string.h>
#include <stdio.h>

#define TAG STREAMING_TAG

static char storage_lower(char c) {
    if(c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c;
}

static bool storage_ends_with_ci(const char* name, const char* suffix) {
    size_t nl = strlen(name);
    size_t sl = strlen(suffix);
    if(nl < sl) return false;
    const char* tail = name + (nl - sl);
    for(size_t i = 0; i < sl; i++) {
        if(storage_lower(tail[i]) != storage_lower(suffix[i])) return false;
    }
    return true;
}

static int storage_name_cmp(const char* a, const char* b) {
    while(*a && *b) {
        char ca = storage_lower(*a);
        char cb = storage_lower(*b);
        if(ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        a++;
        b++;
    }
    return (int)(unsigned char)storage_lower(*a) - (int)(unsigned char)storage_lower(*b);
}

static void storage_sort(StreamingEntry* entries, size_t count) {
    /* Insertion sort: N is capped at STREAMING_BROWSER_MAX (64). */
    for(size_t i = 1; i < count; i++) {
        StreamingEntry key = entries[i];
        size_t j = i;
        while(j > 0) {
            const StreamingEntry* prev = &entries[j - 1];
            bool prev_before =
                (prev->is_dir && !key.is_dir) ||
                ((prev->is_dir == key.is_dir) && storage_name_cmp(prev->name, key.name) <= 0);
            if(prev_before) break;
            entries[j] = entries[j - 1];
            j--;
        }
        entries[j] = key;
    }
}

bool streaming_storage_kind_of(const char* name, StreamingKind* kind) {
    if(!name) return false;
    if(storage_ends_with_ci(name, ".mp3")) {
        if(kind) *kind = StreamingKindAudio;
        return true;
    }
    if(storage_ends_with_ci(name, ".mp4")) {
        if(kind) *kind = StreamingKindVideo;
        return true;
    }
    return false;
}

int streaming_storage_scan(
    Storage* storage,
    const char* dir,
    StreamingEntry* entries,
    size_t max) {
    if(!storage || !dir || !entries || max == 0) return -1;

    File* file = storage_file_alloc(storage);
    if(!storage_dir_open(file, dir)) {
        storage_file_free(file);
        return -1;
    }

    size_t count = 0;
    char name[STREAMING_NAME_MAX];
    FileInfo info;
    while(count < max && storage_dir_read(file, &info, name, sizeof(name))) {
        if(name[0] == '\0') continue;
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;

        StreamingEntry* e = &entries[count];
        memset(e, 0, sizeof(*e));
        if(info.flags & FSF_DIRECTORY) {
            e->is_dir = true;
            e->kind = StreamingKindAudio;
        } else {
            if(!streaming_storage_kind_of(name, &e->kind)) continue;
        }
        snprintf(e->name, sizeof(e->name), "%s", name);
        count++;
    }

    storage_dir_close(file);
    storage_file_free(file);

    storage_sort(entries, count);
    return (int)count;
}

bool streaming_storage_is_root(const char* dir) {
    return dir && strcmp(dir, STREAMING_ROOT) == 0;
}

bool streaming_storage_join(
    const char* dir,
    const char* name,
    char* out,
    size_t out_size) {
    if(!dir || !out || out_size == 0) return false;
    if(!name || name[0] == '\0') {
        snprintf(out, out_size, "%s", dir);
        return true;
    }
    size_t len = strlen(dir);
    if(len > 0 && dir[len - 1] == '/') {
        snprintf(out, out_size, "%s%s", dir, name);
    } else {
        snprintf(out, out_size, "%s/%s", dir, name);
    }
    return true;
}

bool streaming_storage_parent(const char* dir, char* out, size_t out_size) {
    if(!dir || !out || out_size == 0) return false;
    if(streaming_storage_is_root(dir) || strcmp(dir, "/") == 0) {
        snprintf(out, out_size, "%s", STREAMING_ROOT);
        return true;
    }
    const char* slash = strrchr(dir, '/');
    if(!slash || slash == dir) {
        snprintf(out, out_size, "%s", STREAMING_ROOT);
        return true;
    }
    size_t len = (size_t)(slash - dir);
    if(len >= out_size) len = out_size - 1;
    memcpy(out, dir, len);
    out[len] = '\0';
    if(strcmp(out, "/ext") == 0 || out[0] == '\0') {
        snprintf(out, out_size, "%s", STREAMING_ROOT);
    }
    return true;
}

void streaming_queue_build(
    StreamingQueue* queue,
    const char* dir,
    const StreamingEntry* entries,
    size_t entry_count,
    const char* selected_name) {
    if(!queue) return;
    memset(queue, 0, sizeof(*queue));
    if(dir) snprintf(queue->dir, sizeof(queue->dir), "%s", dir);

    uint8_t current = 0;
    bool found = false;
    for(size_t i = 0; i < entry_count && queue->count < STREAMING_QUEUE_MAX; i++) {
        const StreamingEntry* e = &entries[i];
        if(e->is_dir) continue;
        if(e->kind != StreamingKindAudio && e->kind != StreamingKindVideo) continue;
        snprintf(
            queue->names[queue->count],
            sizeof(queue->names[queue->count]),
            "%s",
            e->name);
        if(selected_name && strcmp(e->name, selected_name) == 0 && !found) {
            current = queue->count;
            found = true;
        }
        queue->count++;
    }
    queue->current = found && queue->count > 0 ? current : 0;
}

bool streaming_queue_path(
    const StreamingQueue* queue,
    uint8_t index,
    char* out,
    size_t out_size) {
    if(!queue || index >= queue->count) return false;
    return streaming_storage_join(queue->dir, queue->names[index], out, out_size);
}
