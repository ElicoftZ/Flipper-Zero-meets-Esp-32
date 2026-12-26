/* Web-Filesystem — HTTP file server for the SD card.
 *
 * Ported from Sor3nt v2.0.0 Web-Filesystem (GPL-3.0). The raw lwIP HTTP server
 * follows the local hand-rolled pattern in applications/main/streaming/
 * dlna_render.c: a dedicated static FreeRTOS task with bounded request/chunk
 * buffers, one connection at a time, and no whole-file buffering in RAM.
 * Filesystem access is confined to /ext and rejects any traversal segment. */

#include "wlan_webfs.h"
#include "wlan_hal.h"
#include "wlan_mitm_server.h"

#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <furi_hal_memory.h>
#include <sdkconfig.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <furi.h>
#include <furi_hal_rtc.h>
#include <btshim.h>
#include <storage/storage.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>

#define TAG "WlanWebFs"

#define WEBFS_DIR         "/ext/webfs"
#define WEBFS_CONFIG      "/ext/webfs/config.txt"
#define WEBFS_INDEX_PATH  "/ext/webfs/index.html"
#define WEBFS_HTTP_PORT   80
#define WEBFS_REQ_BUF     1024
#define WEBFS_PATH_MAX    240

/* Bounded chunk buffer and static-task stack. PSRAM boards (T-Embed) keep the
 * HTTP worker stack and IO chunk in PSRAM; the no-PSRAM Cardputer uses the
 * smaller internal sizes below. The TCB stays in internal RAM (FreeRTOS asserts
 * on it). */
#define WEBFS_STACK_PSRAM_BYTES    (12 * 1024)
#define WEBFS_STACK_INTERNAL_BYTES (10 * 1024)
#define WEBFS_IO_CHUNK_PSRAM       8192
#define WEBFS_IO_CHUNK_INTERNAL    4096

#define WEBFS_MIN_FREE_INTERNAL FURI_HAL_MEMORY_WIFI_CORE_MIN_FREE_INTERNAL
#define WEBFS_MIN_LARGEST_INTERNAL FURI_HAL_MEMORY_WIFI_CORE_MIN_LARGEST_INTERNAL

/* STA mode runs beside an already-started WiFi stack: the HTTP task stack, its
 * TCB and the bounded IO chunk are all that is allocated here. Refuse below
 * this and show "Not enough RAM" on the info screen. */
#define WEBFS_STA_MIN_FREE_INTERNAL \
    (WEBFS_STACK_INTERNAL_BYTES + WEBFS_IO_CHUNK_INTERNAL + 4096)
#define WEBFS_STA_MIN_LARGEST_INTERNAL (WEBFS_STACK_INTERNAL_BYTES + 2048)
#define WEBFS_STA_PSRAM_MIN_FREE_INTERNAL (8 * 1024)
#define WEBFS_STA_PSRAM_MIN_LARGEST_INTERNAL (4 * 1024)

/* ---- state ------------------------------------------------ */

static volatile bool s_running = false;
static volatile bool s_is_ap = false;
static volatile WlanWebFsError s_error = WlanWebFsErrorNone;
static volatile WlanWebFsActivity s_activity = WlanWebFsActivityNone;
static volatile uint32_t s_done = 0;
static volatile uint32_t s_total = 0;
static volatile uint8_t s_percent = 0;

static char s_ip[16] = "0.0.0.0";
static volatile int s_clients = 0;

static esp_netif_t* s_ap_netif = NULL;
static volatile bool s_ap_started = false;
static volatile bool s_evt_registered = false;
static bool s_bt_was_on = false;
static FuriHalMemoryRadioSession s_wifi_core_session =
    FURI_HAL_MEMORY_RADIO_SESSION_NONE;

/* ---- HTTP server task state ------------------------------- */

static volatile bool s_http_run = false;
static volatile TaskHandle_t s_http_task = NULL;
static StackType_t* s_http_stack = NULL;
static size_t s_http_stack_words = 0;
static StaticTask_t* s_http_tcb = NULL;
static volatile int s_listen_sock = -1;
static volatile int s_client_sock = -1;

/* Single bounded IO buffer, used by one request at a time (the HTTP task
 * serves one connection at a time). Also used to assemble bounded JSON
 * listing chunks, so no file content is ever buffered whole. */
static uint8_t* s_io_buf = NULL;
static int s_io_buf_size = 0;
static bool s_io_psram = false;

static inline uint16_t nbo16(uint16_t x) {
    return (uint16_t)((x >> 8) | (x << 8));
}

static uint32_t clamp_u32(uint64_t value) {
    return value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
}

/* ---- status / progress ------------------------------------ */

static void status_clear(void) {
    s_error = WlanWebFsErrorNone;
    s_activity = WlanWebFsActivityNone;
    s_done = 0;
    s_total = 0;
    s_percent = 0;
}

static void status_begin(WlanWebFsActivity activity) {
    s_error = WlanWebFsErrorNone;
    s_activity = activity;
    s_done = 0;
    s_total = 0;
    s_percent = 0;
}

static void status_progress(uint64_t done, uint64_t total) {
    s_done = clamp_u32(done);
    s_total = clamp_u32(total);
    if(total > 0) {
        uint64_t pct = (done * 100ULL) / total;
        if(pct > 100ULL) pct = 100ULL;
        s_percent = (uint8_t)pct;
    } else {
        s_percent = 0;
    }
}

static void status_count(uint32_t count) {
    s_done = count;
    s_total = 0;
    s_percent = 0;
}

static void status_end(void) {
    s_activity = WlanWebFsActivityNone;
    s_done = 0;
    s_total = 0;
    s_percent = 0;
}

static void status_fail(WlanWebFsError error) {
    s_error = error;
    s_activity = WlanWebFsActivityNone;
    s_done = 0;
    s_total = 0;
    s_percent = 0;
}

const char* wlan_webfs_activity_text(WlanWebFsActivity activity) {
    switch(activity) {
    case WlanWebFsActivityServe:
        return "Serving page";
    case WlanWebFsActivityList:
        return "Listing files";
    case WlanWebFsActivityDownload:
        return "Downloading";
    case WlanWebFsActivityUpload:
        return "Uploading";
    case WlanWebFsActivityRename:
        return "Renaming";
    case WlanWebFsActivityDelete:
        return "Deleting";
    case WlanWebFsActivityMkdir:
        return "Creating folder";
    default:
        return "Ready";
    }
}

