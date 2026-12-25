#include "lora_app.h"
#include "lora_ui.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_memory.h>
#include <furi_hal_version.h>

#include <dialogs/dialogs.h>
#include <storage/storage.h>
#include <btshim/btshim.h>
#include "wlan_app/wlan_hal.h"

#include <esp_heap_caps.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "Meshtasic"

#define LORA_INPUT_QUEUE_DEPTH 16
#define LORA_LOOP_WAIT_MS      100
#define LORA_UI_LIVE_MS        500

/* ------------------------------------------------------------------------- */
/* Chat history on the SD card                                               */
/* ------------------------------------------------------------------------- */

#define LORA_HISTORY_DIR      "/ext/apps_data/meshtasic"
#define LORA_HISTORY_PATH     "/ext/apps_data/meshtasic/messages.txt"
#define LORA_HISTORY_TMP_PATH "/ext/apps_data/meshtasic/messages.tmp"
#define LORA_HISTORY_MAX      (32 * 1024)
#define LORA_HISTORY_LINE_MAX 320
#define LORA_HISTORY_LOAD_BUF 384

/* One message record per line:
 *   <dst>\t<own>\t<beacon>\t<src>\t<id>\t<hops>\t<rssi>\t<snr>\t<callsign>\t<text>
 * and one ack record when an ACK or routing error updates an own message:
 *   A\t<dst>\t<id>\t<error>
 * Callsign and text escape backslash, tab, carriage return and newline. */
static size_t lora_history_escape(const char* text, char* out, size_t out_size) {
    if(!out || out_size == 0) return 0;
    if(!text) text = "";
    size_t pos = 0;
    for(const char* p = text; *p; p++) {
        const char c = *p;
        if(c == '\\' || c == '\t' || c == '\n' || c == '\r') {
            if(pos + 2 >= out_size) break;
            out[pos++] = '\\';
            out[pos++] = (c == '\\') ? '\\' : (c == '\t' ? 't' : (c == '\n' ? 'n' : 'r'));
        } else {
            if(pos + 1 >= out_size) break;
            out[pos++] = c;
        }
    }
    out[pos] = '\0';
    return pos;
}

static void lora_history_unescape(const char* text, char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    size_t pos = 0;
    if(text) {
        for(const char* p = text; *p && pos + 1 < out_size; p++) {
            if(*p == '\\' && p[1]) {
                p++;
                switch(*p) {
                case 't':
                    out[pos++] = '\t';
                    break;
                case 'n':
                    out[pos++] = '\n';
                    break;
                case 'r':
                    out[pos++] = '\r';
                    break;
                case '\\':
                    out[pos++] = '\\';
                    break;
                default:
                    out[pos++] = *p;
                    break;
                }
            } else {
                out[pos++] = *p;
            }
        }
    }
    out[pos] = '\0';
}

static size_t lora_history_format_message(char* out, size_t out_size, const LoraLogEntry* entry) {
    if(!out || out_size == 0 || !entry) return 0;
    const int written = snprintf(
        out,
        out_size,
        "%lu\t%u\t%u\t%lu\t%lu\t%u\t%d\t%d\t",
        (unsigned long)entry->dst,
        entry->own ? 1u : 0u,
        entry->beacon ? 1u : 0u,
        (unsigned long)entry->src,
        (unsigned long)entry->id,
        (unsigned)entry->hops,
        (int)entry->rssi,
        (int)entry->snr);
    if(written < 0 || (size_t)written >= out_size) return 0;
    size_t pos = (size_t)written;
    pos += lora_history_escape(entry->callsign, out + pos, out_size - pos);
    if(pos + 2 > out_size) return 0;
    out[pos++] = '\t';
    pos += lora_history_escape(entry->text, out + pos, out_size - pos);
    if(pos + 2 > out_size) return 0;
    out[pos++] = '\n';
    out[pos] = '\0';
    return pos;
}

static size_t lora_history_format_ack(
    char* out,
    size_t out_size,
    uint32_t dst,
    uint32_t id,
    uint8_t error) {
    if(!out || out_size == 0) return 0;
    const int written = snprintf(
        out, out_size, "A\t%lu\t%lu\t%u\n", (unsigned long)dst, (unsigned long)id, (unsigned)error);
    if(written < 0 || (size_t)written >= out_size) return 0;
    return (size_t)written;
}

/* Rewrite the most recent entries into a temp file in the same folder and
 * replace the log with it. Caller holds app->lock (or is loading). */
