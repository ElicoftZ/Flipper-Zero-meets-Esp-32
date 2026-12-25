#include "wardriving_i.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_light.h>
#include <furi_hal_memory.h>
#include <furi_hal_rtc.h>
#include <dialogs/dialogs.h>
#include <dolphin/dolphin.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>
#include <storage/storage.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define TAG "Wardriving"

_Static_assert(sizeof(WardrivingApp) <= 4096, "WardrivingApp unexpectedly large");

/* Launch footprint: app struct + views + the 12 KB worker stack. The worker
 * runs Wi-Fi/BLE bring-up, so keep its stack in the internal pool; the gates
 * below refuse cleanly when an earlier radio session left too little RAM. */
#define WD_APP_MIN_FREE_INTERNAL       (32 * 1024)
#define WD_APP_MIN_LARGEST_INTERNAL    (12 * 1024)
#define WD_APP_PSRAM_MIN_FREE_INTERNAL (12 * 1024)
#define WD_APP_PSRAM_MIN_LARGEST_INTERNAL (6 * 1024)

static void wd_show_low_ram(void) {
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogMessage* message = dialog_message_alloc();
    if(message) {
        dialog_message_set_header(message, "Wardriving", 64, 8, AlignCenter, AlignTop);
        dialog_message_set_text(
            message,
            "Not enough RAM to run.\nClose apps or reboot.",
            64,
            34,
            AlignCenter,
            AlignCenter);
        dialog_message_set_buttons(message, NULL, NULL, "OK");
        dialog_message_show(dialogs, message);
        dialog_message_free(message);
    }
    furi_record_close(RECORD_DIALOGS);
}

static bool wd_app_have_ram(void) {
    const size_t free_internal = furi_hal_memory_sram_free();
    const size_t largest_internal = furi_hal_memory_sram_largest();
    const size_t min_free =
        furi_hal_internal_budget(WD_APP_MIN_FREE_INTERNAL, WD_APP_PSRAM_MIN_FREE_INTERNAL);
    const size_t min_largest = furi_hal_internal_budget(
        WD_APP_MIN_LARGEST_INTERNAL, WD_APP_PSRAM_MIN_LARGEST_INTERNAL);
    const bool ok = free_internal >= min_free && largest_internal >= min_largest;
    FURI_LOG_I(
        TAG,
        "app gate: %u B free, %u B largest; need %u/%u -> %s",
        (unsigned)free_internal,
        (unsigned)largest_internal,
        (unsigned)min_free,
        (unsigned)min_largest,
        ok ? "ok" : "refuse");
    return ok;
}

/* The radios themselves live in wardriving_radio_wifi.c,
 * wardriving_radio_ble.c and wardriving_radio_subghz.c. This file only
 * owns the UI, the CSV logs, the worker loop and the session policy. */

static const char* wd_mode_name(uint8_t mode) {
    switch(mode) {
    case WdModeWifi:
        return "WiFi";
    case WdModeBle:
        return "BLE";
    case WdModeSubGhz:
        return "Sub";
    case WdModeEmulate:
        return "Emu";
    default:
        return "All";
    }
}

const char* wd_tracker_label(uint8_t tracker) {
    switch(tracker) {
    case WdTrackerAirTag:
        return "AirTag";
    case WdTrackerGoogle:
        return "Google";
    case WdTrackerSamsung:
        return "Samsung";
    default:
        return "";
    }
}

/* ------------------------------------------------------------------ */
/* shared helpers                                                      */
/* ------------------------------------------------------------------ */

static void wd_stamp(DateTime* dt) {
    if(dt->year < 2000 || dt->year > 2099) dt->year = 2000;
    if(dt->month < 1 || dt->month > 12) dt->month = 1;
    if(dt->day < 1 || dt->day > 31) dt->day = 1;
    if(dt->hour > 23) dt->hour = 0;
    if(dt->minute > 59) dt->minute = 0;
    if(dt->second > 59) dt->second = 0;
}

void wd_time(char* buf, size_t len) {
    DateTime dt;
    furi_hal_rtc_get_datetime(&dt);
    wd_stamp(&dt);
    snprintf(
        buf,
        len,
        "%04u-%02u-%02u %02u:%02u:%02u",
        (unsigned)dt.year,
        (unsigned)dt.month,
        (unsigned)dt.day,
        (unsigned)dt.hour,
        (unsigned)dt.minute,
        (unsigned)dt.second);
}

void wd_mac_str(char* out, const uint8_t* mac) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* The receiver flags a fix as valid as soon as a GGA sentence carries a fix
 * quality, but only RMC has coordinates: until it arrives the position is 0/0,
 * which is not a place anyone recorded from. */
bool wd_gps_fix(FuriHalGpsFix* fix) {
    if(!furi_hal_gps_get_fix(fix)) return false;
    return fix->latitude != 0.0 || fix->longitude != 0.0;
}

/* Integer fixed point rather than %f: exact rounding of the last decimal
 * without depending on the nano float formatter. */
void wd_fmt_coord(char* out, size_t len, double deg) {
    /* Micro-degrees: +-180.000000 fits in int32 with room to spare. */
    int32_t micro = (int32_t)(deg * 1000000.0 + (deg >= 0.0 ? 0.5 : -0.5));
    const bool neg = micro < 0;
    if(neg) micro = -micro;
    snprintf(
        out,
        len,
        "%s%ld.%06ld",
        neg ? "-" : "",
        (long)(micro / 1000000),
        (long)(micro % 1000000));
}

void wd_fmt_alt(char* out, size_t len, float altitude_m) {
    int32_t decimeters = (int32_t)(altitude_m * 10.0f + (altitude_m >= 0.0f ? 0.5f : -0.5f));
    const bool neg = decimeters < 0;
    if(neg) decimeters = -decimeters;
    snprintf(
        out,
        len,
        "%s%ld.%01ld",
        neg ? "-" : "",
        (long)(decimeters / 10),
        (long)(decimeters % 10));
}

void wd_set_error(WardrivingApp* app, const char* fmt, ...) {
    char text[32];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    uint32_t until = furi_get_tick() + 3000;
    with_view_model(
        app->view,
        WardrivingModel * m,
        {
            snprintf(m->error, sizeof(m->error), "%s", text);
            m->error_until = until;
        },
        true);
}