const char* wlan_webfs_error_text(WlanWebFsError error) {
    switch(error) {
    case WlanWebFsErrorBusy:
        return "Already running";
    case WlanWebFsErrorPortal:
        return "Evil Portal busy";
    case WlanWebFsErrorHttpBusy:
        return "MITM server busy";
    case WlanWebFsErrorNoWifi:
        return "WiFi not connected";
    case WlanWebFsErrorHeap:
        return "Not enough RAM";
    case WlanWebFsErrorWifiInit:
        return "WiFi init failed";
    case WlanWebFsErrorWifiStart:
        return "WiFi start failed";
    case WlanWebFsErrorApStart:
        return "AP start failed";
    case WlanWebFsErrorHttpStart:
        return "HTTP start failed";
    case WlanWebFsErrorDispatch:
        return "WiFi worker busy";
    case WlanWebFsErrorSdOpen:
        return "SD open failed";
    case WlanWebFsErrorSdRead:
        return "SD read failed";
    case WlanWebFsErrorSdWrite:
        return "SD write failed";
    case WlanWebFsErrorSdDelete:
        return "SD delete failed";
    case WlanWebFsErrorSdRename:
        return "SD rename failed";
    case WlanWebFsErrorSdMkdir:
        return "SD mkdir failed";
    case WlanWebFsErrorHttpRecv:
        return "HTTP recv failed";
    case WlanWebFsErrorHttpSend:
        return "HTTP send failed";
    case WlanWebFsErrorBadPath:
        return "Bad path";
    case WlanWebFsErrorBadRequest:
        return "Bad request";
    default:
        return "Ready";
    }
}

/* ---- config (/ext/webfs/config.txt) ----------------------- */

static void copy_bounded(char* out, const char* value, size_t max_with_nul) {
    if(!out || max_with_nul == 0) return;
    size_t n = value ? strnlen(value, max_with_nul - 1) : 0;
    if(n) memcpy(out, value, n);
    out[n] = '\0';
}

bool wlan_webfs_config_load(char* ssid_out, char* pw_out) {
    if(!ssid_out || !pw_out) return false;
    copy_bounded(ssid_out, WLAN_WEBFS_DEFAULT_SSID, WLAN_WEBFS_SSID_MAX + 1);
    copy_bounded(pw_out, WLAN_WEBFS_DEFAULT_PW, WLAN_WEBFS_PW_MAX + 1);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* f = storage_file_alloc(storage);
    if(f && storage_file_open(f, WEBFS_CONFIG, FSAM_READ, FSOM_OPEN_EXISTING)) {
        uint64_t sz = storage_file_size(f);
        if(sz > 0 && sz < 1024) {
            char buf[1024];
            size_t got = storage_file_read(f, buf, (size_t)sz);
            buf[got] = '\0';
            const char* p = buf;
            while(*p) {
                const char* nl = strchr(p, '\n');
                size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
                if(line_len > 0 && p[0] != '#') {
                    const char* eq = memchr(p, '=', line_len);
                    if(eq) {
                        size_t klen = (size_t)(eq - p);
                        const char* val = eq + 1;
                        size_t vlen = line_len - klen - 1;
                        while(vlen && (val[vlen - 1] == '\r' || val[vlen - 1] == ' ')) vlen--;
                        while(vlen && (val[0] == ' ' || val[0] == '\t')) {
                            val++;
                            vlen--;
                        }
                        if(klen == 4 && memcmp(p, "ssid", 4) == 0 && vlen > 0) {
                            size_t c = vlen < WLAN_WEBFS_SSID_MAX ?
                                           vlen :
                                           WLAN_WEBFS_SSID_MAX;
                            memcpy(ssid_out, val, c);
                            ssid_out[c] = '\0';
                        } else if(klen == 8 && memcmp(p, "password", 8) == 0) {
                            size_t c = vlen < WLAN_WEBFS_PW_MAX ?
                                           vlen :
                                           WLAN_WEBFS_PW_MAX;
                            memcpy(pw_out, val, c);
                            pw_out[c] = '\0';
                        }
                    }
                }
                p = nl ? nl + 1 : p + line_len;
            }
        }
        storage_file_close(f);
    }
    if(f) storage_file_free(f);
    furi_record_close(RECORD_STORAGE);
    return true;
}