static bool lora_history_trim(LoraApp* app, Storage* storage) {
    if(!app || !storage) return false;
    File* file = storage_file_alloc(storage);
    bool ok = false;
    if(storage_file_open(file, LORA_HISTORY_TMP_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        ok = true;
        char line[LORA_HISTORY_LINE_MAX];
        const uint8_t count = app->log_count;
        const uint8_t tail =
            (uint8_t)((app->log_head + LORA_LOG_COUNT - count) % LORA_LOG_COUNT);
        for(uint8_t i = 0; i < count && ok; i++) {
            const LoraLogEntry* entry = &app->log[(tail + i) % LORA_LOG_COUNT];
            if(!entry->used) continue;
            size_t length = lora_history_format_message(line, sizeof(line), entry);
            if(length == 0 || storage_file_write(file, line, length) != length) {
                ok = false;
                break;
            }
            if(entry->own && entry->ack) {
                length = lora_history_format_ack(
                    line, sizeof(line), entry->dst, entry->id, entry->ack_error);
                if(length == 0 || storage_file_write(file, line, length) != length) {
                    ok = false;
                    break;
                }
            }
        }
        if(ok && !storage_file_sync(file)) ok = false;
        storage_file_close(file);
    }
    storage_file_free(file);

    if(!ok) {
        FURI_LOG_W(TAG, "history: trim write failed");
        storage_common_remove(storage, LORA_HISTORY_TMP_PATH);
        return false;
    }

    const FS_Error error =
        storage_common_rename(storage, LORA_HISTORY_TMP_PATH, LORA_HISTORY_PATH);
    if(error != FSE_OK) {
        FURI_LOG_W(TAG, "history: trim replace failed (%d)", (int)error);
        storage_common_remove(storage, LORA_HISTORY_TMP_PATH);
        return false;
    }
    return true;
}

/* Append one record. Failures are logged as a notice and never stop chat. */
static void lora_history_append_line(LoraApp* app, const char* line, size_t length) {
    if(!app || !line || length == 0) return;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool written = false;
    uint64_t size = 0;
    if(storage_file_open(file, LORA_HISTORY_PATH, FSAM_WRITE, FSOM_OPEN_APPEND)) {
        const size_t result = storage_file_write(file, line, length);
        if(result == length) {
            written = true;
            size = storage_file_size(file);
        } else {
            FURI_LOG_W(
                TAG, "history: write failed (%u/%u)", (unsigned)result, (unsigned)length);
        }
        storage_file_close(file);
    } else {
        FURI_LOG_W(TAG, "history: open failed");
    }
    storage_file_free(file);

    if(written && size > LORA_HISTORY_MAX) lora_history_trim(app, storage);
    furi_record_close(RECORD_STORAGE);
}

static void lora_history_append_message(LoraApp* app, const LoraLogEntry* entry) {
    char line[LORA_HISTORY_LINE_MAX];
    const size_t length = lora_history_format_message(line, sizeof(line), entry);
    if(length) lora_history_append_line(app, line, length);
}

static void lora_history_append_ack(LoraApp* app, uint32_t dst, uint32_t id, uint8_t error) {
    char line[LORA_HISTORY_LINE_MAX];
    const size_t length = lora_history_format_ack(line, sizeof(line), dst, id, error);
    if(length) lora_history_append_line(app, line, length);
}

static bool lora_history_parse_ulong(const char* text, unsigned long* out) {
    if(!text || !*text || !out) return false;
    char* end = NULL;
    const unsigned long value = strtoul(text, &end, 10);
    if(end == text || *end != '\0') return false;
    *out = value;
    return true;
}

static bool lora_history_parse_long(const char* text, long* out) {
    if(!text || !*text || !out) return false;
    char* end = NULL;
    const long value = strtol(text, &end, 10);
    if(end == text || *end != '\0') return false;
    *out = value;
    return true;
}

static uint8_t lora_history_split(char* line, char** fields, uint8_t max_fields) {
    if(!line || !fields || max_fields == 0) return 0;
    uint8_t count = 0;
    char* p = line;
    fields[count++] = p;
    while(*p) {
        if(*p == '\t') {
            *p = '\0';
            if(count >= max_fields) return 0;
            fields[count++] = p + 1;
        }
        p++;
    }
    return count;
}

static void lora_history_parse_message(LoraApp* app, char* line) {
    char* fields[10];
    if(lora_history_split(line, fields, 10) != 10) return;

    unsigned long dst = 0;
    unsigned long own = 0;
    unsigned long beacon = 0;
    unsigned long src = 0;
    unsigned long id = 0;
    unsigned long hops = 0;
    long rssi = 0;
    long snr = 0;
    if(!lora_history_parse_ulong(fields[0], &dst) ||
       !lora_history_parse_ulong(fields[1], &own) ||
       !lora_history_parse_ulong(fields[2], &beacon) ||
       !lora_history_parse_ulong(fields[3], &src) ||
       !lora_history_parse_ulong(fields[4], &id) ||
       !lora_history_parse_ulong(fields[5], &hops) ||
       !lora_history_parse_long(fields[6], &rssi) ||
       !lora_history_parse_long(fields[7], &snr)) {
        return;
    }
    if(hops > 255 || rssi < -32768 || rssi > 32767 || snr < -128 || snr > 127) return;

    LoraLogEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.used = true;
    entry.own = own != 0;
    entry.beacon = beacon != 0;
    entry.dst = dst ? (uint32_t)dst : LORA_MT_BROADCAST;
    entry.src = (uint32_t)src;
    entry.id = (uint32_t)id;
    entry.hops = (uint8_t)hops;
    entry.rssi = (int16_t)rssi;
    entry.snr = (int8_t)snr;
    entry.tick = furi_get_tick();
    lora_history_unescape(fields[8], entry.callsign, sizeof(entry.callsign));
    lora_history_unescape(fields[9], entry.text, sizeof(entry.text));
    /* An own message still waiting when the app closed has no ACK record
     * (and the radio no longer knows it): show it as sent after reload. */
    if(entry.own && entry.id != 0) entry.ack = 1;

    app->log[app->log_head] = entry;
    app->log_head = (uint8_t)((app->log_head + 1) % LORA_LOG_COUNT);
    if(app->log_count < LORA_LOG_COUNT) app->log_count++;
}

static void lora_history_parse_ack(LoraApp* app, char* line) {
    char* fields[5];
    if(lora_history_split(line, fields, 5) != 5) return;
    if(strcmp(fields[0], "A") != 0) return;

    unsigned long dst = 0;
    unsigned long id = 0;
    unsigned long error_value = 0;
    if(!lora_history_parse_ulong(fields[1], &dst) ||
       !lora_history_parse_ulong(fields[2], &id) ||
       !lora_history_parse_ulong(fields[3], &error_value)) {
        return;
    }
    if(id == 0 || error_value > 255) return;

    for(uint8_t i = 0; i < LORA_LOG_COUNT; i++) {
        LoraLogEntry* entry = &app->log[i];
        if(!entry->used || !entry->own) continue;
        if(entry->dst != (uint32_t)dst || entry->id != (uint32_t)id) continue;
        entry->ack = error_value == LORA_MT_ROUTING_NONE ? 1 : 2;
        entry->ack_error = (uint8_t)error_value;
        break;
    }
}

static void lora_history_parse_line(LoraApp* app, char* line) {
    if(!line || line[0] == '\0') return;
    if(line[0] == 'A' && line[1] == '\t') {
        lora_history_parse_ack(app, line);
    } else {
        lora_history_parse_message(app, line);
    }
}

/* Stream the saved log through a small temporary buffer so the 24-entry
 * ring ends up with the newest records; ack records are applied as they
 * are read. Missing, empty or unreadable files leave a fresh log. */
static void lora_app_history_load(LoraApp* app) {
    if(!app) return;
    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(storage, LORA_HISTORY_DIR);

    char* buffer = malloc(LORA_HISTORY_LOAD_BUF);
    if(!buffer) {
        FURI_LOG_W(TAG, "history: no load buffer");
        furi_record_close(RECORD_STORAGE);
        return;
    }

    uint64_t size = 0;
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, LORA_HISTORY_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        size = storage_file_size(file);

        size_t used = 0;
        bool dropping = false;
        for(;;) {
            if(!dropping && used + 1 >= LORA_HISTORY_LOAD_BUF) {
                used = 0;
                dropping = true;
            }
            const size_t space = LORA_HISTORY_LOAD_BUF - 1 - used;
            const size_t read = storage_file_read(file, buffer + used, space);
            if(read == 0) break;
            used += read;
            buffer[used] = '\0';

            size_t start = 0;
            while(start < used) {
                char* newline = memchr(buffer + start, '\n', used - start);
                if(!newline) break;
                const size_t offset = (size_t)(newline - buffer);
                *newline = '\0';
                if(!dropping) {
                    char* line = buffer + start;
                    const size_t length = offset - start;
                    if(length > 0 && line[length - 1] == '\r') line[length - 1] = '\0';
                    lora_history_parse_line(app, line);
                }
                dropping = false;
                start = offset + 1;
            }
            if(start > 0) {
                const size_t remaining = used - start;
                if(remaining) memmove(buffer, buffer + start, remaining);
                used = remaining;
            }
            if(dropping) used = 0;
        }
        if(used > 0 && !dropping) {
            buffer[used] = '\0';
            if(buffer[used - 1] == '\r') buffer[used - 1] = '\0';
            lora_history_parse_line(app, buffer);
        }
        storage_file_close(file);
    }
    storage_file_free(file);
    free(buffer);

    if(size > LORA_HISTORY_MAX) lora_history_trim(app, storage);
    furi_record_close(RECORD_STORAGE);
}