/* A radio module may have set a specific reason (WiFi OOM, RAM low, ...)
 * right before returning false. Keep that line instead of overwriting it with
 * the generic session error. */
static void wd_set_error_fallback(WardrivingApp* app, const char* text) {
    bool have;
    uint32_t now = furi_get_tick();
    with_view_model(
        app->view,
        WardrivingModel * m,
        { have = (m->error[0] != 0) && m->error_until && now < m->error_until; },
        false);
    if(!have) wd_set_error(app, "%s", text);
}

void wd_csv_wifi(WardrivingApp* app, const char* line) {
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->csv_wifi) storage_file_write(app->csv_wifi, line, strlen(line));
    furi_mutex_release(app->csv_lock);
}

void wd_csv_sg(WardrivingApp* app, const char* line) {
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->csv_sg) storage_file_write(app->csv_sg, line, strlen(line));
    furi_mutex_release(app->csv_lock);
}

static bool wd_open_csv(WardrivingApp* app, bool with_sg) {
    storage_common_mkdir(app->storage, WD_DIR);

    DateTime dt;
    furi_hal_rtc_get_datetime(&dt);
    wd_stamp(&dt);
    char base[40];
    snprintf(
        base,
        sizeof(base),
        "wr_%04u%02u%02u_%02u%02u%02u",
        (unsigned)dt.year,
        (unsigned)dt.month,
        (unsigned)dt.day,
        (unsigned)dt.hour,
        (unsigned)dt.minute,
        (unsigned)dt.second);

    char path[80];
    snprintf(path, sizeof(path), WD_DIR "/%s.csv", base);
    File* wifi = storage_file_alloc(app->storage);
    if(!wifi) return false;
    if(!storage_file_open(wifi, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(wifi);
        return false;
    }
    const char* hdr =
        "WigleWifi-1.6,appRelease=Wardriving-1.0,model=CardputerADV,release=1.0,"
        "device=Cardputer,display=240x135,board=ESP32S3,brand=M5Stack\n"
        "MAC,SSID,AuthMode,FirstSeen,Channel,RSSI,CurrentLatitude,CurrentLongitude,"
        "AltitudeMeters,AccuracyMeters,Type\n";
    storage_file_write(wifi, hdr, strlen(hdr));

    File* sg = NULL;
    if(with_sg) {
        char spath[80];
        snprintf(spath, sizeof(spath), WD_DIR "/%s_sg.csv", base);
        sg = storage_file_alloc(app->storage);
        if(sg && storage_file_open(sg, spath, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
            const char* shdr = "timestamp,freq_hz,rssi,latitude,longitude\n";
            storage_file_write(sg, shdr, strlen(shdr));
        } else {
            if(sg) storage_file_free(sg);
            sg = NULL;
        }
    }

    app->csv_wifi = wifi;
    app->csv_sg = sg;
    snprintf(app->file_label, sizeof(app->file_label), "%s.csv", base);
    app->sd_ok = true;
    return true;
}

static void wd_close_csv(WardrivingApp* app) {
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->csv_wifi) {
        storage_file_sync(app->csv_wifi);
        storage_file_close(app->csv_wifi);
        storage_file_free(app->csv_wifi);
        app->csv_wifi = NULL;
    }
    if(app->csv_sg) {
        storage_file_sync(app->csv_sg);
        storage_file_close(app->csv_sg);
        storage_file_free(app->csv_sg);
        app->csv_sg = NULL;
    }
    furi_mutex_release(app->csv_lock);
}

static void wd_flush(WardrivingApp* app) {
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->csv_wifi) storage_file_sync(app->csv_wifi);
    if(app->csv_sg) storage_file_sync(app->csv_sg);
    if(app->findmy_file && app->findmy_rows_since_sync) {
        storage_file_sync(app->findmy_file);
        app->findmy_rows_since_sync = 0;
    }
    furi_mutex_release(app->csv_lock);
}

/* ------------------------------------------------------------------ */
/* FindMy config/tag logging                                           */
/* ------------------------------------------------------------------ */