bool wlan_webfs_config_save(const char* ssid, const char* pw) {
    if(!ssid) ssid = WLAN_WEBFS_DEFAULT_SSID;
    if(!pw) pw = "";

    char buf[160];
    int len = snprintf(
        buf, sizeof(buf), "ssid=%.32s\npassword=%.63s\n", ssid, pw);
    if(len <= 0 || len >= (int)sizeof(buf)) return false;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, WEBFS_DIR);
    File* f = storage_file_alloc(storage);
    bool ok = false;
    if(f && storage_file_open(f, WEBFS_CONFIG, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        ok = storage_file_write(f, buf, (size_t)len) == (size_t)len;
        storage_file_close(f);
    }
    if(f) storage_file_free(f);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

/* ---- HTTP helpers ---------------------------------------- */

static int hex_val(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* %XX decode only; '+' stays literal (the UI uses encodeURIComponent). */
static bool url_decode(const char* in, size_t in_len, char* out, size_t out_max) {
    if(!out || out_max == 0) return false;
    size_t o = 0;
    for(size_t i = 0; i < in_len;) {
        uint8_t c;
        if(in[i] == '%' && i + 2 < in_len) {
            int h = hex_val(in[i + 1]);
            int l = hex_val(in[i + 2]);
            if(h >= 0 && l >= 0) {
                c = (uint8_t)((h << 4) | l);
                i += 3;
            } else {
                c = (uint8_t)in[i++];
            }
        } else {
            c = (uint8_t)in[i++];
        }
        if(c == 0) return false;
        if(o + 1 >= out_max) return false;
        out[o++] = (char)c;
    }
    out[o] = '\0';
    return true;
}

static bool query_get(const char* query, const char* key, char* out, size_t out_max) {
    if(!query || !query[0]) return false;
    size_t klen = strlen(key);
    const char* p = query;
    while(*p) {
        const char* amp = strchr(p, '&');
        size_t pair_len = amp ? (size_t)(amp - p) : strlen(p);
        if(pair_len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char* val = p + klen + 1;
            size_t vlen = pair_len - klen - 1;
            return url_decode(val, vlen, out, out_max);
        }
        if(!amp) break;
        p = amp + 1;
    }
    return false;
}

static bool header_content_length(const char* req, uint64_t* out) {
    if(!out) return false;
    const char* p = strstr(req, "\r\n");
    if(!p) return false;
    p += 2;
    while(*p) {
        if(p[0] == '\r' && p[1] == '\n') break;
        const char* eol = strstr(p, "\r\n");
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
        if(line_len > 15 && strncasecmp(p, "Content-Length:", 15) == 0) {
            const char* v = p + 15;
            const char* end = p + line_len;
            while(v < end && (*v == ' ' || *v == '\t')) v++;
            uint64_t n = 0;
            while(v < end && *v >= '0' && *v <= '9') {
                if(n > (UINT64_MAX - 9ULL) / 10ULL) return false;
                n = n * 10ULL + (uint64_t)(*v - '0');
                v++;
            }
            while(v < end && (*v == ' ' || *v == '\t')) v++;
            if(v != end) return false;
            *out = n;
            return true;
        }
        if(!eol) break;
        p = eol + 2;
    }
    return false;
}

/* Confine access to /ext (or /ext/...), rejecting traversal and bad segments. */
static bool path_valid(const char* p) {
    if(!p || strncmp(p, "/ext", 4) != 0) return false;
    if(p[4] != '\0' && p[4] != '/') return false;
    size_t len = strlen(p);
    if(len >= WEBFS_PATH_MAX) return false;
    if(len == 4) return true;
    if(p[len - 1] == '/') return false;

    const char* s = p;
    while(*s) {
        if(*s == '/') {
            s++;
            if(*s == '\0' || *s == '/') return false;
            continue;
        }
        const char* seg = s;
        while(*s && *s != '/') {
            unsigned char c = (unsigned char)*s;
            if(c < 0x20 || c == 0x7F || c == '\\') return false;
            s++;
        }
        size_t seg_len = (size_t)(s - seg);
        if(seg_len == 1 && seg[0] == '.') return false;
        if(seg_len == 2 && seg[0] == '.' && seg[1] == '.') return false;
    }
    return true;
}

static void path_trim_trailing_slash(char* p) {
    if(!p) return;
    size_t n = strlen(p);
    while(n > 4 && p[n - 1] == '/') p[--n] = '\0';
}

static size_t json_escape_append(char* out, size_t out_max, size_t o, const char* in) {
    if(!out || out_max == 0) return 0;
    for(size_t i = 0; in[i] && o + 7 < out_max; i++) {
        unsigned char c = (unsigned char)in[i];
        if(c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if(c == '\n') {
            out[o++] = '\\';
            out[o++] = 'n';
        } else if(c == '\r') {
            out[o++] = '\\';
            out[o++] = 'r';
        } else if(c == '\t') {
            out[o++] = '\\';
            out[o++] = 't';
        } else if(c < 0x20) {
            static const char hex[] = "0123456789abcdef";
            out[o++] = '\\';
            out[o++] = 'u';
            out[o++] = '0';
            out[o++] = '0';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 0x0F];
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    return o;
}

static bool send_all(int sock, const void* data, size_t len) {
    const uint8_t* p = data;
    while(len > 0) {
        int n = lwip_send(sock, p, len, 0);
        if(n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool http_send_response(
    int sock,
    int code,
    const char* status,
    const char* content_type,
    const char* body) {
    char hdr[256];
    size_t blen = body ? strlen(body) : 0;
    int n = snprintf(
        hdr,
        sizeof(hdr),
        "HTTP/1.1 %d %.31s\r\n"
        "Content-Type: %.63s\r\n"
        "Content-Length: %u\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        code,
        status,
        content_type,
        (unsigned)blen);
    if(n <= 0 || n >= (int)sizeof(hdr)) return false;
    if(!send_all(sock, hdr, (size_t)n)) return false;
    return blen ? send_all(sock, body, blen) : true;
}

static bool http_send_text(int sock, int code, const char* status, const char* body) {
    return http_send_response(sock, code, status, "text/plain; charset=utf-8", body);
}

static bool http_send_file_headers(
    int sock,
    const char* content_type,
    uint64_t size,
    const char* download_name) {
    char hdr[384];
    char cd[160];
    cd[0] = '\0';
    if(download_name) {
        char safe[96];
        size_t j = 0;
        for(size_t i = 0; download_name[i] && j + 1 < sizeof(safe); i++) {
            unsigned char c = (unsigned char)download_name[i];
            safe[j++] = (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') ? (char)c : '_';
        }
        safe[j] = '\0';
        snprintf(cd, sizeof(cd), "Content-Disposition: attachment; filename=\"%s\"\r\n", safe);
    }
    int n = snprintf(
        hdr,
        sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %.63s\r\n"
        "Content-Length: %llu\r\n"
        "Cache-Control: no-store\r\n"
        "%.159s"
        "Connection: close\r\n\r\n",
        content_type,
        (unsigned long long)size,
        cd);
    if(n <= 0 || n >= (int)sizeof(hdr)) return false;
    return send_all(sock, hdr, (size_t)n);
}

static bool http_chunked_begin(int sock, const char* content_type) {
    char hdr[192];
    int n = snprintf(
        hdr,
        sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %.63s\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        content_type);
    if(n <= 0 || n >= (int)sizeof(hdr)) return false;
    return send_all(sock, hdr, (size_t)n);
}

static bool http_chunk_send(int sock, const char* data, size_t len) {
    if(len == 0) return true;
    char sz[16];
    int n = snprintf(sz, sizeof(sz), "%x\r\n", (unsigned)len);
    if(n <= 0 || n >= (int)sizeof(sz)) return false;
    return send_all(sock, sz, (size_t)n) && send_all(sock, data, len) &&
           send_all(sock, "\r\n", 2);
}

static bool http_chunk_end(int sock) {
    return send_all(sock, "0\r\n\r\n", 5);
}

/* ---- HTTP handlers --------------------------------------- */

static bool webfs_serve_index(int sock, Storage* storage) {
    status_begin(WlanWebFsActivityServe);
    File* f = storage_file_alloc(storage);
    if(!f) {
        status_fail(WlanWebFsErrorSdOpen);
        http_send_text(sock, 500, "Internal Server Error", "open failed");
        return true;
    }
    if(!storage_file_open(f, WEBFS_INDEX_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        storage_file_free(f);
        status_fail(WlanWebFsErrorSdOpen);
        static const char placeholder[] =
            "<!doctype html><meta charset=utf-8><title>Web-Filesystem</title>"
            "<h2>Web-Filesystem</h2><p>Place <code>/ext/webfs/index.html</code> "
            "on the SD card.</p>";
        bool sent = http_send_response(
            sock, 200, "OK", "text/html; charset=utf-8", placeholder);
        if(!sent) status_fail(WlanWebFsErrorHttpSend);
        return sent;
    }

    uint64_t total = storage_file_size(f);
    if(!http_send_file_headers(sock, "text/html; charset=utf-8", total, NULL)) {
        storage_file_close(f);
        storage_file_free(f);
        status_fail(WlanWebFsErrorHttpSend);
        return false;
    }
    status_progress(0, total);

    uint64_t done = 0;
    bool ok = true;
    while(done < total && s_http_run) {
        uint64_t remain = total - done;
        size_t want = remain > (uint64_t)s_io_buf_size ? (size_t)s_io_buf_size : (size_t)remain;
        size_t got = storage_file_read(f, s_io_buf, want);
        if(got == 0) {
            status_fail(WlanWebFsErrorSdRead);
            ok = false;
            break;
        }
        if(!send_all(sock, s_io_buf, got)) {
            status_fail(WlanWebFsErrorHttpSend);
            ok = false;
            break;
        }
        done += got;
        status_progress(done, total);
    }
    storage_file_close(f);
    storage_file_free(f);
    if(ok && done == total) status_end();
    return ok;
}

static bool webfs_handle_list(int sock, Storage* storage, const char* query) {
    char path[WEBFS_PATH_MAX];
    if(!query_get(query, "path", path, sizeof(path))) {
        strcpy(path, "/ext");
    } else {
        path_trim_trailing_slash(path);
    }
    if(!path_valid(path)) {
        status_fail(WlanWebFsErrorBadPath);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }

    status_begin(WlanWebFsActivityList);
    File* dir = storage_file_alloc(storage);
    if(!dir) {
        status_fail(WlanWebFsErrorSdOpen);
        http_send_text(sock, 500, "Internal Server Error", "open failed");
        return true;
    }
    if(!storage_dir_open(dir, path)) {
        storage_file_free(dir);
        status_fail(WlanWebFsErrorSdOpen);
        http_send_text(sock, 404, "Not Found", "not a directory");
        return true;
    }
    if(!http_chunked_begin(sock, "application/json")) {
        storage_dir_close(dir);
        storage_file_free(dir);
        status_fail(WlanWebFsErrorHttpSend);
        return true;
    }

    char* out = (char*)s_io_buf;
    size_t cap = (size_t)s_io_buf_size;
    size_t o = 0;
    bool ok = true;
    int n = snprintf(out, cap, "{\"path\":\"");
    if(n > 0) o = (size_t)n;
    o = json_escape_append(out, cap, o, path);
    n = snprintf(out + o, cap - o, "\",\"entries\":[");
    if(n <= 0 || (size_t)n >= cap - o) {
        ok = false;
    } else {
        o += (size_t)n;
        if(!http_chunk_send(sock, out, o)) {
            status_fail(WlanWebFsErrorHttpSend);
            ok = false;
        }
    }

    char name[256];
    FileInfo info;
    bool first = true;
    uint32_t count = 0;
    while(ok && storage_dir_read(dir, &info, name, sizeof(name))) {
        if(name[0] == '\0') continue;
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;

        bool is_dir = (info.flags & FSF_DIRECTORY) != 0;
        o = 0;
        n = snprintf(out, cap, "%s{\"name\":\"", first ? "" : ",");
        if(n <= 0 || (size_t)n >= cap) {
            ok = false;
            break;
        }
        o = (size_t)n;
        o = json_escape_append(out, cap, o, name);
        n = snprintf(
            out + o,
            cap - o,
            "\",\"dir\":%s,\"size\":%llu}",
            is_dir ? "true" : "false",
            is_dir ? 0ULL : (unsigned long long)info.size);
        if(n <= 0 || (size_t)n >= cap - o) {
            ok = false;
            break;
        }
        o += (size_t)n;
        if(!http_chunk_send(sock, out, o)) {
            status_fail(WlanWebFsErrorHttpSend);
            ok = false;
            break;
        }
        first = false;
        count++;
        status_count(count);
    }

    if(ok) {
        if(!http_chunk_send(sock, "]}", 2) || !http_chunk_end(sock)) {
            status_fail(WlanWebFsErrorHttpSend);
            ok = false;
        }
    }
    if(ok) {
        FS_Error dir_err = storage_file_get_error(dir);
        if(dir_err != FSE_NOT_EXIST && dir_err != FSE_OK) {
            status_fail(WlanWebFsErrorSdRead);
            ok = false;
        }
    }
    if(!ok && s_error == WlanWebFsErrorNone) status_fail(WlanWebFsErrorHttpSend);
    storage_dir_close(dir);
    storage_file_free(dir);
    if(ok) status_end();
    return ok;
}

static bool webfs_handle_download(int sock, Storage* storage, const char* query) {
    char path[WEBFS_PATH_MAX];
    if(!query_get(query, "path", path, sizeof(path))) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }
    path_trim_trailing_slash(path);
    if(!path_valid(path) || strcmp(path, "/ext") == 0) {
        status_fail(WlanWebFsErrorBadPath);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }

    status_begin(WlanWebFsActivityDownload);
    FileInfo fi;
    if(storage_common_stat(storage, path, &fi) != FSE_OK) {
        status_fail(WlanWebFsErrorSdOpen);
        http_send_text(sock, 404, "Not Found", "not found");
        return true;
    }
    if(fi.flags & FSF_DIRECTORY) {
        status_fail(WlanWebFsErrorSdOpen);
        http_send_text(sock, 400, "Bad Request", "not a file");
        return true;
    }

    File* f = storage_file_alloc(storage);
    if(!f) {
        status_fail(WlanWebFsErrorSdOpen);
        http_send_text(sock, 500, "Internal Server Error", "open failed");
        return true;
    }
    if(!storage_file_open(f, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        storage_file_free(f);
        status_fail(WlanWebFsErrorSdOpen);
        http_send_text(sock, 404, "Not Found", "not found");
        return true;
    }

    uint64_t total = storage_file_size(f);
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if(!http_send_file_headers(sock, "application/octet-stream", total, base)) {
        storage_file_close(f);
        storage_file_free(f);
        status_fail(WlanWebFsErrorHttpSend);
        return false;
    }
    status_progress(0, total);

    uint64_t done = 0;
    bool ok = true;
    while(done < total && s_http_run) {
        uint64_t remain = total - done;
        size_t want = remain > (uint64_t)s_io_buf_size ? (size_t)s_io_buf_size : (size_t)remain;
        size_t got = storage_file_read(f, s_io_buf, want);
        if(got == 0) {
            status_fail(WlanWebFsErrorSdRead);
            ok = false;
            break;
        }
        if(!send_all(sock, s_io_buf, got)) {
            status_fail(WlanWebFsErrorHttpSend);
            ok = false;
            break;
        }
        done += got;
        status_progress(done, total);
    }
    storage_file_close(f);
    storage_file_free(f);
    if(ok && done == total) status_end();
    return ok;
}

static bool webfs_handle_upload(
    int sock,
    Storage* storage,
    const char* query,
    const char* req,
    size_t req_len,
    size_t body_off) {
    char path[WEBFS_PATH_MAX];
    if(!query_get(query, "path", path, sizeof(path))) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }
    path_trim_trailing_slash(path);
    if(!path_valid(path) || strcmp(path, "/ext") == 0) {
        status_fail(WlanWebFsErrorBadPath);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }

    uint64_t content_len = 0;
    if(!header_content_length(req, &content_len)) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 411, "Length Required", "missing length");
        return true;
    }

    FileInfo fi;
    if(storage_common_stat(storage, path, &fi) == FSE_OK && (fi.flags & FSF_DIRECTORY)) {
        status_fail(WlanWebFsErrorSdWrite);
        http_send_text(sock, 400, "Bad Request", "is a directory");
        return true;
    }

    status_begin(WlanWebFsActivityUpload);
    status_progress(0, content_len);

    /* A large upload may pause longer between chunks than the short header
     * timeout; give the body its own bounded 10 s no-data window. */
    struct timeval body_tv = {.tv_sec = 10, .tv_usec = 0};
    lwip_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &body_tv, sizeof(body_tv));

    File* f = storage_file_alloc(storage);
    if(!f) {
        status_fail(WlanWebFsErrorSdWrite);
        http_send_text(sock, 500, "Internal Server Error", "open failed");
        return true;
    }
    if(!storage_file_open(f, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(f);
        status_fail(WlanWebFsErrorSdWrite);
        http_send_text(sock, 500, "Internal Server Error", "open failed");
        return true;
    }

    uint64_t done = 0;
    bool ok = true;

    /* The first recv may already contain the start of the request body. */
    if(body_off < req_len) {
        size_t have = req_len - body_off;
        if((uint64_t)have > content_len) have = (size_t)content_len;
        if(have > 0) {
            if(storage_file_write(f, req + body_off, have) != have) {
                status_fail(WlanWebFsErrorSdWrite);
                ok = false;
            } else {
                done += have;
                status_progress(done, content_len);
            }
        }
    }

    while(ok && done < content_len && s_http_run) {
        uint64_t remain = content_len - done;
        size_t want = remain > (uint64_t)s_io_buf_size ? (size_t)s_io_buf_size : (size_t)remain;
        int r = lwip_recv(sock, s_io_buf, want, 0);
        if(r <= 0) {
            status_fail(WlanWebFsErrorHttpRecv);
            ok = false;
            break;
        }
        if(storage_file_write(f, s_io_buf, (size_t)r) != (size_t)r) {
            status_fail(WlanWebFsErrorSdWrite);
            ok = false;
            break;
        }
        done += (uint64_t)r;
        status_progress(done, content_len);
    }

    storage_file_close(f);
    storage_file_free(f);
    if(!ok || done != content_len) {
        /* Do not leave a half-written file on the card. */
        storage_common_remove(storage, path);
        if(ok) {
            status_fail(WlanWebFsErrorHttpRecv);
            ok = false;
        }
        http_send_text(sock, 500, "Internal Server Error", "write failed");
        return false;
    }
    if(!http_send_text(sock, 200, "OK", "ok")) {
        status_fail(WlanWebFsErrorHttpSend);
        return false;
    }
    status_end();
    return true;
}

static bool webfs_handle_rename(int sock, Storage* storage, const char* query) {
    char oldp[WEBFS_PATH_MAX];
    char newp[WEBFS_PATH_MAX];
    if(!query_get(query, "old", oldp, sizeof(oldp)) ||
       !query_get(query, "new", newp, sizeof(newp))) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }
    path_trim_trailing_slash(oldp);
    path_trim_trailing_slash(newp);
    if(!path_valid(oldp) || !path_valid(newp) || strcmp(oldp, "/ext") == 0 ||
       strcmp(newp, "/ext") == 0) {
        status_fail(WlanWebFsErrorBadPath);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }

    status_begin(WlanWebFsActivityRename);
    FS_Error err = storage_common_rename(storage, oldp, newp);
    if(err != FSE_OK) {
        status_fail(WlanWebFsErrorSdRename);
        http_send_text(sock, 500, "Internal Server Error", storage_error_get_desc(err));
        return true;
    }
    if(!http_send_text(sock, 200, "OK", "ok")) {
        status_fail(WlanWebFsErrorHttpSend);
        return false;
    }
    status_end();
    return true;
}

static bool webfs_handle_delete(int sock, Storage* storage, const char* query) {
    char path[WEBFS_PATH_MAX];
    if(!query_get(query, "path", path, sizeof(path))) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }
    path_trim_trailing_slash(path);
    if(!path_valid(path)) {
        status_fail(WlanWebFsErrorBadPath);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }
    if(strcmp(path, "/ext") == 0) {
        status_fail(WlanWebFsErrorBadPath);
        http_send_text(sock, 400, "Bad Request", "refused");
        return true;
    }

    status_begin(WlanWebFsActivityDelete);
    if(!storage_simply_remove_recursive(storage, path)) {
        status_fail(WlanWebFsErrorSdDelete);
        http_send_text(sock, 500, "Internal Server Error", "delete failed");
        return true;
    }
    if(!http_send_text(sock, 200, "OK", "ok")) {
        status_fail(WlanWebFsErrorHttpSend);
        return false;
    }
    status_end();
    return true;
}

static bool webfs_handle_mkdir(int sock, Storage* storage, const char* query) {
    char path[WEBFS_PATH_MAX];
    if(!query_get(query, "path", path, sizeof(path))) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }
    path_trim_trailing_slash(path);
    if(!path_valid(path)) {
        status_fail(WlanWebFsErrorBadPath);
        http_send_text(sock, 400, "Bad Request", "bad path");
        return true;
    }

    status_begin(WlanWebFsActivityMkdir);
    FS_Error err = storage_common_mkdir(storage, path);
    if(err != FSE_OK && err != FSE_EXIST) {
        status_fail(WlanWebFsErrorSdMkdir);
        http_send_text(sock, 500, "Internal Server Error", storage_error_get_desc(err));
        return true;
    }
    if(!http_send_text(sock, 200, "OK", "ok")) {
        status_fail(WlanWebFsErrorHttpSend);
        return false;
    }
    status_end();
    return true;
}

static void webfs_handle_conn(int sock, Storage* storage) {
    char req[WEBFS_REQ_BUF];
    size_t total = 0;
    size_t header_end = 0;

    while(total < sizeof(req) - 1) {
        int n = lwip_recv(sock, req + total, sizeof(req) - 1 - total, 0);
        if(n <= 0) break;
        total += (size_t)n;
        req[total] = '\0';
        char* end = strstr(req, "\r\n\r\n");
        if(end) {
            header_end = (size_t)(end - req) + 4;
            break;
        }
    }
    if(total == 0) return;
    req[total] = '\0';
    if(header_end == 0) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 431, "Request Header Fields Too Large", "header too large");
        return;
    }

    const char* line_end = strstr(req, "\r\n");
    if(!line_end) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 400, "Bad Request", "bad request");
        return;
    }
    const char* sp1 = memchr(req, ' ', (size_t)(line_end - req));
    if(!sp1) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 400, "Bad Request", "bad request");
        return;
    }
    const char* target = sp1 + 1;
    const char* sp2 = memchr(target, ' ', (size_t)(line_end - target));
    size_t method_len = (size_t)(sp1 - req);
    size_t target_len = sp2 ? (size_t)(sp2 - target) : (size_t)(line_end - target);
    if(method_len == 0 || method_len >= 8 || target_len == 0 ||
       target_len >= WEBFS_REQ_BUF) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 400, "Bad Request", "bad request");
        return;
    }

    char method[8];
    memcpy(method, req, method_len);
    method[method_len] = '\0';
    char target_buf[WEBFS_REQ_BUF];
    memcpy(target_buf, target, target_len);
    target_buf[target_len] = '\0';

    bool is_get = strcmp(method, "GET") == 0;
    bool is_post = strcmp(method, "POST") == 0;
    if(!is_get && !is_post) {
        status_fail(WlanWebFsErrorBadRequest);
        http_send_text(sock, 405, "Method Not Allowed", "method not allowed");
        return;
    }

    char* query = strchr(target_buf, '?');
    if(query) {
        *query = '\0';
        query++;
    }

    if(is_get && strcmp(target_buf, "/") == 0) {
        webfs_serve_index(sock, storage);
    } else if(is_get && strcmp(target_buf, "/api/list") == 0) {
        webfs_handle_list(sock, storage, query);
    } else if(is_get && strcmp(target_buf, "/api/download") == 0) {
        webfs_handle_download(sock, storage, query);
    } else if(is_post && strcmp(target_buf, "/api/upload") == 0) {
        webfs_handle_upload(sock, storage, query, req, total, header_end);
    } else if(is_post && strcmp(target_buf, "/api/rename") == 0) {
        webfs_handle_rename(sock, storage, query);
    } else if(is_post && strcmp(target_buf, "/api/delete") == 0) {
        webfs_handle_delete(sock, storage, query);
    } else if(is_post && strcmp(target_buf, "/api/mkdir") == 0) {
        webfs_handle_mkdir(sock, storage, query);
    } else if(is_get && strcmp(target_buf, "/favicon.ico") == 0) {
        http_send_response(sock, 204, "No Content", "text/plain", NULL);
    } else {
        http_send_text(sock, 404, "Not Found", "not found");
    }
}