/* ------------------------------------------------------------------------- */
/* Shared state                                                              */
/* ------------------------------------------------------------------------- */

void lora_app_append_log(
    LoraApp* app,
    uint32_t dst,
    bool own,
    bool beacon,
    uint32_t src,
    uint32_t id,
    const char* callsign,
    const char* text,
    uint8_t hops,
    int16_t rssi,
    int8_t snr) {
    furi_check(app);
    furi_mutex_acquire(app->lock, FuriWaitForever);

    LoraLogEntry* entry = &app->log[app->log_head];
    memset(entry, 0, sizeof(*entry));
    entry->used = true;
    entry->own = own;
    entry->beacon = beacon;
    entry->dst = dst ? dst : LORA_MT_BROADCAST;
    entry->src = src;
    entry->id = id;
    entry->hops = hops;
    entry->rssi = rssi;
    entry->snr = snr;
    entry->tick = furi_get_tick();
    snprintf(entry->callsign, sizeof(entry->callsign), "%s", callsign ? callsign : "");
    snprintf(entry->text, sizeof(entry->text), "%s", text ? text : "");

    app->log_head = (uint8_t)((app->log_head + 1) % LORA_LOG_COUNT);
    if(app->log_count < LORA_LOG_COUNT) app->log_count++;
    app->dirty = true;
    const LoraLogEntry saved = *entry;

    furi_mutex_release(app->lock);

    /* SD I/O must never run while the app lock is held: the BLE/radio
     * callbacks also take this lock and app teardown waits on them. */
    lora_history_append_message(app, &saved);
}