void wd_findmy_load(WardrivingApp* app) {
    app->save_map = 0;
    app->emu_tag_type = WdTrackerAirTag;
    if(!app->storage) return;

    File* file = storage_file_alloc(app->storage);
    if(!file) return;
    if(storage_file_open(file, WD_FINDMY_CONFIG, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char buf[64];
        const size_t read = storage_file_read(file, buf, sizeof(buf) - 1);
        buf[read] = '\0';
        const char* p;
        if((p = strstr(buf, "save="))) app->save_map = p[5] == '1';
        if((p = strstr(buf, "type="))) {
            const int type = p[5] - '0';
            if(type == WdTrackerAirTag || type == WdTrackerGoogle || type == WdTrackerSamsung) {
                app->emu_tag_type = (uint8_t)type;
            }
        }
    }
    storage_file_close(file);
    storage_file_free(file);
}

void wd_findmy_save(WardrivingApp* app) {
    if(!app || !app->storage) return;
    storage_simply_mkdir(app->storage, EXT_PATH("apps_data/wardriving"));
    File* file = storage_file_alloc(app->storage);
    if(!file) return;
    if(storage_file_open(file, WD_FINDMY_CONFIG, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        char buf[48];
        const int len =
            snprintf(buf, sizeof(buf), "save=%d\ntype=%d\n", (int)app->save_map, (int)app->emu_tag_type);
        if(len > 0) storage_file_write(file, buf, (size_t)len);
        storage_file_close(file);
    }
    storage_file_free(file);
}

static bool wd_file_write(File* file, const void* data, size_t size) {
    return file && data && storage_file_write(file, data, size) == size;
}

static bool wd_file_str(File* file, const char* text) {
    return wd_file_write(file, text, strlen(text));
}

static bool wd_csv_field(File* file, const char* text) {
    if(!wd_file_write(file, "\"", 1)) return false;
    if(text) {
        const char* run = text;
        const char* p = text;
        while(*p) {
            if(*p == '"' || *p == '\r' || *p == '\n') {
                if(p > run && !wd_file_write(file, run, (size_t)(p - run))) return false;
                if(*p == '"') {
                    if(!wd_file_write(file, "\"\"", 2)) return false;
                } else if(!wd_file_write(file, " ", 1)) {
                    return false;
                }
                run = p + 1;
            }
            ++p;
        }
        if(p > run && !wd_file_write(file, run, (size_t)(p - run))) return false;
    }
    return wd_file_write(file, "\"", 1);
}

static bool wd_findmy_open_locked(WardrivingApp* app) {
    if(app->findmy_file) return true;
    if(!app->storage || storage_sd_status(app->storage) != FSE_OK) return false;
    storage_simply_mkdir(app->storage, WD_DIR);

    DateTime now;
    furi_hal_rtc_get_datetime(&now);
    wd_stamp(&now);
    char path[128];
    snprintf(
        path,
        sizeof(path),
        WD_DIR "/findmy_%04u%02u%02u_%02u%02u%02u.csv",
        (unsigned)now.year,
        (unsigned)now.month,
        (unsigned)now.day,
        (unsigned)now.hour,
        (unsigned)now.minute,
        (unsigned)now.second);

    File* file = storage_file_alloc(app->storage);
    if(!file) return false;
    if(!storage_file_open(file, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(file);
        return false;
    }
    static const char header[] = "timestamp,brand,name,id,rssi,best_rssi,channel\n";
    if(!wd_file_write(file, header, sizeof(header) - 1) || !storage_file_sync(file)) {
        storage_file_close(file);
        storage_file_free(file);
        return false;
    }
    app->findmy_file = file;
    app->findmy_rows_since_sync = 0;
    FURI_LOG_I(TAG, "FindMy log %s", path);
    return true;
}

void wd_findmy_log_hit(WardrivingApp* app, const WardrivingBleHit* hit) {
    if(!app || !hit || !app->save_map || hit->brand == WdTrackerNone) return;
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(wd_findmy_open_locked(app)) {
        char prefix[48];
        const int prefix_len = snprintf(
            prefix,
            sizeof(prefix),
            "%lu,%s,",
            (unsigned long)furi_hal_rtc_get_timestamp(),
            wd_tracker_label(hit->brand));
        char mac[18];
        wd_mac_str(mac, hit->mac);
        char suffix[48];
        const int suffix_len = snprintf(
            suffix,
            sizeof(suffix),
            ",%d,%d,0\n",
            (int)hit->rssi,
            (int)(hit->best_rssi >= hit->rssi ? hit->best_rssi : hit->rssi));
        if(prefix_len > 0 && (size_t)prefix_len < sizeof(prefix) && suffix_len > 0 &&
           (size_t)suffix_len < sizeof(suffix) &&
           wd_file_write(app->findmy_file, prefix, (size_t)prefix_len) &&
           wd_csv_field(app->findmy_file, hit->name[0] ? hit->name : "(unknown)") &&
           wd_file_write(app->findmy_file, ",", 1) && wd_csv_field(app->findmy_file, mac) &&
           wd_file_write(app->findmy_file, suffix, (size_t)suffix_len)) {
            app->findmy_rows_since_sync++;
            if(app->findmy_rows_since_sync >= WD_LOG_SYNC_ROWS) {
                storage_file_sync(app->findmy_file);
                app->findmy_rows_since_sync = 0;
            }
        }
    }
    furi_mutex_release(app->csv_lock);
}

void wd_findmy_close(WardrivingApp* app) {
    if(!app) return;
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->findmy_file) {
        storage_file_sync(app->findmy_file);
        storage_file_close(app->findmy_file);
        storage_file_free(app->findmy_file);
        app->findmy_file = NULL;
    }
    app->findmy_rows_since_sync = 0;
    furi_mutex_release(app->csv_lock);
}

/* ------------------------------------------------------------------ */
/* Offline AP database geolocation                                     */
/* ------------------------------------------------------------------ */

void wd_apdb_open(WardrivingApp* app) {
    if(!app || app->apdb_file || !app->storage) return;
    File* file = storage_file_alloc(app->storage);
    if(!file) return;

    uint8_t header[WD_APDB_HEADER];
    if(!storage_file_open(file, WD_APDB_PATH, FSAM_READ, FSOM_OPEN_EXISTING) ||
       storage_file_read(file, header, sizeof(header)) != sizeof(header) ||
       memcmp(header, WD_APDB_MAGIC, 8) != 0) {
        storage_file_close(file);
        storage_file_free(file);
        return;
    }
    memcpy(&app->apdb_count, header + 8, sizeof(app->apdb_count));
    if(app->apdb_count == 0) {
        storage_file_close(file);
        storage_file_free(file);
        app->apdb_count = 0;
        return;
    }
    app->apdb_file = file;
    FURI_LOG_I(TAG, "AP DB loaded: %lu entries", (unsigned long)app->apdb_count);
}

void wd_apdb_close(WardrivingApp* app) {
    if(!app || !app->apdb_file) return;
    storage_file_close(app->apdb_file);
    storage_file_free(app->apdb_file);
    app->apdb_file = NULL;
    app->apdb_count = 0;
}

static bool wd_apdb_lookup(
    WardrivingApp* app,
    const uint8_t bssid[6],
    float* lat,
    float* lon) {
    if(!app->apdb_file || app->apdb_count == 0) return false;
    uint32_t lo = 0;
    uint32_t hi = app->apdb_count;
    uint8_t record[WD_APDB_RECORD];
    while(lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if(!storage_file_seek(
               app->apdb_file, WD_APDB_HEADER + mid * WD_APDB_RECORD, true) ||
           storage_file_read(app->apdb_file, record, sizeof(record)) != sizeof(record)) {
            return false;
        }
        const int cmp = memcmp(bssid, record, 6);
        if(cmp == 0) {
            int32_t lat_e7 = 0;
            int32_t lon_e7 = 0;
            memcpy(&lat_e7, record + 6, sizeof(lat_e7));
            memcpy(&lon_e7, record + 10, sizeof(lon_e7));
            *lat = (float)lat_e7 / 10000000.0f;
            *lon = (float)lon_e7 / 10000000.0f;
            return true;
        }
        if(cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return false;
}

static bool wd_position_estimate(
    const float* lats,
    const float* lons,
    const int8_t* rssi,
    uint16_t count,
    float* out_lat,
    float* out_lon) {
    double weight_sum = 0.0;
    double lat_sum = 0.0;
    double lon_sum = 0.0;
    for(uint16_t i = 0; i < count; ++i) {
        double weight = (double)rssi[i] + 100.0;
        if(weight <= 0.0) weight = 1.0;
        weight_sum += weight;
        lat_sum += weight * (double)lats[i];
        lon_sum += weight * (double)lons[i];
    }
    if(weight_sum <= 0.0) return false;
    *out_lat = (float)(lat_sum / weight_sum);
    *out_lon = (float)(lon_sum / weight_sum);
    return true;
}

static bool wd_location_open_locked(WardrivingApp* app) {
    if(app->location_file) return true;
    if(!app->storage || storage_sd_status(app->storage) != FSE_OK) return false;
    storage_simply_mkdir(app->storage, WD_DIR);

    DateTime now;
    furi_hal_rtc_get_datetime(&now);
    wd_stamp(&now);
    char path[128];
    snprintf(
        path,
        sizeof(path),
        WD_DIR "/location_%04u%02u%02u_%02u%02u%02u.csv",
        (unsigned)now.year,
        (unsigned)now.month,
        (unsigned)now.day,
        (unsigned)now.hour,
        (unsigned)now.minute,
        (unsigned)now.second);

    File* file = storage_file_alloc(app->storage);
    if(!file) return false;
    if(!storage_file_open(file, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(file);
        return false;
    }
    static const char header[] = "timestamp,latitude,longitude,matched_aps\n";
    if(!wd_file_write(file, header, sizeof(header) - 1) || !storage_file_sync(file)) {
        storage_file_close(file);
        storage_file_free(file);
        return false;
    }
    app->location_file = file;
    FURI_LOG_I(TAG, "Location log %s", path);
    return true;
}

static void wd_location_close(WardrivingApp* app) {
    if(!app) return;
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(app->location_file) {
        storage_file_sync(app->location_file);
        storage_file_close(app->location_file);
        storage_file_free(app->location_file);
        app->location_file = NULL;
    }
    furi_mutex_release(app->csv_lock);
}

static void wd_location_log(WardrivingApp* app, float lat, float lon, uint16_t matched) {
    furi_mutex_acquire(app->csv_lock, FuriWaitForever);
    if(wd_location_open_locked(app)) {
        char lat_s[16], lon_s[16];
        wd_fmt_coord(lat_s, sizeof(lat_s), (double)lat);
        wd_fmt_coord(lon_s, sizeof(lon_s), (double)lon);
        char row[96];
        const int len = snprintf(
            row,
            sizeof(row),
            "%lu,%s,%s,%u\n",
            (unsigned long)furi_hal_rtc_get_timestamp(),
            lat_s,
            lon_s,
            (unsigned)matched);
        if(len > 0 && (size_t)len < sizeof(row)) {
            if(wd_file_write(app->location_file, row, (size_t)len)) {
                storage_file_sync(app->location_file);
            }
        }
    }
    furi_mutex_release(app->csv_lock);
}

/* Called from the Wi-Fi task after each completed scan when no live GPS fix
 * exists. Looks up every BSSID in apdb.bin and writes the RSSI-weighted
 * centroid to location_*.csv. */
void wd_wifi_locate(WardrivingApp* app, const wifi_ap_record_t* records, uint16_t count) {
    if(!app || !records || !app->apdb_file) return;
    FuriHalGpsFix fix;
    if(wd_gps_fix(&fix)) return;

    float lats[64];
    float lons[64];
    int8_t rssi[64];
    uint16_t matched = 0;
    for(uint16_t i = 0; i < count && matched < sizeof(lats) / sizeof(lats[0]); ++i) {
        float lat = 0;
        float lon = 0;
        if(!wd_apdb_lookup(app, records[i].bssid, &lat, &lon)) continue;
        lats[matched] = lat;
        lons[matched] = lon;
        rssi[matched] = records[i].rssi;
        matched++;
    }
    if(matched == 0) return;

    float lat = 0;
    float lon = 0;
    if(!wd_position_estimate(lats, lons, rssi, matched, &lat, &lon)) return;
    wd_location_log(app, lat, lon, matched);
}

/* ------------------------------------------------------------------ */
/* session                                                             */
/* ------------------------------------------------------------------ */

/* Status LED: one fixed color per radio while recording, dark otherwise.
 * Writing the WS2812 directly (like power.c on sleep) instead of sending
 * notification color sequences, because those are gated on the user's
 * Status LED setting and default off. */
static void wd_led_update(WardrivingApp* app) {
#if defined(BOARD_LED_USER_ONLY) && BOARD_LED_USER_ONLY
    /* The T-Embed ring belongs to the user's ambient LED settings, never to
     * app state. Leave it untouched during wardriving sessions. */
    UNUSED(app);
    return;
#endif
    uint8_t state = 0;
    if(app->recording) {
        if(app->active_mask & WD_RADIO_WIFI) {
            state = 1;
        } else if(app->active_mask & WD_RADIO_BLE) {
            state = 2;
        } else if(app->active_mask & WD_RADIO_SG) {
            state = 3;
        }
    }
    if(app->led_state == state) return;
    app->led_state = state;
    switch(state) {
    case 1:
        furi_hal_light_set_rgb_all(0, 0, 96); /* Wi-Fi: blue */
        break;
    case 2:
        furi_hal_light_set_rgb_all(96, 0, 96); /* BLE: magenta */
        break;
    case 3:
        furi_hal_light_set_rgb_all(0, 96, 0); /* Sub-GHz: green */
        break;
    default:
        furi_hal_light_set_rgb_all(0, 0, 0);
        break;
    }
}

static void wd_session_stop(WardrivingApp* app) {
    /* Order matters: BLE first (it may hand the shared radio back), then
     * Sub-GHz, then Wi-Fi last because its stop restores Bluetooth with the
     * heap budget only Wi-Fi teardown can give back. */
    wd_radio_ble_emu_stop(app);
    wd_radio_ble_stop(app);
    wd_radio_sg_stop(app);
    wd_radio_wifi_stop(app);
    app->recording = false;
    app->active_mask = 0;
    app->deed_awarded = 0; /* a new session can earn again */
    wd_led_update(app);
    /* The receiver belongs to the session, not to the radio slices, so rows
     * from all three radios are logged against the same position. */
    furi_hal_gps_deinit();
    /* Wi-Fi task has stopped above, so the AP DB and location files are no
     * longer in use by another thread. */
    wd_apdb_close(app);
    wd_location_close(app);
    wd_findmy_close(app);
}

/* The receiver is fitted either on the Cap LoRa (ATGM336H on G15/G13) or on the
 * Grove port (a UART GNSS unit on GPIO2/GPIO1). The receiver belongs to no
 * radio slice, so it starts unconditionally: with nothing wired, init fails
 * cleanly after a one-second probe and the rows just have no position. */
static void wd_gps_start(void) {
    furi_hal_gps_init();
}

/* All mode rotates Wi-Fi -> BLE -> Sub-GHz. The three never run together:
 * the 2.4 GHz stacks cannot coexist and internal RAM is tight, so a slice
 * boundary shuts one radio down completely before the next comes up. */
static const uint8_t wd_slice_radios[] = {WD_RADIO_WIFI, WD_RADIO_BLE, WD_RADIO_SG};

static void wd_radio_stop_mask(WardrivingApp* app, uint8_t r) {
    if(r & WD_RADIO_BLE) wd_radio_ble_stop(app);
    if(r & WD_RADIO_SG) wd_radio_sg_stop(app);
    /* Wi-Fi last: its stop restores Bluetooth with the memory its teardown
     * just gave back. */
    if(r & WD_RADIO_WIFI) wd_radio_wifi_stop(app);
}

/* Dolphin XP: one deed per radio that actually came up in this session. The
 * deed's daily limit in dolphin_deed.c caps the rest, and awarding per hit
 * would fire a queue message for every AP of a scan. */
static void wd_award_xp(WardrivingApp* app, uint8_t r) {
    if(app->deed_awarded & r) return;
    app->deed_awarded |= r;
    if(r & WD_RADIO_WIFI) {
        dolphin_deed(DolphinDeedWifiScan);
    } else if(r & WD_RADIO_BLE) {
        dolphin_deed(DolphinDeedBleScan);
    } else if(r & WD_RADIO_SG) {
        dolphin_deed(DolphinDeedSubGhzReceiverInfo);
    }
}

/* Brings up exactly one radio. Never aborts a session: a radio that is
 * absent or fails to start just reports why and leaves the mask alone. */
static bool wd_radio_start_one(WardrivingApp* app, uint8_t r) {
    bool ok;
    switch(r) {
    case WD_RADIO_WIFI:
        ok = wd_radio_wifi_start(app);
        break;
    case WD_RADIO_BLE:
        ok = wd_radio_ble_start(app);
        break;
    case WD_RADIO_SG:
        ok = wd_radio_sg_present() && wd_radio_sg_start(app);
        break;
    default:
        ok = false;
        break;
    }
    if(ok) wd_award_xp(app, r);
    return ok;
}

/* One-shot modes: WiFi = Wi-Fi, BLE = BLE, Sub = Sub-GHz. */
static void wd_session_start(WardrivingApp* app) {
    /* A retry while the previous session is still winding down must start
     * from a clean state; every module stop is idempotent. */
    wd_session_stop(app);
    app->slice_req = false;

    app->avail_mask = 0;
    if(wd_radio_wifi_present()) app->avail_mask |= WD_RADIO_WIFI;
    if(wd_radio_ble_present()) app->avail_mask |= WD_RADIO_BLE;
    if(wd_radio_sg_present()) app->avail_mask |= WD_RADIO_SG;

    if(app->mode == WdModeEmulate) {
        app->active_mask = 0;
        if(!wd_radio_ble_emu_start(app)) {
            wd_session_stop(app);
            wd_set_error_fallback(app, "emulation failed");
            return;
        }
        app->recording = true;
        app->slice_idx = 0;
        app->slice_tick = furi_get_tick();
        return;
    }

    uint8_t want = (app->mode == WdModeSubGhz) ? WD_RADIO_SG :
                   (app->mode == WdModeBle)    ? WD_RADIO_BLE :
                                                 WD_RADIO_WIFI;

    if(!(app->avail_mask & want)) {
        wd_set_error(
            app, want == WD_RADIO_SG ? "Sub-GHz radio absent" : "radio unavailable");
        return;
    }

    if(!wd_open_csv(app, want == WD_RADIO_SG)) {
        wd_set_error(app, "SD write failed");
        return;
    }

    if(want == WD_RADIO_WIFI) wd_apdb_open(app);

    app->active_mask = wd_radio_start_one(app, want) ? want : 0;
    if(app->active_mask == 0) {
        wd_session_stop(app);
        wd_close_csv(app);
        wd_set_error_fallback(app, "radio start failed");
        return;
    }

    app->recording = true;
    app->slice_idx = 0;
    app->slice_tick = furi_get_tick();
    /* After the first radio is up: Wi-Fi gates its bring-up on free internal
     * heap, and the receiver's ~4 KB must not be what tips it under. A start
     * that fails just leaves the rows without a position. */
    wd_gps_start();
}

/* All mode: exactly one radio runs at a time and the radio is handed over
 * every WD_SLICE_MS. The first slice is brought up synchronously (the screen
 * shows `starting...` meanwhile); later ones only set a request so a handover
 * never stalls the worker's UI updates. */
static void wd_all_start(WardrivingApp* app) {
    wd_session_stop(app);
    app->slice_req = false;

    app->avail_mask = 0;
    if(wd_radio_wifi_present()) app->avail_mask |= WD_RADIO_WIFI;
    if(wd_radio_ble_present()) app->avail_mask |= WD_RADIO_BLE;
    if(wd_radio_sg_present()) app->avail_mask |= WD_RADIO_SG;

    /* The Sub-GHz side log is opened up front so any Sub slice can write. */
    if(!wd_open_csv(app, true)) {
        wd_set_error(app, "SD write failed");
        return;
    }
    wd_apdb_open(app);

    app->slice_idx = 0;
    app->active_mask = 0;
    const uint32_t n = sizeof(wd_slice_radios);
    for(uint32_t i = 0; i < n; i++) {
        uint8_t r = wd_slice_radios[i];
        app->slice_idx = i;
        if((app->avail_mask & r) && wd_radio_start_one(app, r)) {
            app->active_mask = r;
            break;
        }
    }
    if(!app->active_mask) {
        wd_session_stop(app);
        wd_close_csv(app);
        wd_set_error_fallback(app, "no radio available");
        return;
    }

    app->recording = true;
    app->slice_tick = furi_get_tick();
    wd_gps_start(); /* same heap-gate ordering as wd_session_start */
}

/* Moves All mode to the next radio. Worker context only. */
static void wd_slice_advance(WardrivingApp* app) {
    wd_radio_stop_mask(app, app->active_mask);
    app->active_mask = 0;

    const uint32_t n = sizeof(wd_slice_radios);
    for(uint32_t step = 1; step <= n; step++) {
        uint32_t idx = (app->slice_idx + step) % n;
        uint8_t r = wd_slice_radios[idx];
        if(!(app->avail_mask & r)) continue;
        app->slice_idx = idx;
        app->slice_tick = furi_get_tick();
        if(wd_radio_start_one(app, r)) {
            app->active_mask = r;
            return;
        }
        /* Failed or absent: report and keep rotating rather than dying. */
        wd_set_error_fallback(app, r == WD_RADIO_SG ? "Sub-GHz absent" : "radio start failed");
    }

    wd_session_stop(app);
    wd_close_csv(app);
    wd_set_error_fallback(app, "no radio available");
}

/* ------------------------------------------------------------------ */
/* worker                                                              */
/* ------------------------------------------------------------------ */

static int32_t wd_worker(void* context) {
    WardrivingApp* app = context;
    uint32_t last_ui = 0;
    uint32_t last_flush = 0;
    uint32_t ui_wifi = 0, ui_ble = 0, ui_sg = 0, ui_freq = 0;
    int ui_rssi = 0;
    bool ui_rec = false, ui_err = false;
    uint8_t ui_mode = 0xFF, ui_active = 0xFF, ui_avail = 0xFF, ui_emu_tag = 0xFF;
    uint8_t ui_gps_sats = 0xFF;
    bool ui_gps_fix = false;

    while(!app->stop) {
        uint32_t now = furi_get_tick();

        if(app->start_req) {
            app->start_req = false;
            app->recording = false;
            if(app->mode == WdModeAll) {
                wd_all_start(app);
            } else {
                wd_session_start(app);
            }
            last_flush = now;
        }

        if(app->stop_req) {
            app->stop_req = false;
            wd_session_stop(app);
            wd_close_csv(app);
        }

        /* All mode: hand the radio over to the next one each slice. Stop is
         * checked first so a user BACK is never delayed by a handover. */
        if(app->recording && app->slice_req && !app->stop && !app->stop_req) {
            app->slice_req = false;
            if(app->mode == WdModeAll) {
                wd_slice_advance(app);
                now = furi_get_tick();
            } else {
                /* Mode changed away from All mid-session: plain one-radio
                 * session for the new mode. */
                wd_session_start(app);
                now = furi_get_tick();
            }
        }

        if(app->recording && app->mode == WdModeAll && app->active_mask &&
           (now - app->slice_tick) >= WD_SLICE_MS) {
            app->slice_req = true;
        }

        if(app->recording) {
            wd_radio_wifi_tick(app, now);
            wd_radio_ble_tick(app, now);
            wd_radio_sg_tick(app, now);
            if(last_flush == 0 || (now - last_flush) >= WD_CSV_FLUSH_MS) {
                wd_flush(app);
                last_flush = now ? now : 1;
            }
        } else {
            last_flush = 0;
        }

        if(last_ui == 0 || (now - last_ui) >= WD_UI_INTERVAL_MS) {
            last_ui = now ? now : 1;
            wd_led_update(app); /* cheap: only writes when the radio changes */
            bool err_before = ui_err;
            FuriHalGpsFix gps;
            const bool gps_fix = wd_gps_fix(&gps);
            const uint8_t gps_sats = gps_fix ? gps.satellites : 0;
            bool changed = (ui_wifi != app->wifi_count) || (ui_ble != app->ble_count) ||
                           (ui_sg != app->sg_count) || (ui_freq != app->sg_freq) ||
                           (ui_rssi != app->sg_rssi) || (ui_rec != app->recording) ||
                           (ui_mode != app->mode) || (ui_active != app->active_mask) ||
                           (ui_avail != app->avail_mask) || (ui_emu_tag != app->emu_tag_type) ||
                           (ui_gps_fix != gps_fix) || (ui_gps_sats != gps_sats);
            if(changed) {
                ui_wifi = app->wifi_count;
                ui_ble = app->ble_count;
                ui_sg = app->sg_count;
                ui_freq = app->sg_freq;
                ui_rssi = app->sg_rssi;
                ui_rec = app->recording;
                ui_mode = app->mode;
                ui_active = app->active_mask;
                ui_avail = app->avail_mask;
                ui_emu_tag = app->emu_tag_type;
                ui_gps_fix = gps_fix;
                ui_gps_sats = gps_sats;
            }
            bool errActive;
            with_view_model(
                app->view,
                WardrivingModel * m,
                {
                    m->wifi_count = ui_wifi;
                    m->ble_count = ui_ble;
                    m->sg_count = ui_sg;
                    m->sg_freq = ui_freq;
                    m->sg_rssi = ui_rssi;
                    m->recording = ui_rec;
                    m->mode = ui_mode;
                    m->active_mask = ui_active;
                    m->avail_mask = ui_avail;
                    m->emu_tag = ui_emu_tag;
                    m->gps_fix = ui_gps_fix;
                    m->gps_sats = ui_gps_sats;
                    m->sd_ok = true;
                    if(m->error[0] && m->error_until && now >= m->error_until) {
                        m->error[0] = 0;
                        m->error_until = 0;
                    }
                    errActive = (m->error[0] != 0);
                },
                changed || (err_before != errActive));
            ui_err = errActive;
        }

        furi_delay_ms(20);
    }

    wd_session_stop(app);
    wd_close_csv(app);
    return 0;
}

/* ------------------------------------------------------------------ */
/* view                                                                */
/* ------------------------------------------------------------------ */

static void wd_draw(Canvas* canvas, void* model) {
    WardrivingModel* m = model;
    char line[40];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontSecondary);

    canvas_draw_str(canvas, 1, 9, "WARDRIVING");
    if(m->recording && m->mode == WdModeAll) {
        /* All mode shows which radio owns this slice. */
        const char* cur = (m->active_mask & WD_RADIO_SG) ? "SUB" :
                          (m->active_mask & WD_RADIO_BLE) ? "BLE" :
                          (m->active_mask & WD_RADIO_WIFI) ? "WIFI" :
                                                            "..";
        snprintf(line, sizeof(line), "ALL %s REC", cur);
    } else {
        snprintf(line, sizeof(line), "%s%s", wd_mode_name(m->mode), m->recording ? " REC" : "");
    }
    canvas_draw_str_aligned(canvas, 127, 9, AlignRight, AlignBottom, line);
    canvas_draw_line(canvas, 0, 11, 127, 11);

    /* Row 2 and 3 describe the one radio that owns this session: the
     * counters of the other radios are never shown while recording. */
    if(!m->recording) {
        snprintf(line, sizeof(line), "OK to start recording");
        canvas_draw_str(canvas, 1, 23, line);
        snprintf(line, sizeof(line), "one radio at a time");
        canvas_draw_str(canvas, 1, 34, line);
    } else if(m->mode == WdModeEmulate) {
        snprintf(line, sizeof(line), "Emulating %s", wd_tracker_label(m->emu_tag));
        canvas_draw_str(canvas, 1, 23, line);
        snprintf(line, sizeof(line), "FindMy beacon active");
        canvas_draw_str(canvas, 1, 34, line);
    } else if(m->active_mask & WD_RADIO_SG) {
        snprintf(line, sizeof(line), "SUB-GHZ  %lu hits", (unsigned long)m->sg_count);
        canvas_draw_str(canvas, 1, 23, line);
        if(m->sg_freq) {
            snprintf(
                line,
                sizeof(line),
                "%lu.%03lu MHz  %d dBm",
                (unsigned long)(m->sg_freq / 1000000),
                (unsigned long)((m->sg_freq % 1000000) / 1000),
                m->sg_rssi);
        } else {
            snprintf(line, sizeof(line), "listening 315/433/868/915");
        }
        canvas_draw_str(canvas, 1, 34, line);
    } else if(m->active_mask & WD_RADIO_BLE) {
        snprintf(line, sizeof(line), "BLE  %lu devices", (unsigned long)m->ble_count);
        canvas_draw_str(canvas, 1, 23, line);
        snprintf(line, sizeof(line), "scanning 2.4 GHz");
        canvas_draw_str(canvas, 1, 34, line);
    } else if(m->active_mask & WD_RADIO_WIFI) {
        snprintf(line, sizeof(line), "WIFI  %lu APs", (unsigned long)m->wifi_count);
        canvas_draw_str(canvas, 1, 23, line);
        snprintf(line, sizeof(line), "scanning 2.4 GHz");
        canvas_draw_str(canvas, 1, 34, line);
    } else {
        snprintf(line, sizeof(line), "no radio");
        canvas_draw_str(canvas, 1, 23, line);
        snprintf(line, sizeof(line), "starting...");
        canvas_draw_str(canvas, 1, 34, line);
    }

    if(m->error[0]) {
        canvas_draw_str(canvas, 1, 45, m->error);
    } else if(m->file[0]) {
        canvas_draw_str(canvas, 1, 45, m->file);
    } else {
        canvas_draw_str(canvas, 1, 45, "no log yet");
    }

    /* Shares the file/error row: the 128x64 canvas has no sixth line and
     * every row above is full. Dropped for as long as that row's text is too
     * long to sit next to it. */
    char gps[16];
    const char* gps_str = "GPS: no fix";
    if(m->gps_fix) {
        snprintf(gps, sizeof(gps), "GPS: %u sats", (unsigned)m->gps_sats);
        gps_str = gps;
    }
    const char* row = m->error[0] ? m->error : (m->file[0] ? m->file : "no log yet");
    if(canvas_string_width(canvas, row) + 4 + canvas_string_width(canvas, gps_str) <= 126) {
        canvas_draw_str_aligned(canvas, 127, 45, AlignRight, AlignBottom, gps_str);
    }

    if(m->recording) {
        snprintf(line, sizeof(line), "OK stop   BACK exit");
    } else if(m->mode == WdModeEmulate) {
        snprintf(line, sizeof(line), "OK start  </> mode");
    } else if(m->mode == WdModeAll) {
        snprintf(line, sizeof(line), "OK start  <>/ switches");
    } else {
        snprintf(line, sizeof(line), "OK start  </> mode");
    }
    canvas_draw_str(canvas, 1, 58, line);
}

/* UI thread only flips state and posts requests; the worker does the actual
 * radio bring-up/teardown behind the heap gates. Idempotent: a second press
 * while the worker is busy is a no-op request re-check. */
static void wd_toggle(WardrivingApp* app) {
    if(!app->recording) {
        if(app->start_req) return; /* worker is mid bring-up */
        app->recording = true;
        app->start_req = true;
    } else {
        if(app->stop_req || app->stop) return; /* mid teardown, or exiting */
        app->recording = false;
        app->stop_req = true;
    }
    with_view_model(
        app->view,
        WardrivingModel * m,
        {
            m->recording = app->recording;
            m->mode = app->mode;
        },
        true);
}

static void wd_mode_cycle(WardrivingApp* app, int dir) {
    if(app->recording || app->start_req) return; /* change before starting */
    int mode = (int)app->mode + dir;
    if(mode < 0) mode = WdModeCount - 1;
    if(mode >= WdModeCount) mode = 0;
    app->mode = (uint8_t)mode;
    with_view_model(
        app->view,
        WardrivingModel * m,
        { m->mode = app->mode; },
        true);
}

#define WD_EVENT_OPEN_SETTINGS 1U

static void wd_settings_apply_text(VariableItem* item, bool value) {
    variable_item_set_current_value_index(item, value ? 1 : 0);
    variable_item_set_current_value_text(item, value ? "Yes" : "No");
}

static void wd_settings_save_map_changed(VariableItem* item) {
    WardrivingApp* app = variable_item_get_context(item);
    app->save_map = variable_item_get_current_value_index(item) != 0;
    wd_settings_apply_text(item, app->save_map);
    wd_findmy_save(app);
}

static void wd_settings_tag_type_changed(VariableItem* item) {
    WardrivingApp* app = variable_item_get_context(item);
    /* Index 0/1/2 -> AirTag/Google/Samsung (WdTrackerNone is not offered). */
    app->emu_tag_type = (uint8_t)(variable_item_get_current_value_index(item) + 1);
    variable_item_set_current_value_text(item, wd_tracker_label(app->emu_tag_type));
    wd_findmy_save(app);
}

static void wd_settings_open(WardrivingApp* app) {
    VariableItemList* list = app->settings_view;
    variable_item_list_reset(list);
    variable_item_list_set_header(list, "FindMy Settings");

    VariableItem* item = variable_item_list_add(
        list, "Save map on detect", 2, wd_settings_save_map_changed, app);
    wd_settings_apply_text(item, app->save_map != 0);

    VariableItem* emu_item =
        variable_item_list_add(list, "Emulate Tag", 3, wd_settings_tag_type_changed, app);
    const uint8_t idx = (app->emu_tag_type >= WdTrackerAirTag && app->emu_tag_type <= WdTrackerSamsung) ?
                            (uint8_t)(app->emu_tag_type - 1) :
                            0;
    variable_item_set_current_value_index(emu_item, idx);
    variable_item_set_current_value_text(emu_item, wd_tracker_label((uint8_t)(idx + 1)));

    view_dispatcher_switch_to_view(app->dispatcher, 1);
}

static bool wd_custom_event(void* context, uint32_t event) {
    WardrivingApp* app = context;
    if(event == WD_EVENT_OPEN_SETTINGS) {
        wd_settings_open(app);
        return true;
    }
    return false;
}

static bool wd_nav_event(void* context) {
    WardrivingApp* app = context;
    view_dispatcher_switch_to_view(app->dispatcher, 0);
    return true;
}

static bool wd_input(InputEvent* event, void* context) {
    WardrivingApp* app = context;
    if(event->type == InputTypeShort && event->key == InputKeyOk) {
        wd_toggle(app);
        return true;
    }
    if(event->type == InputTypeLong && event->key == InputKeyOk) {
        if(!app->recording && !app->start_req) {
            view_dispatcher_send_custom_event(app->dispatcher, WD_EVENT_OPEN_SETTINGS);
        }
        return true;
    }
    if(event->type == InputTypeShort && event->key == InputKeyLeft) {
        wd_mode_cycle(app, -1);
        return true;
    }
    if(event->type == InputTypeShort && event->key == InputKeyRight) {
        wd_mode_cycle(app, 1);
        return true;
    }
    if((event->type == InputTypeShort || event->type == InputTypeLong) &&
       event->key == InputKeyBack) {
        app->recording = false;
        app->stop_req = true; /* worker (or its exit teardown) releases radios */
        app->slice_req = false;
        view_dispatcher_stop(app->dispatcher);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* app                                                                 */
/* ------------------------------------------------------------------ */

int32_t wardriving_app(void* p) {
    UNUSED(p);

    if(!wd_app_have_ram()) {
        wd_show_low_ram();
        return 0;
    }

    bool used_psram = false;
    WardrivingApp* app =
        furi_hal_psram_calloc_gate(1, sizeof(WardrivingApp), 1, &used_psram, NULL, NULL);
    if(!app) {
        wd_show_low_ram();
        return 0;
    }
    app->worker =
        furi_thread_alloc_ex("Wardriving", 12 * 1024, wd_worker, app);
    if(!app->worker) {
        FURI_LOG_W(TAG, "worker thread alloc failed");
        furi_hal_psram_free(app);
        wd_show_low_ram();
        return 0;
    }
    app->mode = WdModeAll;
    app->csv_lock = furi_mutex_alloc(FuriMutexTypeNormal);
    app->storage = furi_record_open(RECORD_STORAGE);
    app->gui = furi_record_open(RECORD_GUI);
    wd_findmy_load(app);

    app->view = view_alloc();
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(WardrivingModel));
    view_set_context(app->view, app);
    view_set_draw_callback(app->view, wd_draw);
    view_set_input_callback(app->view, wd_input);

    app->settings_view = variable_item_list_alloc();

    app->dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->dispatcher, wd_custom_event);
    view_dispatcher_set_navigation_event_callback(app->dispatcher, wd_nav_event);
    view_dispatcher_attach_to_gui(app->dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_add_view(app->dispatcher, 0, app->view);
    view_dispatcher_add_view(app->dispatcher, 1, variable_item_list_get_view(app->settings_view));
    view_dispatcher_switch_to_view(app->dispatcher, 0);

    with_view_model(
        app->view,
        WardrivingModel * m,
        {
            memset(m, 0, sizeof(WardrivingModel));
            m->sd_ok = true;
            m->mode = app->mode;
            m->emu_tag = app->emu_tag_type;
        },
        true);

    /* 12 KB worker stack: this thread drives esp_wifi_init/scan plus SubGHz,
     * and the port's WiFi worker uses a 16 KB task stack for the same calls. */
    furi_thread_start(app->worker);

    view_dispatcher_run(app->dispatcher);

    app->stop = true;
    furi_thread_join(app->worker);
    furi_thread_free(app->worker);

    wd_session_stop(app);
    wd_close_csv(app);

    view_dispatcher_remove_view(app->dispatcher, 1);
    view_dispatcher_remove_view(app->dispatcher, 0);
    variable_item_list_free(app->settings_view);
    view_free(app->view);
    view_dispatcher_free(app->dispatcher);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_STORAGE);
    furi_mutex_free(app->csv_lock);
    furi_hal_psram_free(app);
    return 0;
}