/* ---- raw lwIP HTTP task ---------------------------------- */

static void webfs_http_task_fn(void* arg) {
    UNUSED(arg);
    Storage* storage = furi_record_open(RECORD_STORAGE);

    while(s_http_run) {
        struct sockaddr_in cli;
        socklen_t cl = sizeof(cli);
        int cs = lwip_accept(s_listen_sock, (struct sockaddr*)&cli, &cl);
        if(cs < 0) continue;

        struct timeval ct = {.tv_sec = 8, .tv_usec = 0};
        lwip_setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, &ct, sizeof(ct));
        struct timeval rt = {.tv_sec = 3, .tv_usec = 0};
        lwip_setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof(rt));
        int one = 1;
        lwip_setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        s_client_sock = cs;
        webfs_handle_conn(cs, storage);
        s_client_sock = -1;
        lwip_close(cs);
    }

    if(storage) furi_record_close(RECORD_STORAGE);
    if(s_listen_sock >= 0) {
        lwip_shutdown(s_listen_sock, SHUT_RDWR);
        lwip_close(s_listen_sock);
        s_listen_sock = -1;
    }
    s_http_task = NULL;
    vTaskDelete(NULL);
}

static void webfs_free_io_buf(void) {
    if(s_io_buf) {
        furi_hal_psram_free(s_io_buf);
        s_io_buf = NULL;
        s_io_buf_size = 0;
        s_io_psram = false;
    }
}