static void lora_app_set_dm_unread(LoraApp* app, uint32_t src, bool unread) {
    if(!app || src == 0) return;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    for(uint8_t i = 0; i < app->peer_count; i++) {
        LoraPeer* peer = &app->peers[i];
        if(!peer->used || peer->src != src) continue;
        if(peer->dm_unread != unread) {
            peer->dm_unread = unread;
            app->dirty = true;
        }
        break;
    }
    furi_mutex_release(app->lock);
}

void lora_app_remember_node(
    LoraApp* app,
    uint32_t src,
    const char* long_name,
    const char* short_name,
    bool has_position,
    int32_t latitude_i,
    int32_t longitude_i,
    uint8_t hops,
    int16_t rssi,
    int8_t snr) {
    furi_check(app);
    furi_mutex_acquire(app->lock, FuriWaitForever);

    LoraPeer* peer = NULL;
    bool fresh = false;
    for(uint8_t i = 0; i < app->peer_count; i++) {
        if(app->peers[i].used && app->peers[i].src == src) {
            peer = &app->peers[i];
            break;
        }
    }
    if(!peer && app->peer_count < LORA_PEER_COUNT) {
        peer = &app->peers[app->peer_count++];
        fresh = true;
    }
    if(!peer) {
        /* Replace the oldest entry so a busy channel keeps learning names
         * instead of filling up on the first sixteen nodes heard. */
        peer = &app->peers[0];
        for(uint8_t i = 1; i < LORA_PEER_COUNT; i++) {
            if(app->peers[i].tick < peer->tick) peer = &app->peers[i];
        }
        fresh = true;
    }

    peer->used = true;
    if(fresh) peer->dm_unread = false;
    peer->src = src;
    peer->hops = hops;
    peer->rssi = rssi;
    peer->snr = snr;
    peer->tick = furi_get_tick();
    if(long_name && long_name[0]) {
        snprintf(peer->long_name, sizeof(peer->long_name), "%s", long_name);
    }
    if(short_name && short_name[0]) {
        snprintf(peer->short_name, sizeof(peer->short_name), "%s", short_name);
    }
    if(has_position) {
        peer->latitude_i = latitude_i;
        peer->longitude_i = longitude_i;
        peer->has_position = true;
    }
    app->dirty = true;

    furi_mutex_release(app->lock);
}

void lora_app_note_ack(LoraApp* app, uint32_t id, uint8_t error) {
    if(!app || id == 0) return;
    bool found = false;
    uint32_t dst = 0;
    uint32_t entry_id = 0;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    for(uint8_t i = 0; i < LORA_LOG_COUNT; i++) {
        LoraLogEntry* entry = &app->log[i];
        if(!entry->used || !entry->own || entry->id != id) continue;
        entry->ack = error == LORA_MT_ROUTING_NONE ? 1 : 2;
        entry->ack_error = error;
        app->dirty = true;
        dst = entry->dst;
        entry_id = entry->id;
        found = true;
        break;
    }
    furi_mutex_release(app->lock);
    if(found) lora_history_append_ack(app, dst, entry_id, error);
}

void lora_app_peer_name(LoraApp* app, uint32_t src, char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    furi_check(app);
    furi_mutex_acquire(app->lock, FuriWaitForever);

    bool found = false;
    for(uint8_t i = 0; i < app->peer_count; i++) {
        if(!app->peers[i].used || app->peers[i].src != src) continue;
        if(app->peers[i].long_name[0]) {
            snprintf(out, out_size, "%s", app->peers[i].long_name);
            found = true;
        } else if(app->peers[i].short_name[0]) {
            snprintf(out, out_size, "%s", app->peers[i].short_name);
            found = true;
        }
        break;
    }
    furi_mutex_release(app->lock);

    if(!found || out[0] == '\0') {
        snprintf(out, out_size, "!%04X", (unsigned)(src & 0xFFFFu));
    }
}

void lora_app_peer_short(LoraApp* app, uint32_t src, char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    furi_check(app);
    furi_mutex_acquire(app->lock, FuriWaitForever);

    bool found = false;
    for(uint8_t i = 0; i < app->peer_count; i++) {
        if(!app->peers[i].used || app->peers[i].src != src) continue;
        if(app->peers[i].short_name[0]) {
            snprintf(out, out_size, "%s", app->peers[i].short_name);
            found = true;
        }
        break;
    }
    furi_mutex_release(app->lock);

    if(!found || out[0] == '\0') {
        snprintf(out, out_size, "!%04X", (unsigned)(src & 0xFFFFu));
    }
}

uint8_t lora_app_log_snapshot(LoraApp* app, LoraLogEntry* out, uint8_t max, uint32_t scroll) {
    if(!app || !out || !max) return 0;

    furi_mutex_acquire(app->lock, FuriWaitForever);

    const uint32_t dst = app->chat_dst;
    const uint8_t tail =
        (uint8_t)((app->log_head + LORA_LOG_COUNT - app->log_count) % LORA_LOG_COUNT);
    uint8_t total = 0;
    for(uint8_t i = 0; i < app->log_count; i++) {
        const uint8_t index = (uint8_t)((tail + i) % LORA_LOG_COUNT);
        if(app->log[index].used && app->log[index].dst == dst) total++;
    }
    if(total == 0) {
        furi_mutex_release(app->lock);
        return 0;
    }

    /* scroll counts entries back from the newest (0 = the newest entry ends
     * the list). It never passes the oldest entry, so the oldest matching
     * entry can still be shown as the newest bubble. */
    if(scroll >= total) scroll = total - 1;
    const uint8_t end = (uint8_t)(total - scroll);
    uint8_t visible = end;
    if(visible > max) visible = max;
    const uint8_t start = (uint8_t)(end - visible);

    uint8_t match = 0;
    uint8_t copied = 0;
    for(uint8_t i = 0; i < app->log_count && copied < visible; i++) {
        const uint8_t index = (uint8_t)((tail + i) % LORA_LOG_COUNT);
        const LoraLogEntry* entry = &app->log[index];
        if(!entry->used || entry->dst != dst) continue;
        if(match >= start && match < end) out[copied++] = *entry;
        match++;
    }

    furi_mutex_release(app->lock);
    return copied;
}

uint8_t lora_app_log_count(LoraApp* app) {
    if(!app) return 0;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    const uint32_t dst = app->chat_dst;
    const uint8_t tail =
        (uint8_t)((app->log_head + LORA_LOG_COUNT - app->log_count) % LORA_LOG_COUNT);
    uint8_t count = 0;
    for(uint8_t i = 0; i < app->log_count; i++) {
        const uint8_t index = (uint8_t)((tail + i) % LORA_LOG_COUNT);
        if(app->log[index].used && app->log[index].dst == dst) count++;
    }
    furi_mutex_release(app->lock);
    return count;
}

uint8_t lora_app_peer_count(LoraApp* app) {
    if(!app) return 0;
    furi_mutex_acquire(app->lock, FuriWaitForever);
    uint8_t count = 0;
    for(uint8_t i = 0; i < app->peer_count; i++) {
        if(app->peers[i].used) count++;
    }
    furi_mutex_release(app->lock);
    return count;
}

uint8_t lora_app_peer_snapshot(LoraApp* app, LoraPeer* out, uint8_t max, uint8_t skip) {
    if(!app || !out || !max) return 0;

    furi_mutex_acquire(app->lock, FuriWaitForever);

    /* Sort the known peers newest first (insertion sort over at most 16). */
    LoraPeer sorted[LORA_PEER_COUNT];
    uint8_t count = 0;
    for(uint8_t i = 0; i < app->peer_count; i++) {
        if(!app->peers[i].used) continue;
        uint8_t pos = count;
        while(pos > 0 && sorted[pos - 1].tick < app->peers[i].tick) {
            sorted[pos] = sorted[pos - 1];
            pos--;
        }
        sorted[pos] = app->peers[i];
        count++;
    }

    uint8_t copied = 0;
    for(uint8_t i = skip; i < count && copied < max; i++) {
        out[copied++] = sorted[i];
    }

    furi_mutex_release(app->lock);
    return copied;
}

/* ------------------------------------------------------------------------- */
/* Radio                                                                     */
/* ------------------------------------------------------------------------- */

static uint8_t lora_app_hw_model(void) {
    const char* board = furi_hal_version_get_board_name();
    if(board && strstr(board, "ADV")) return LORA_MT_HW_M5STACK_CARDPUTER_ADV;
    return LORA_MT_HW_M5STACK;
}

static uint8_t lora_app_packet_hops(const LoraPacket* packet) {
    /* hop_start is the hop limit the sender set; every relay decrements
     * hop_limit, so the difference is how many hops the frame travelled. */
    if(packet->hop_start >= packet->hop_limit) {
        return (uint8_t)(packet->hop_start - packet->hop_limit);
    }
    return 0;
}