static void webfs_http_free_buffers(void) {
    if(s_http_stack) {
        furi_hal_psram_free(s_http_stack);
        s_http_stack = NULL;
        s_http_stack_words = 0;
    }
    if(s_http_tcb) {
        furi_hal_psram_free(s_http_tcb);
        s_http_tcb = NULL;
    }
    webfs_free_io_buf();
}

static bool webfs_http_start_internal(void) {
    if(s_http_task) return true;

    if(!s_io_buf) {
        FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
        size_t io_bytes = 0;
        s_io_psram = false;
        s_io_buf = furi_hal_psram_alloc_gate(
            WEBFS_IO_CHUNK_PSRAM,
            WEBFS_IO_CHUNK_INTERNAL,
            &s_io_psram,
            &io_bytes,
            &psram_status);
        if(s_io_buf) {
            s_io_buf_size = (int)io_bytes;
            if(psram_status != FuriHalPsramAvailable) {
                ESP_LOGW(
                    TAG,
                    "WebFS IO chunk: %s; using %u B internal buffer",
                    furi_hal_psram_status_text(psram_status),
                    (unsigned)io_bytes);
            }
        }
        if(!s_io_buf) return false;
    }

    if(!s_http_stack) {
        FuriHalPsramStatus psram_status = FuriHalPsramNoPsram;
        size_t stack_bytes = 0;
        bool stack_psram = false;
        s_http_stack = furi_hal_psram_alloc_gate(
            WEBFS_STACK_PSRAM_BYTES,
            WEBFS_STACK_INTERNAL_BYTES,
            &stack_psram,
            &stack_bytes,
            &psram_status);
        if(s_http_stack) {
            s_http_stack_words = stack_bytes / sizeof(StackType_t);
            if(psram_status != FuriHalPsramAvailable) {
                ESP_LOGW(
                    TAG,
                    "WebFS HTTP stack: %s; using %u B internal stack",
                    furi_hal_psram_status_text(psram_status),
                    (unsigned)stack_bytes);
            }
        }
    }
    if(!s_http_tcb) {
        s_http_tcb = furi_hal_memory_alloc_critical(sizeof(StaticTask_t));
    }
    if(!s_http_stack || !s_http_stack_words || !s_http_tcb) {
        webfs_http_free_buffers();
        return false;
    }

    int ls = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if(ls < 0) {
        webfs_http_free_buffers();
        return false;
    }
    int one = 1;
    lwip_setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = 0;
    addr.sin_port = nbo16((uint16_t)WEBFS_HTTP_PORT);
    if(lwip_bind(ls, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
       lwip_listen(ls, 4) < 0) {
        lwip_close(ls);
        webfs_http_free_buffers();
        return false;
    }

    struct timeval tv = {.tv_sec = 0, .tv_usec = 300 * 1000};
    lwip_setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    s_listen_sock = ls;

    s_http_run = true;
    s_http_task = xTaskCreateStaticPinnedToCore(
        webfs_http_task_fn,
        "WlanWebFs",
        s_http_stack_words,
        NULL,
        5,
        s_http_stack,
        s_http_tcb,
        0);
    if(!s_http_task) {
        s_http_run = false;
        lwip_close(ls);
        s_listen_sock = -1;
        webfs_http_free_buffers();
        return false;
    }
    return true;
}

static void webfs_http_stop_internal(void) {
    if(!s_http_task && !s_http_run) {
        if(s_listen_sock >= 0) {
            lwip_shutdown(s_listen_sock, SHUT_RDWR);
            lwip_close(s_listen_sock);
            s_listen_sock = -1;
        }
        webfs_http_free_buffers();
        return;
    }

    s_http_run = false;
    /* Unblock a task inside accept()/send()/recv() immediately. */
    if(s_listen_sock >= 0) lwip_shutdown(s_listen_sock, SHUT_RDWR);
    if(s_client_sock >= 0) lwip_shutdown(s_client_sock, SHUT_RDWR);

    /* Wait up to ~10 s (> the 8 s socket timeout) for the task to self-delete. */
    for(int i = 0; i < 500 && s_http_task; i++) furi_delay_ms(20);

    if(s_http_task) {
        /* Task still running — freeing its stack/TCB/buffer now would be a
         * use-after-free. Leak them instead: safer than a crash on next start. */
        ESP_LOGE(TAG, "HTTP task did not stop; leaking its buffers");
        return;
    }
    furi_delay_ms(20);
    webfs_http_free_buffers();
}

static void webfs_on_wifi_event(void* arg, esp_event_base_t base, int32_t id, void* data);

/* ---- AP lifecycle ---------------------------------------- */

static void webfs_release_ap(void) {
    if(s_evt_registered) {
        esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &webfs_on_wifi_event);
        s_evt_registered = false;
    }
    if(s_ap_netif) {
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
    }
    s_ap_started = false;
}