static void lora_app_rx_callback(const LoraRxEvent* event, void* context) {
    LoraApp* app = context;
    if(!event->valid) return;

    const LoraPacket* packet = &event->packet;

    /* ACK / routing error matched to one of our own sent messages (or an
     * implicit ACK heard back as a rebroadcast of our frame). */
    if(event->ack) {
        lora_app_note_ack(app, event->ack_id, event->ack_error);
    }

    /* Our own frame echoed by a relay: only the ACK match above applies. */
    if(packet->from == app->settings.node_id) return;

    const uint8_t hops = lora_app_packet_hops(packet);

    /* Every heard packet keeps the node database fresh (last heard, hops,
     * RSSI/SNR); names and position only arrive with NodeInfo and Position. */
    lora_app_remember_node(
        app,
        packet->from,
        NULL,
        NULL,
        false,
        0,
        0,
        hops,
        event->rssi,
        event->snr);

    if(packet->portnum == LORA_MT_PORT_TEXT) {
        char text[LORA_LOG_TEXT];
        const uint8_t length = packet->payload_len < (LORA_LOG_TEXT - 1) ?
                                   packet->payload_len :
                                   (LORA_LOG_TEXT - 1);
        memcpy(text, packet->payload, length);
        text[length] = '\0';
        for(uint8_t i = 0; i < length; i++) {
            if((text[i] < 0x20 && text[i] != '\t') || text[i] > 0x7E) text[i] = '?';
        }

        char name[LORA_CALLSIGN_MAX];
        lora_app_peer_name(app, packet->from, name, sizeof(name));
        const bool direct = packet->to == app->settings.node_id;
        const uint32_t dst = direct ? packet->from : LORA_MT_BROADCAST;
        lora_app_append_log(
            app,
            dst,
            false,
            false,
            packet->from,
            packet->id,
            name,
            text,
            hops,
            event->rssi,
            event->snr);
        if(direct) {
            const bool viewing =
                app->screen == LoraScreenChat && app->chat_dst == packet->from;
            lora_app_set_dm_unread(app, packet->from, !viewing);
        }
        lora_ble_rx_packet(app, packet, event->rssi, event->snr);
    } else if(packet->portnum == LORA_MT_PORT_NODEINFO) {
        LoraNodeInfo info;
        if(!lora_proto_decode_nodeinfo(packet->payload, packet->payload_len, &info)) {
            return;
        }
        char name[LORA_CALLSIGN_MAX];
        if(info.long_name[0]) {
            snprintf(name, sizeof(name), "%.*s", (int)(sizeof(name) - 1), info.long_name);
        } else if(info.short_name[0]) {
            snprintf(name, sizeof(name), "%.*s", (int)(sizeof(name) - 1), info.short_name);
        } else {
            snprintf(name, sizeof(name), "!%04X", (unsigned)(packet->from & 0xFFFFu));
        }

        lora_app_remember_node(
            app,
            packet->from,
            info.long_name,
            info.short_name,
            false,
            0,
            0,
            hops,
            event->rssi,
            event->snr);
        lora_app_append_log(
            app,
            LORA_MT_BROADCAST,
            false,
            true,
            packet->from,
            packet->id,
            name,
            "",
            hops,
            event->rssi,
            event->snr);
        if(packet->want_response && packet->to == app->settings.node_id) {
            lora_app_send_beacon(app);
        }
        lora_ble_node_info(
            app,
            packet->from,
            info.long_name,
            info.short_name,
            info.hw_model,
            hops,
            event->snr);
        lora_ble_rx_packet(app, packet, event->rssi, event->snr);
    } else if(packet->portnum == LORA_MT_PORT_POSITION) {
        LoraPosition position;
        if(lora_proto_decode_position(
               packet->payload, packet->payload_len, &position)) {
            lora_app_remember_node(
                app,
                packet->from,
                NULL,
                NULL,
                true,
                position.latitude_i,
                position.longitude_i,
                hops,
                event->rssi,
                event->snr);
            lora_ble_rx_packet(app, packet, event->rssi, event->snr);
        }
    }
}

bool lora_app_start_radio(LoraApp* app) {
    furi_check(app);
    if(app->radio) return true;

    /* The app is already open here; refuse before allocating the SX1262
     * driver state, TX queue and 6 KB worker stack if the heap has drained
     * (e.g. another app leaked or fragmented it while Meshtasic was open). */
    app->radio_low_ram = false;
    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    const size_t radio_min_free = furi_hal_internal_budget(
        LORA_RADIO_MIN_FREE_INTERNAL, LORA_RADIO_PSRAM_MIN_FREE_INTERNAL);
    const size_t radio_min_largest = furi_hal_internal_budget(
        LORA_RADIO_MIN_LARGEST_INTERNAL, LORA_RADIO_PSRAM_MIN_LARGEST_INTERNAL);
    if(free_internal < radio_min_free || largest_internal < radio_min_largest) {
        FURI_LOG_W(
            TAG,
            "radio gate: %u B free, %u B largest; need %u B free, %u B largest",
            (unsigned)free_internal,
            (unsigned)largest_internal,
            (unsigned)radio_min_free,
            (unsigned)radio_min_largest);
        app->radio_low_ram = true;
        app->radio_error = true;
        return false;
    }

    app->radio = lora_radio_alloc(&app->settings, lora_app_rx_callback, app);
    if(!app->radio) {
        app->radio_low_ram = true;
        app->radio_error = true;
        return false;
    }
    if(!lora_radio_start(app->radio)) {
        lora_radio_free(app->radio);
        app->radio = NULL;
        app->radio_error = true;
        return false;
    }

    app->radio_error = false;
    /* Announce ourselves once: stock nodes learn our name from this NodeInfo
     * and answer with theirs. */
    lora_app_send_beacon(app);
    return true;
}

void lora_app_leave_radio(LoraApp* app) {
    if(!app) return;
    if(app->radio) {
        lora_radio_free(app->radio);
        app->radio = NULL;
    }
    app->last_beacon_tick = 0;
}

void lora_app_request_radio(LoraApp* app) {
    if(app) app->ble_radio_wanted = true;
}

void lora_app_send_chat(LoraApp* app, const char* text) {
    if(!app || !text) return;

    while(*text == ' ') text++;
    if(*text == '\0') return;

    size_t length = strlen(text);
    if(length > LORA_TEXT_MAX) length = LORA_TEXT_MAX;

    const uint32_t to = app->chat_dst ? app->chat_dst : LORA_MT_BROADCAST;
    uint32_t id = 0;
    if(lora_radio_send_text_to(app->radio, to, text, (uint8_t)length, &id)) {
        app->chat_sent++;
        lora_app_append_log(
            app,
            to,
            true,
            false,
            app->settings.node_id,
            id,
            app->settings.short_name,
            text,
            0,
            0,
            0);
    } else {
        lora_app_append_log(
            app,
            to,
            true,
            false,
            app->settings.node_id,
            0,
            app->settings.short_name,
            "[tx failed]",
            0,
            0,
            0);
    }
}

void lora_app_send_beacon(LoraApp* app) {
    if(!app || !lora_radio_is_active(app->radio)) return;

    LoraNodeInfo info;
    memset(&info, 0, sizeof(info));
    info.num = app->settings.node_id;
    snprintf(info.id, sizeof(info.id), "!%08lX", (unsigned long)app->settings.node_id);
    snprintf(info.long_name, sizeof(info.long_name), "%s", app->settings.long_name);
    snprintf(info.short_name, sizeof(info.short_name), "%s", app->settings.short_name);
    info.hw_model = lora_app_hw_model();

    if(lora_radio_send_nodeinfo(app->radio, &info, NULL)) {
        app->beacons_sent++;
    }
    /* Move the schedule on failure too: a full queue must not turn the tick
     * into a retry loop that crowds out receive. */
    app->last_beacon_tick = furi_get_tick();
    if(app->last_beacon_tick == 0) app->last_beacon_tick = 1;
    app->dirty = true;
}

/* ------------------------------------------------------------------------- */
/* Navigation and input storage                                              */
/* ------------------------------------------------------------------------- */

void lora_app_switch(LoraApp* app, LoraScreen screen) {
    if(!app) return;
    app->screen = screen;
    app->dirty = true;
}

void lora_app_open_chat(LoraApp* app, uint32_t dst, LoraScreen back) {
    if(!app) return;
    if(dst == 0) dst = LORA_MT_BROADCAST;
    app->chat_dst = dst;
    app->chat_return = back;
    app->scroll = 0;
    lora_app_switch(app, LoraScreenChat);
    if(dst != LORA_MT_BROADCAST) lora_app_set_dm_unread(app, dst, false);
}

void lora_app_open_input(LoraApp* app, LoraInputField field) {
    furi_check(app);

    app->input_return = app->screen;
    app->input_field = (uint8_t)field;
    app->input_buf[0] = '\0';

    switch(field) {
    case LoraInputLongName:
        snprintf(app->input_buf, sizeof(app->input_buf), "%s", app->settings.long_name);
        break;
    case LoraInputShortName:
        snprintf(app->input_buf, sizeof(app->input_buf), "%s", app->settings.short_name);
        break;
    case LoraInputChannel:
        snprintf(app->input_buf, sizeof(app->input_buf), "%s", app->settings.channel);
        break;
    default:
        break;
    }

    lora_app_switch(app, LoraScreenInput);
}

void lora_app_notice(
    LoraApp* app,
    const char* title,
    const char* line1,
    const char* line2,
    const char* line3) {
    if(!app) return;

    snprintf(app->notice_title, sizeof(app->notice_title), "%s", title ? title : "");
    snprintf(app->notice_text[0], sizeof(app->notice_text[0]), "%s", line1 ? line1 : "");
    snprintf(app->notice_text[1], sizeof(app->notice_text[1]), "%s", line2 ? line2 : "");
    snprintf(app->notice_text[2], sizeof(app->notice_text[2]), "%s", line3 ? line3 : "");
    lora_app_switch(app, LoraScreenNotice);
}

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */

static void lora_app_ble_radio_notice(LoraApp* app) {
    if(app->radio_low_ram) {
        lora_app_notice(
            app, "Not enough RAM", "Close other apps or reboot,", "then use the radio again.", NULL);
    } else {
        lora_app_notice(
            app, "No LoRa radio", "Fit an M5Stack Cap LoRa", "(SX1262) and reopen.", NULL);
    }
}

static void lora_app_send_ble_text(LoraApp* app, const LoraBleTx* tx) {
    if(!app || !tx || tx->length == 0) return;

    size_t length = tx->length;
    if(length > LORA_TEXT_MAX) length = LORA_TEXT_MAX;

    char text[LORA_TEXT_MAX + 1];
    memcpy(text, tx->text, length);
    text[length] = '\0';

    uint32_t id = 0;
    const uint32_t to = tx->to ? tx->to : LORA_MT_BROADCAST;
    if(lora_radio_send_text_to(app->radio, to, text, (uint8_t)length, &id)) {
        app->chat_sent++;
        lora_app_append_log(
            app,
            to,
            true,
            false,
            app->settings.node_id,
            id,
            app->settings.short_name,
            text,
            0,
            0,
            0);
    } else {
        lora_app_append_log(
            app,
            to,
            true,
            false,
            app->settings.node_id,
            0,
            app->settings.short_name,
            "[tx failed]",
            0,
            0,
            0);
    }
}

static void lora_app_tick(LoraApp* app) {
    if(app->ble_radio_wanted) {
        app->ble_radio_wanted = false;
        if(!lora_radio_is_active(app->radio)) {
            if(!lora_app_start_radio(app)) lora_app_ble_radio_notice(app);
        }
    }

    LoraBleTx tx;
    if(lora_ble_take_text(app, &tx)) {
        if(lora_radio_is_active(app->radio)) {
            lora_app_send_ble_text(app, &tx);
        } else if(lora_app_start_radio(app)) {
            lora_app_send_ble_text(app, &tx);
        } else {
            lora_app_ble_radio_notice(app);
        }
    }

    if(lora_radio_is_active(app->radio)) {
        const uint32_t now = furi_get_tick();
        if(app->last_beacon_tick == 0 ||
           (now - app->last_beacon_tick) >= furi_ms_to_ticks(LORA_BEACON_MS)) {
            lora_app_send_beacon(app);
        }
    }
}