static void webfs_on_wifi_event(void* arg, esp_event_base_t base, int32_t id, void* data) {
    UNUSED(arg);
    UNUSED(data);
    if(base != WIFI_EVENT) return;
    if(id == WIFI_EVENT_AP_STACONNECTED) {
        s_clients++;
    } else if(id == WIFI_EVENT_AP_STADISCONNECTED) {
        if(s_clients > 0) s_clients--;
    } else if(id == WIFI_EVENT_AP_START) {
        s_ap_started = true;
    } else if(id == WIFI_EVENT_AP_STOP) {
        s_ap_started = false;
    }
}

typedef struct {
    const char* ssid;
    const char* pw;
    bool result;
} WebFsApArgs;

static void webfs_ap_start_worker(void* arg) {
    WebFsApArgs* sa = arg;
    sa->result = false;
    bool wifi_inited = false;
    bool wifi_started = false;
    esp_err_t err = ESP_OK;

    ESP_LOGI(TAG, "[worker] start AP ssid='%s'", sa->ssid);

    err = esp_netif_init();
    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        status_fail(WlanWebFsErrorWifiInit);
        return;
    }
    err = esp_event_loop_create_default();
    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        status_fail(WlanWebFsErrorWifiInit);
        return;
    }

    if(s_ap_netif) webfs_release_ap();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if(!s_ap_netif) {
        status_fail(WlanWebFsErrorApStart);
        return;
    }

    err = esp_netif_dhcps_stop(s_ap_netif);
    if(err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        status_fail(WlanWebFsErrorApStart);
        goto fail;
    }
    esp_netif_ip_info_t ip_info = {0};
    IP4_ADDR(&ip_info.ip, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    err = esp_netif_set_ip_info(s_ap_netif, &ip_info);
    if(err != ESP_OK) {
        status_fail(WlanWebFsErrorApStart);
        goto fail;
    }

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    wcfg.static_rx_buf_num = 2;
    wcfg.dynamic_rx_buf_num = 4;
    wcfg.dynamic_tx_buf_num = 8;
    wcfg.ampdu_rx_enable = 0;
    wcfg.ampdu_tx_enable = 0;
    wcfg.nvs_enable = 0;
    err = esp_wifi_init(&wcfg);
    if(err != ESP_OK) {
        status_fail(WlanWebFsErrorWifiInit);
        goto fail;
    }
    wifi_inited = true;
    esp_wifi_set_storage(WIFI_STORAGE_RAM);

    wifi_config_t ap_cfg = {0};
    size_t ssid_len = strlen(sa->ssid);
    if(ssid_len > sizeof(ap_cfg.ap.ssid)) ssid_len = sizeof(ap_cfg.ap.ssid);
    memcpy(ap_cfg.ap.ssid, sa->ssid, ssid_len);
    ap_cfg.ap.ssid_len = (uint8_t)ssid_len;
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.beacon_interval = 100;
    if(sa->pw && strlen(sa->pw) >= 8) {
        strncpy((char*)ap_cfg.ap.password, sa->pw, sizeof(ap_cfg.ap.password) - 1);
        ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    }

    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if(err != ESP_OK) {
        status_fail(WlanWebFsErrorWifiInit);
        goto fail;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if(err != ESP_OK) {
        status_fail(WlanWebFsErrorWifiInit);
        goto fail;
    }

    if(!s_evt_registered) {
        if(esp_event_handler_register(
               WIFI_EVENT, ESP_EVENT_ANY_ID, &webfs_on_wifi_event, NULL) != ESP_OK) {
            status_fail(WlanWebFsErrorApStart);
            goto fail;
        }
        s_evt_registered = true;
    }

    s_ap_started = false;
    err = esp_wifi_start();
    if(err != ESP_OK) {
        status_fail(WlanWebFsErrorWifiStart);
        goto fail;
    }
    wifi_started = true;

    bool ap_ready = false;
    for(int i = 0; i < 100; i++) {
        if(s_ap_started && esp_netif_is_netif_up(s_ap_netif)) {
            ap_ready = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if(!ap_ready) {
        status_fail(WlanWebFsErrorApStart);
        goto fail;
    }

    err = esp_netif_dhcps_start(s_ap_netif);
    if(err != ESP_OK) {
        status_fail(WlanWebFsErrorApStart);
        goto fail;
    }

    esp_netif_ip_info_t info = {0};
    if(esp_netif_get_ip_info(s_ap_netif, &info) == ESP_OK) {
        uint32_t ip = info.ip.addr;
        snprintf(
            s_ip,
            sizeof(s_ip),
            "%u.%u.%u.%u",
            (unsigned)(ip & 0xff),
            (unsigned)((ip >> 8) & 0xff),
            (unsigned)((ip >> 16) & 0xff),
            (unsigned)((ip >> 24) & 0xff));
    } else {
        strcpy(s_ip, "192.168.4.1");
    }
    s_clients = 0;

    if(!webfs_http_start_internal()) {
        status_fail(WlanWebFsErrorHttpStart);
        goto fail;
    }

    status_end();
    sa->result = true;
    ESP_LOGI(TAG, "Web-FS AP active ssid='%s' ip=%s", sa->ssid, s_ip);
    return;

fail:
    if(wifi_started) esp_wifi_stop();
    if(wifi_inited) esp_wifi_deinit();
    webfs_release_ap();
    s_ip[0] = '\0';
    s_clients = 0;
}

static void webfs_ap_stop_worker(void* arg) {
    (void)arg;
    webfs_http_stop_internal();
    esp_wifi_stop();
    esp_wifi_deinit();
    webfs_release_ap();
    s_ip[0] = '\0';
    s_clients = 0;
}

/* ---- STA lifecycle --------------------------------------- */

typedef struct {
    bool result;
} WebFsStaArgs;

static void webfs_sta_start_worker(void* arg) {
    WebFsStaArgs* sa = arg;
    sa->result = false;
    if(!webfs_http_start_internal()) {
        status_fail(WlanWebFsErrorHttpStart);
        return;
    }
    uint32_t ip = wlan_hal_get_own_ip();
    if(ip) {
        snprintf(
            s_ip,
            sizeof(s_ip),
            "%u.%u.%u.%u",
            (unsigned)(ip & 0xff),
            (unsigned)((ip >> 8) & 0xff),
            (unsigned)((ip >> 16) & 0xff),
            (unsigned)((ip >> 24) & 0xff));
    } else {
        strcpy(s_ip, "0.0.0.0");
    }
    s_clients = 0;
    status_end();
    sa->result = true;
}

static void webfs_sta_stop_worker(void* arg) {
    (void)arg;
    webfs_http_stop_internal();
    s_ip[0] = '\0';
}

/* ---- public API ------------------------------------------ */

static void webfs_restore_bt_if_needed(void) {
    /* Free the WiFi worker stack/queue before BLE restore runs its shared
     * SRAM budget gate; run_in_worker recreates the worker on demand. */
    wlan_hal_worker_release();
    if(s_bt_was_on) {
        s_bt_was_on = false;
        Bt* bt = furi_record_open(RECORD_BT);
        bt_start_stack_async(bt);
        furi_record_close(RECORD_BT);
    }
}

bool wlan_webfs_start_ap(const char* ssid, const char* password) {
    if(s_running) {
        status_fail(WlanWebFsErrorBusy);
        return false;
    }
    if(!ssid || !ssid[0]) {
        status_fail(WlanWebFsErrorApStart);
        return false;
    }
    if(wlan_hal_evil_portal_is_running()) {
        status_fail(WlanWebFsErrorPortal);
        return false;
    }
    if(wlan_mitm_server_is_running()) {
        status_fail(WlanWebFsErrorHttpBusy);
        return false;
    }
    if(wlan_hal_beacon_spam_is_running()) {
        status_fail(WlanWebFsErrorBusy);
        return false;
    }

    status_clear();
    furi_hal_rtc_boot_sync_abort();
    wlan_hal_heap_trace(TAG, "WebFS", "ap open");
    if(wlan_hal_is_started()) {
        ESP_LOGI(TAG, "start AP: stopping STA mode first");
        wlan_hal_stop();
    }

    Bt* bt = furi_record_open(RECORD_BT);
    const BtStatus bt_status = bt_get_status(bt);
    s_bt_was_on =
        bt_status == BtStatusAdvertising || bt_status == BtStatusConnected;
    if(s_bt_was_on) bt_stop_stack(bt);
    furi_record_close(RECORD_BT);

    size_t free_internal = furi_hal_memory_sram_free();
    size_t largest_internal = furi_hal_memory_sram_largest();
    if(!furi_hal_memory_wifi_core_fits_values(free_internal, largest_internal)) {
        ESP_LOGW(
            TAG,
            "start AP refused: %u B free, %u B largest (need %u / %u)",
            (unsigned)free_internal,
            (unsigned)largest_internal,
            (unsigned)WEBFS_MIN_FREE_INTERNAL,
            (unsigned)WEBFS_MIN_LARGEST_INTERNAL);
        status_fail(WlanWebFsErrorHeap);
        webfs_restore_bt_if_needed();
        return false;
    }

    s_wifi_core_session = furi_hal_memory_wifi_core_enter("webfs-ap");

    WebFsApArgs sa = {.ssid = ssid, .pw = password, .result = false};
    if(!wlan_hal_run_in_worker(webfs_ap_start_worker, &sa)) {
        status_fail(WlanWebFsErrorDispatch);
        furi_hal_memory_wifi_core_leave(s_wifi_core_session);
        s_wifi_core_session = FURI_HAL_MEMORY_RADIO_SESSION_NONE;
        webfs_restore_bt_if_needed();
        return false;
    }
    if(!sa.result) {
        furi_hal_memory_wifi_core_leave(s_wifi_core_session);
        s_wifi_core_session = FURI_HAL_MEMORY_RADIO_SESSION_NONE;
        webfs_restore_bt_if_needed();
        return false;
    }

    s_running = true;
    s_is_ap = true;
    wlan_hal_heap_trace(TAG, "WebFS", "ap ready");
    return true;
}

bool wlan_webfs_start_sta(void) {
    if(s_running) {
        status_fail(WlanWebFsErrorBusy);
        return false;
    }
    if(wlan_hal_evil_portal_is_running()) {
        status_fail(WlanWebFsErrorPortal);
        return false;
    }
    if(wlan_mitm_server_is_running()) {
        status_fail(WlanWebFsErrorHttpBusy);
        return false;
    }
    if(!wlan_hal_is_connected() || !wlan_hal_get_own_ip()) {
        status_fail(WlanWebFsErrorNoWifi);
        return false;
    }

    status_clear();
    wlan_hal_heap_trace(TAG, "WebFS", "sta open");
    size_t free_internal = furi_hal_memory_sram_free();
    size_t largest_internal = furi_hal_memory_sram_largest();
    const size_t sta_min_free = furi_hal_internal_budget(
        WEBFS_STA_MIN_FREE_INTERNAL, WEBFS_STA_PSRAM_MIN_FREE_INTERNAL);
    const size_t sta_min_largest = furi_hal_internal_budget(
        WEBFS_STA_MIN_LARGEST_INTERNAL, WEBFS_STA_PSRAM_MIN_LARGEST_INTERNAL);
    if(free_internal < sta_min_free || largest_internal < sta_min_largest) {
        ESP_LOGW(
            TAG,
            "start STA refused: %u B free, %u B largest (need %u / %u)",
            (unsigned)free_internal,
            (unsigned)largest_internal,
            (unsigned)sta_min_free,
            (unsigned)sta_min_largest);
        status_fail(WlanWebFsErrorHeap);
        return false;
    }
    WebFsStaArgs sa = {.result = false};
    if(!wlan_hal_run_in_worker(webfs_sta_start_worker, &sa)) {
        status_fail(WlanWebFsErrorDispatch);
        return false;
    }
    if(!sa.result) return false;

    s_running = true;
    s_is_ap = false;
    wlan_hal_heap_trace(TAG, "WebFS", "sta ready");
    return true;
}

void wlan_webfs_stop(void) {
    if(!s_running) {
        if(s_wifi_core_session != FURI_HAL_MEMORY_RADIO_SESSION_NONE) {
            furi_hal_memory_wifi_core_leave(s_wifi_core_session);
            s_wifi_core_session = FURI_HAL_MEMORY_RADIO_SESSION_NONE;
        }
        return;
    }
    bool ap = s_is_ap;
    if(ap) {
        wlan_hal_run_in_worker(webfs_ap_stop_worker, NULL);
        if(s_wifi_core_session != FURI_HAL_MEMORY_RADIO_SESSION_NONE) {
            furi_hal_memory_wifi_core_leave(s_wifi_core_session);
            s_wifi_core_session = FURI_HAL_MEMORY_RADIO_SESSION_NONE;
        }
        /* The AP worker has torn WiFi down, so hand the radio back to BLE if
         * it was advertising/connected before the AP started. */
        webfs_restore_bt_if_needed();
    } else {
        wlan_hal_run_in_worker(webfs_sta_stop_worker, NULL);
    }
    s_running = false;
    s_is_ap = false;
    s_activity = WlanWebFsActivityNone;
    s_done = 0;
    s_total = 0;
    s_percent = 0;
    s_clients = 0;
    s_ip[0] = '\0';
    wlan_hal_heap_trace(TAG, "WebFS", "close");
}

bool wlan_webfs_is_running(void) {
    return s_running;
}

bool wlan_webfs_is_ap(void) {
    return s_running && s_is_ap;
}

bool wlan_webfs_get_ip(char* out, size_t len) {
    if(!s_running || !out || len < 8) return false;
    strncpy(out, s_ip, len - 1);
    out[len - 1] = '\0';
    return s_ip[0] != '\0';
}

uint8_t wlan_webfs_get_client_count(void) {
    int n = s_clients;
    if(n < 0) n = 0;
    if(n > 255) n = 255;
    return (uint8_t)n;
}

void wlan_webfs_get_snapshot(WlanWebFsSnapshot* out) {
    if(!out) return;
    memset(out, 0, sizeof(*out));
    out->running = s_running;
    out->is_ap = s_running && s_is_ap;
    out->clients = wlan_webfs_get_client_count();
    out->activity = s_activity;
    out->error = s_error;
    out->done = s_done;
    out->total = s_total;
    out->percent = s_percent;
    strncpy(out->ip, s_ip, sizeof(out->ip) - 1);
    out->ip[sizeof(out->ip) - 1] = '\0';
}