static void lora_app_input_callback(const void* value, void* context) {
    LoraApp* app = context;
    if(!app || !value) return;
    furi_message_queue_put(app->events, value, 0);
}

/* Meshtasic owns the SX1262 and the heap while it is open: hand the BLE and
 * WiFi stacks' RAM over first. bt_suspend_for_heavy_app() tracks whether it
 * stopped a live stack and bt_resume_after_heavy_app() puts exactly that
 * stack back after Meshtasic exits (both no-ops when BT was already off). */
static void lora_app_suspend_radios(void) {
    if(wlan_hal_is_started()) {
        wlan_hal_disconnect();
        wlan_hal_stop();
        wlan_hal_worker_release();
    }

    /* wlan_hal_stop() restores the BT stack asynchronously when WiFi had
     * taken the radio over. Let that request land before suspending, or the
     * stack would come back up behind us while Meshtasic is open. */
    for(int i = 0; i < 200 && bt_start_async_pending(); i++) {
        furi_delay_ms(10);
    }

    bt_suspend_for_heavy_app();
}

static bool lora_app_have_ram(void) {
    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    const size_t app_min_free =
        furi_hal_internal_budget(LORA_APP_MIN_FREE_INTERNAL, LORA_APP_PSRAM_MIN_FREE_INTERNAL);
    const size_t app_min_largest = furi_hal_internal_budget(
        LORA_APP_MIN_LARGEST_INTERNAL, LORA_APP_PSRAM_MIN_LARGEST_INTERNAL);
    if(free_internal >= app_min_free && largest_internal >= app_min_largest) {
        return true;
    }
    FURI_LOG_W(
        TAG,
        "app gate: %u B free, %u B largest; need %u B free, %u B largest",
        (unsigned)free_internal,
        (unsigned)largest_internal,
        (unsigned)app_min_free,
        (unsigned)app_min_largest);
    return false;
}

/* The app has not opened yet, so the Flipper dialog is what the screen has:
 * say why it is staying closed and leave the desktop untouched. */
static void lora_app_show_low_ram(void) {
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogMessage* message = dialog_message_alloc();
    dialog_message_set_header(message, "Meshtasic Unavailable", 64, 8, AlignCenter, AlignTop);
    dialog_message_set_text(
        message,
        "Not enough free RAM to\nstart the SX1262 radio.\nClose apps and retry.",
        64,
        34,
        AlignCenter,
        AlignCenter);
    dialog_message_set_buttons(message, NULL, NULL, "OK");
    dialog_message_show(dialogs, message);
    dialog_message_free(message);
    furi_record_close(RECORD_DIALOGS);
}

int32_t meshtastic_app(void* p) {
    UNUSED(p);

    /* Stop BLE/WiFi first so their RAM is part of the freed pool the gate
     * reads, and nothing of either stack runs while Meshtasic is up. */
    lora_app_suspend_radios();

    if(!lora_app_have_ram()) {
        lora_app_show_low_ram();
        bt_resume_after_heavy_app();
        return 0;
    }

    LoraApp* app = malloc(sizeof(LoraApp));
    furi_check(app);
    memset(app, 0, sizeof(LoraApp));
    app->chat_dst = LORA_MT_BROADCAST;

    app->lock = furi_mutex_alloc(FuriMutexTypeNormal);
    lora_settings_load(&app->settings);
    lora_app_history_load(app);

    app->gui = furi_record_open(RECORD_GUI);
    app->events = furi_message_queue_alloc(LORA_INPUT_QUEUE_DEPTH, sizeof(InputEvent));
    app->input = furi_record_open(RECORD_INPUT_EVENTS);
    app->input_sub = furi_pubsub_subscribe(app->input, lora_app_input_callback, app);
    app->screen = LoraScreenMenu;

    lora_ui_alloc(app);
    lora_ui_draw(app);
    if(app->settings.ble) lora_ble_start(app);
    uint32_t last_live = furi_get_tick();

    bool running = true;
    while(running) {
        InputEvent event;
        if(furi_message_queue_get(
               app->events, &event, furi_ms_to_ticks(LORA_LOOP_WAIT_MS)) == FuriStatusOk) {
            do {
                if(!lora_ui_input(app, &event)) {
                    running = false;
                    break;
                }
            } while(furi_message_queue_get(app->events, &event, 0) == FuriStatusOk);
        }
        if(!running) break;

        lora_app_tick(app);

        const uint32_t now = furi_get_tick();
        const bool live =
            app->screen == LoraScreenMonitor || app->screen == LoraScreenBeacon ||
            app->screen == LoraScreenMap;
        if(app->dirty ||
           (live && (now - last_live) >= furi_ms_to_ticks(LORA_UI_LIVE_MS))) {
            app->dirty = false;
            lora_ui_draw(app);
            last_live = now;
        }
    }

    lora_app_leave_radio(app);
    lora_ble_stop(app);
    lora_ui_free(app);

    furi_pubsub_unsubscribe(app->input, app->input_sub);
    furi_message_queue_free(app->events);
    furi_record_close(RECORD_INPUT_EVENTS);
    furi_record_close(RECORD_GUI);
    furi_mutex_free(app->lock);
    free(app);

    bt_resume_after_heavy_app();

    return 0;
}
