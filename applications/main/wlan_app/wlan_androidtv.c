/*
 * Android TV Remote (v2) client — Polo pairing + RemoteMessage session.
 *
 * Ported from Sor3nt's Flipper-Zero-ESP32-Port v2.0.0
 * (applications/main/wlan_app/wlan_androidtv.c, GPL-3.0) and adapted for this
 * tree (Cardputer + T-Embed): bounded discovery-free TLS sockets, internal-DRAM
 * worker stack on the no-PSRAM Cardputer, and clean cancellation on Back/exit.
 * Protocol reference: androidtvremote2 (Polo / RemoteMessage protobuf).
 */

#include "wlan_androidtv.h"
#include "wlan_hal.h"

#include <furi.h>
#include <storage/storage.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <esp_log.h>
#include <furi_hal_memory.h>
#include <sdkconfig.h>

#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <fcntl.h>
#include <errno.h>

#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/bignum.h>
#include <mbedtls/sha256.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define TAG "WlanAtv"

// The Android TV Remote v2 protocol lives on two TLS ports.
#define ATV_PAIR_PORT_NUM   6467
#define ATV_REMOTE_PORT_NUM 6466

/* Protobuf message buffers and PEM scratch come from PSRAM on the T-Embed.
 * The worker stack stays internal: the TLS session runs while Wi-Fi is up.
 * When PSRAM is absent (Cardputer) or full, the helper falls back to the
 * smaller internal sizes below. The TCB stays in internal RAM. */
#define ATV_WORKER_STACK_PSRAM_BYTES (20 * 1024)
#define ATV_WORKER_STACK_INTERNAL_BYTES (12 * 1024)
#define ATV_MSG_MAX 1024 // framed protobuf message body cap (messages are tiny)
#define ATV_PEM_MAX 2048 // PEM buffer for cert/key generation
#define ATV_CONNECT_TIMEOUT_MS 5000 // bounded TCP connect (Back can cancel)

/* Explicit gate before the worker stack, TCB, queues and the TLS session
 * buffers are allocated. Below this the scene shows "Not enough RAM" on screen
 * instead of failing half-way through mbedTLS setup. */
#define ATV_MIN_FREE_INTERNAL (28 * 1024)
#define ATV_MIN_LARGEST_INTERNAL (ATV_WORKER_STACK_INTERNAL_BYTES + 2048)
#define ATV_PSRAM_MIN_FREE_INTERNAL (ATV_WORKER_STACK_INTERNAL_BYTES + 10 * 1024)
#define ATV_PSRAM_MIN_LARGEST_INTERNAL (ATV_WORKER_STACK_INTERNAL_BYTES + 2048)

// Client-cert persistence (shared across all TVs — the TV remembers our cert).
#define ATV_DIR "/ext/wifi/androidtv"
#define ATV_CERT_PATH ATV_DIR "/cert.pem"
#define ATV_KEY_PATH ATV_DIR "/key.pem"

// Client name shown on the TV during pairing (cosmetic; not in the hash).
#define ATV_CLIENT_NAME "Flipper32"

// Feature mask we advertise back in remote_configure/set_active:
// PING(1)|KEY(2)|POWER(32)|VOLUME(64)|APP_LINK(512) = 611.
#define ATV_FEATURES 611

typedef enum {
    AtvCmdNone = 0,
    AtvCmdConnect, // open remote-control session (long-lived)
    AtvCmdPairStart, // begin pairing (waits for a PIN, then finishes)
    AtvCmdQuit,
} AtvCmdType;

struct WlanAndroidTv {
    // Worker task + command channel. The TCB must live in internal DRAM
    // (FreeRTOS asserts on it), hence a separate internal-DRAM pointer.
    TaskHandle_t task;
    StaticTask_t* task_buf;
    StackType_t* stack;
    QueueHandle_t cmd_queue; // AtvCmdType
    QueueHandle_t key_queue; // int keycodes (drained by the session loop)

    volatile WlanAtvState state;
    volatile bool cancel; // abort the current op / session loop
    volatile bool session_alive;
    volatile bool task_done; // set right before the worker deletes itself
    char error[WLAN_ATV_ERR_MAX];
    char device_name[WLAN_ATV_NAME_MAX];

    char ip[64]; // pending op target
    char pin[16]; // set by pair_finish
    volatile bool pin_ready;

    // mbedTLS state (persisted so the cert is loaded once).
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_x509_crt client_crt;
    mbedtls_pk_context client_key;
    bool crt_loaded;

    // Live connection (valid between tls_open and tls_close).
    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    bool tls_live;

    uint8_t* rxbuf;
    uint8_t* txbuf;
    Storage* storage;
};

// ===========================================================================
// Small helpers
// ===========================================================================
static bool atv_timed_out(uint32_t start_tick, uint32_t ms) {
    return (furi_get_tick() - start_tick) > furi_ms_to_ticks(ms);
}

static void atv_set_error(WlanAndroidTv* a, const char* msg) {
    if(!a) return;
    strncpy(a->error, msg ? msg : "unknown error", sizeof(a->error) - 1);
    a->error[sizeof(a->error) - 1] = '\0';
    ESP_LOGW(TAG, "%s", a->error);
}

static void atv_set_wifi_error(WlanAndroidTv* a, const char* fallback) {
    if(!a) return;
    /* A dropped STA link must be reported as WiFi off, never as a silent
     * "unreachable" when the TV was fine a moment ago. */
    if(!wlan_hal_is_connected()) {
        atv_set_error(a, "WiFi is off");
    } else {
        atv_set_error(a, fallback);
    }
}

// ===========================================================================
// Hand-rolled protobuf (encode) — verified byte-for-byte against the
// androidtvremote2 wire output.
// ===========================================================================
typedef struct {
    uint8_t* p;
    size_t len;
    size_t cap;
} Pb;

static void pb_byte(Pb* b, uint8_t v) {
    if(b->len < b->cap) b->p[b->len] = v;
    b->len++;
}

static void pb_varint(Pb* b, uint64_t v) {
    do {
        uint8_t x = v & 0x7f;
        v >>= 7;
        if(v) x |= 0x80;
        pb_byte(b, x);
    } while(v);
}

static void pb_tag(Pb* b, int field, int wt) {
    pb_varint(b, ((uint64_t)field << 3) | (uint64_t)wt);
}

static void pb_uint(Pb* b, int field, uint64_t v) {
    pb_tag(b, field, 0);
    pb_varint(b, v);
}

static void pb_bytes(Pb* b, int field, const uint8_t* d, size_t n) {
    pb_tag(b, field, 2);
    pb_varint(b, n);
    for(size_t i = 0; i < n; i++) pb_byte(b, d[i]);
}

static void pb_str(Pb* b, int field, const char* s) {
    pb_bytes(b, field, (const uint8_t*)s, strlen(s));
}

// ===========================================================================
// protobuf (decode) — top-level field scanner
// ===========================================================================
static bool vread(const uint8_t** p, const uint8_t* end, uint64_t* out) {
    uint64_t v = 0;
    int shift = 0;
    while(*p < end) {
        uint8_t b = *(*p)++;
        v |= (uint64_t)(b & 0x7f) << shift;
        if(!(b & 0x80)) {
            *out = v;
            return true;
        }
        shift += 7;
        if(shift > 63) return false;
    }
    return false;
}

// Decode one field. On success advances *p and fills field/wt plus either
// *vint (wt 0) or *data/*dlen (wt 2). Other wire types are skipped.
static bool pb_next(
    const uint8_t** p,
    const uint8_t* end,
    uint32_t* field,
    uint32_t* wt,
    uint64_t* vint,
    const uint8_t** data,
    uint32_t* dlen) {
    if(*p >= end) return false;
    uint64_t key;
    if(!vread(p, end, &key)) return false;
    *field = (uint32_t)(key >> 3);
    *wt = (uint32_t)(key & 7);
    *vint = 0;
    *data = NULL;
    *dlen = 0;
    if(*wt == 0) {
        if(!vread(p, end, vint)) return false;
    } else if(*wt == 2) {
        uint64_t n;
        if(!vread(p, end, &n)) return false;
        if((uint64_t)(end - *p) < n) return false;
        *data = *p;
        *dlen = (uint32_t)n;
        *p += n;
    } else if(*wt == 5) {
        if(end - *p < 4) return false;
        *p += 4;
    } else if(*wt == 1) {
        if(end - *p < 8) return false;
        *p += 8;
    } else {
        return false;
    }
    return true;
}

static bool pb_has(const uint8_t* buf, uint32_t len, uint32_t field) {
    const uint8_t* p = buf;
    const uint8_t* end = buf + len;
    uint32_t f, wt, dl;
    uint64_t v;
    const uint8_t* d;
    while(pb_next(&p, end, &f, &wt, &v, &d, &dl)) {
        if(f == field) return true;
    }
    return false;
}

static bool pb_get_uint(const uint8_t* buf, uint32_t len, uint32_t field, uint64_t* out) {
    const uint8_t* p = buf;
    const uint8_t* end = buf + len;
    uint32_t f, wt, dl;
    uint64_t v;
    const uint8_t* d;
    while(pb_next(&p, end, &f, &wt, &v, &d, &dl)) {
        if(f == field && wt == 0) {
            *out = v;
            return true;
        }
    }
    return false;
}

static bool pb_get_bytes(
    const uint8_t* buf,
    uint32_t len,
    uint32_t field,
    const uint8_t** out,
    uint32_t* outlen) {
    const uint8_t* p = buf;
    const uint8_t* end = buf + len;
    uint32_t f, wt, dl;
    uint64_t v;
    const uint8_t* d;
    while(pb_next(&p, end, &f, &wt, &v, &d, &dl)) {
        if(f == field && wt == 2) {
            *out = d;
            *outlen = dl;
            return true;
        }
    }
    return false;
}

// ===========================================================================
// TLS transport
// ===========================================================================
static void atv_tls_close(WlanAndroidTv* a) {
    if(!a->tls_live) return;
    mbedtls_ssl_close_notify(&a->ssl);
    mbedtls_net_free(&a->net);
    mbedtls_ssl_free(&a->ssl);
    mbedtls_ssl_config_free(&a->conf);
    a->tls_live = false;
}

/* Bounded non-blocking TCP connect: checks cancel every 100 ms so Back/exit
 * never waits on lwIP's multi-second SYN retry. Returns the fd or -1. */
static int atv_net_connect_bounded(WlanAndroidTv* a, const char* ip, int port, uint32_t timeout_ms) {
    uint32_t ip_be = ipaddr_addr(ip);
    if(ip_be == 0xffffffffu) return -1;

    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if(fd < 0) return -1;

    int flags = fcntl(fd, F_GETFL, 0);
    if(flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t)port),
        .sin_addr.s_addr = ip_be,
    };
    int ret = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    bool open = (ret == 0);
    if(ret != 0 && errno == EINPROGRESS) {
        uint32_t start = furi_get_tick();
        while(!a->cancel && !atv_timed_out(start, timeout_ms)) {
            fd_set wset;
            FD_ZERO(&wset);
            FD_SET(fd, &wset);
            struct timeval tv = {.tv_sec = 0, .tv_usec = 100 * 1000};
            int r = select(fd + 1, NULL, &wset, NULL, &tv);
            if(r > 0 && FD_ISSET(fd, &wset)) {
                int err = 0;
                socklen_t len = sizeof(err);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
                open = (err == 0);
                break;
            }
            if(r < 0 && errno != EINTR) break;
        }
    }

    if(!open) {
        close(fd);
        return -1;
    }
    // Back to blocking mode so SO_RCVTIMEO gives the session loop its 150 ms
    // wake-up instead of spinning on WANT_READ.
    if(flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    return fd;
}

// Returns: 0 ok, -1 TCP connect failed, -2 TLS handshake failed,
// -3 cancelled.
static int atv_tls_open(WlanAndroidTv* a, int port) {
    mbedtls_net_init(&a->net);
    mbedtls_ssl_init(&a->ssl);
    mbedtls_ssl_config_init(&a->conf);
    a->tls_live = true; // so a failure path still frees via atv_tls_close

    int fd = atv_net_connect_bounded(a, a->ip, port, ATV_CONNECT_TIMEOUT_MS);
    if(fd < 0) return a->cancel ? -3 : -1;
    a->net.fd = fd;

    // Short recv timeout -> the session loop wakes to poll keys/cancel.
    struct timeval tv = {.tv_sec = 0, .tv_usec = 150 * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if(mbedtls_ssl_config_defaults(
           &a->conf,
           MBEDTLS_SSL_IS_CLIENT,
           MBEDTLS_SSL_TRANSPORT_STREAM,
           MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        return -2;
    }
    // The TV presents a self-signed cert we cannot verify (TOFU pairing); the
    // trust anchor is our own client cert, remembered by the TV.
    mbedtls_ssl_conf_authmode(&a->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&a->conf, mbedtls_ctr_drbg_random, &a->ctr_drbg);
    mbedtls_ssl_conf_own_cert(&a->conf, &a->client_crt, &a->client_key);
    // Android TV remote speaks TLS 1.2.
    mbedtls_ssl_conf_min_tls_version(&a->conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&a->conf, MBEDTLS_SSL_VERSION_TLS1_2);

    if(mbedtls_ssl_setup(&a->ssl, &a->conf) != 0) return -2;
    mbedtls_ssl_set_bio(&a->ssl, &a->net, mbedtls_net_send, mbedtls_net_recv, NULL);

    uint32_t start = furi_get_tick();
    int ret;
    while((ret = mbedtls_ssl_handshake(&a->ssl)) != 0) {
        if(ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if(a->cancel) return -3;
            if(atv_timed_out(start, 10000)) return -2;
            continue;
        }
        ESP_LOGW(TAG, "handshake failed -0x%04x", (unsigned)-ret);
        return -2;
    }
    return 0;
}

static int atv_ssl_write_all(WlanAndroidTv* a, const uint8_t* buf, size_t len) {
    size_t off = 0;
    uint32_t start = furi_get_tick();
    while(off < len) {
        int r = mbedtls_ssl_write(&a->ssl, buf + off, len - off);
        if(r > 0) {
            off += (size_t)r;
            continue;
        }
        if(r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if(a->cancel || atv_timed_out(start, 5000)) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

// Send a length-prefixed (varint) protobuf message.
static int atv_send_msg(WlanAndroidTv* a, const uint8_t* body, size_t len) {
    uint8_t hdr[5];
    Pb h = {hdr, 0, sizeof(hdr)};
    pb_varint(&h, len);
    if(atv_ssl_write_all(a, hdr, h.len) < 0) return -1;
    return atv_ssl_write_all(a, body, len);
}

// Read exactly n bytes with WANT_READ retry (used mid-message). Returns 0/-1.
static int atv_ssl_read_exact(WlanAndroidTv* a, uint8_t* buf, size_t n) {
    size_t got = 0;
    uint32_t start = furi_get_tick();
    while(got < n) {
        int r = mbedtls_ssl_read(&a->ssl, buf + got, n - got);
        if(r > 0) {
            got += (size_t)r;
            continue;
        }
        if(r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if(a->cancel || atv_timed_out(start, 8000)) return -1;
            continue;
        }
        return -1; // closed / error
    }
    return 0;
}

// Read one framed message. Returns 1 (got, *outlen set), 0 (idle: no byte
// arrived within the recv timeout), or -1 (closed/error).
static int atv_recv_msg(WlanAndroidTv* a, uint32_t* outlen) {
    uint8_t b;
    int r = mbedtls_ssl_read(&a->ssl, &b, 1);
    if(r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
    if(r <= 0) return -1;

    // Decode the varint length prefix (b is its first byte).
    uint32_t len = b & 0x7f;
    int shift = 7;
    while(b & 0x80) {
        if(atv_ssl_read_exact(a, &b, 1) < 0) return -1;
        len |= (uint32_t)(b & 0x7f) << shift;
        shift += 7;
        if(shift > 28) return -1;
    }
    if(len > ATV_MSG_MAX) return -1;
    if(len && atv_ssl_read_exact(a, a->rxbuf, len) < 0) return -1;
    *outlen = len;
    return 1;
}

// Block until a message arrives or the deadline/cancel/WiFi loss hits.
// Returns 1 (message), -1 (closed/timeout/cancel).
static int atv_recv_msg_blocking(WlanAndroidTv* a, uint32_t* outlen, uint32_t deadline_ms) {
    uint32_t start = furi_get_tick();
    for(;;) {
        int r = atv_recv_msg(a, outlen);
        if(r != 0) return r;
        if(a->cancel || atv_timed_out(start, deadline_ms)) return -1;
        if(!wlan_hal_is_connected()) return -1;
    }
}

// ===========================================================================
// Certificate: load / generate / persist
// ===========================================================================
static bool atv_read_file(
    WlanAndroidTv* a,
    const char* path,
    uint8_t* buf,
    size_t cap,
    size_t* out) {
    if(cap < 2) return false;
    File* f = storage_file_alloc(a->storage);
    bool ok = false;
    if(storage_file_open(f, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        uint16_t n = storage_file_read(f, buf, (uint16_t)(cap - 1));
        buf[n] = '\0';
        *out = n;
        ok = n > 0;
        storage_file_close(f);
    }
    storage_file_free(f);
    return ok;
}

static bool atv_write_file(WlanAndroidTv* a, const char* path, const uint8_t* buf, size_t len) {
    File* f = storage_file_alloc(a->storage);
    bool ok = false;
    if(storage_file_open(f, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        ok = (storage_file_write(f, buf, len) == len);
        storage_file_close(f);
    }
    storage_file_free(f);
    return ok;
}

static bool atv_cert_load(WlanAndroidTv* a) {
    if(a->crt_loaded) return true;

    FuriHalPsramStatus pem_status = FuriHalPsramNoPsram;
    bool cbuf_psram = false;
    bool kbuf_psram = false;
    size_t cbuf_actual = 0;
    size_t kbuf_actual = 0;
    uint8_t* cbuf = furi_hal_psram_alloc_gate(
        ATV_PEM_MAX, ATV_PEM_MAX, &cbuf_psram, &cbuf_actual, &pem_status);
    uint8_t* kbuf = furi_hal_psram_alloc_gate(
        ATV_PEM_MAX, ATV_PEM_MAX, &kbuf_psram, &kbuf_actual, &pem_status);
    bool ok = false;
    size_t clen = 0, klen = 0;
    if(cbuf && kbuf && atv_read_file(a, ATV_CERT_PATH, cbuf, ATV_PEM_MAX, &clen) &&
       atv_read_file(a, ATV_KEY_PATH, kbuf, ATV_PEM_MAX, &klen)) {
        // PEM parse needs the length to include the trailing NUL.
        if(mbedtls_x509_crt_parse(&a->client_crt, cbuf, clen + 1) == 0 &&
           mbedtls_pk_parse_key(
               &a->client_key,
               kbuf,
               klen + 1,
               NULL,
               0,
               mbedtls_ctr_drbg_random,
               &a->ctr_drbg) == 0) {
            a->crt_loaded = true;
            ok = true;
        } else {
            ESP_LOGW(TAG, "stored cert/key parse failed");
            // Leave the contexts clean so a regenerate can parse into them.
            mbedtls_x509_crt_free(&a->client_crt);
            mbedtls_x509_crt_init(&a->client_crt);
            mbedtls_pk_free(&a->client_key);
            mbedtls_pk_init(&a->client_key);
        }
    }
    if(cbuf) furi_hal_psram_free(cbuf);
    if(kbuf) furi_hal_psram_free(kbuf);
    return ok;
}

// Generate a fresh self-signed RSA-2048 client cert and persist it. Slow
// (a few seconds) but runs only once. Returns true and leaves the cert loaded.
static bool atv_cert_generate(WlanAndroidTv* a) {
    ESP_LOGI(TAG, "generating client certificate (RSA-2048)...");
    mbedtls_pk_context key;
    mbedtls_x509write_cert crt;
    mbedtls_pk_init(&key);
    mbedtls_x509write_crt_init(&crt);
    FuriHalPsramStatus pem_status = FuriHalPsramNoPsram;
    bool cert_psram = false;
    bool key_psram = false;
    size_t cert_actual = 0;
    size_t key_actual = 0;
    uint8_t* cert_pem = furi_hal_psram_alloc_gate(
        ATV_PEM_MAX, ATV_PEM_MAX, &cert_psram, &cert_actual, &pem_status);
    uint8_t* key_pem = furi_hal_psram_alloc_gate(
        ATV_PEM_MAX, ATV_PEM_MAX, &key_psram, &key_actual, &pem_status);
    bool ok = false;

    do {
        if(!cert_pem || !key_pem) {
            atv_set_error(a, "Not enough RAM");
            break;
        }
        if(a->cancel) break;
        if(mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0) {
            atv_set_error(a, "Cert key setup failed");
            break;
        }
        if(mbedtls_rsa_gen_key(
               mbedtls_pk_rsa(key),
               mbedtls_ctr_drbg_random,
               &a->ctr_drbg,
               2048,
               65537) != 0) {
            atv_set_error(a, "Cert keygen failed");
            break;
        }
        if(a->cancel) break;

        mbedtls_x509write_crt_set_subject_key(&crt, &key);
        mbedtls_x509write_crt_set_issuer_key(&crt, &key);
        if(mbedtls_x509write_crt_set_subject_name(&crt, "CN=atvremote") != 0 ||
           mbedtls_x509write_crt_set_issuer_name(&crt, "CN=atvremote") != 0 ||
           mbedtls_x509write_crt_set_validity(&crt, "20200101000000", "20350101000000") != 0) {
            atv_set_error(a, "Cert build failed");
            break;
        }
        mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
        unsigned char serial[] = {0x01};
        if(mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial)) != 0) {
            atv_set_error(a, "Cert build failed");
            break;
        }
        mbedtls_x509write_crt_set_basic_constraints(&crt, 1, 0);

        if(mbedtls_x509write_crt_pem(
               &crt, cert_pem, ATV_PEM_MAX, mbedtls_ctr_drbg_random, &a->ctr_drbg) != 0 ||
           mbedtls_pk_write_key_pem(&key, key_pem, ATV_PEM_MAX) != 0) {
            atv_set_error(a, "Cert PEM write failed");
            break;
        }

        storage_common_mkdir(a->storage, "/ext/wifi");
        storage_common_mkdir(a->storage, ATV_DIR);
        size_t cert_len = strlen((char*)cert_pem);
        size_t key_len = strlen((char*)key_pem);
        if(!atv_write_file(a, ATV_CERT_PATH, cert_pem, cert_len) ||
           !atv_write_file(a, ATV_KEY_PATH, key_pem, key_len)) {
            atv_set_error(a, "SD cert save failed");
            break;
        }

        // Parse the freshly generated PEM into our live contexts.
        if(mbedtls_x509_crt_parse(&a->client_crt, cert_pem, cert_len + 1) != 0 ||
           mbedtls_pk_parse_key(
               &a->client_key,
               key_pem,
               key_len + 1,
               NULL,
               0,
               mbedtls_ctr_drbg_random,
               &a->ctr_drbg) != 0) {
            atv_set_error(a, "Cert parse failed");
            break;
        }
        a->crt_loaded = true;
        ok = true;
        ESP_LOGI(TAG, "client certificate generated + saved");
    } while(0);

    mbedtls_pk_free(&key);
    mbedtls_x509write_crt_free(&crt);
    if(cert_pem) furi_hal_psram_free(cert_pem);
    if(key_pem) furi_hal_psram_free(key_pem);
    return ok;
}

// ===========================================================================
// Pairing (Polo protocol, port 6467)
// ===========================================================================
static int hexval(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Extract minimal big-endian modulus (N) and exponent (E) from an RSA pubkey.
static int atv_rsa_pub_parts(
    const mbedtls_pk_context* pk,
    uint8_t* nbuf,
    size_t ncap,
    size_t* nlen,
    uint8_t* ebuf,
    size_t ecap,
    size_t* elen) {
    mbedtls_rsa_context* rsa = mbedtls_pk_rsa(*pk);
    if(!rsa) return -1;
    mbedtls_mpi N, E;
    mbedtls_mpi_init(&N);
    mbedtls_mpi_init(&E);
    int rc = mbedtls_rsa_export(rsa, &N, NULL, NULL, NULL, &E);
    if(rc == 0) {
        *nlen = mbedtls_mpi_size(&N);
        *elen = mbedtls_mpi_size(&E);
        if(*nlen > ncap || *elen > ecap ||
           mbedtls_mpi_write_binary(&N, nbuf, *nlen) != 0 ||
           mbedtls_mpi_write_binary(&E, ebuf, *elen) != 0)
            rc = -1;
    }
    mbedtls_mpi_free(&N);
    mbedtls_mpi_free(&E);
    return rc;
}

// Send an OuterMessage carrying the length-delimited submessage `sub`.
static int atv_send_outer(WlanAndroidTv* a, int field, const uint8_t* sub, size_t sublen) {
    Pb m = {a->txbuf, 0, ATV_MSG_MAX};
    pb_uint(&m, 1, 2); // protocol_version = 2
    pb_uint(&m, 2, 200); // status = STATUS_OK
    pb_bytes(&m, field, sub, sublen);
    if(m.len > ATV_MSG_MAX) return -1;
    return atv_send_msg(a, a->txbuf, m.len);
}

// Phase 1: pairing_request -> ...ack/options/configuration... -> config_ack.
// On success the TV shows the PIN and we return 0 (connection kept open).
static int atv_pair_phase1(WlanAndroidTv* a) {
    uint8_t sbuf[128];

    { // pairing_request { service_name="atvremote", client_name=... }
        Pb s = {sbuf, 0, sizeof(sbuf)};
        pb_str(&s, 1, "atvremote");
        pb_str(&s, 2, ATV_CLIENT_NAME);
        if(atv_send_outer(a, 10, s.p, s.len) < 0) return -1;
    }

    uint32_t olen;
    for(;;) {
        if(atv_recv_msg_blocking(a, &olen, 10000) < 0) {
            if(!a->cancel && !a->error[0]) atv_set_wifi_error(a, "No pairing reply");
            return -1;
        }
        uint64_t status = 200;
        if(pb_get_uint(a->rxbuf, olen, 2, &status) && status != 200) {
            atv_set_error(a, "TV rejected pairing");
            return -1;
        }
        if(pb_has(a->rxbuf, olen, 11)) { // pairing_request_ack -> options
            Pb enc = {sbuf, 0, sizeof(sbuf)};
            pb_uint(&enc, 1, 3); // type = HEXADECIMAL
            pb_uint(&enc, 2, 6); // symbol_length = 6
            uint8_t obuf[64];
            Pb opt = {obuf, 0, sizeof(obuf)};
            pb_bytes(&opt, 1, enc.p, enc.len); // input_encodings
            pb_uint(&opt, 3, 1); // preferred_role = INPUT
            if(atv_send_outer(a, 20, opt.p, opt.len) < 0) return -1;
        } else if(pb_has(a->rxbuf, olen, 20)) { // options -> configuration
            Pb enc = {sbuf, 0, sizeof(sbuf)};
            pb_uint(&enc, 1, 3);
            pb_uint(&enc, 2, 6);
            uint8_t cbuf[64];
            Pb cfg = {cbuf, 0, sizeof(cbuf)};
            pb_bytes(&cfg, 1, enc.p, enc.len); // encoding
            pb_uint(&cfg, 2, 1); // client_role = INPUT
            if(atv_send_outer(a, 30, cfg.p, cfg.len) < 0) return -1;
        } else if(pb_has(a->rxbuf, olen, 31)) { // configuration_ack -> PIN shown
            return 0;
        }
    }
}

// Phase 2: compute the secret from client+server pubkeys and the PIN, send it,
// wait for secret_ack. Returns 0 (paired), -1 (error), -2 (wrong PIN).
static int atv_pair_phase2(WlanAndroidTv* a, const char* pin) {
    if(strlen(pin) != WLAN_ATV_PIN_LEN) {
        atv_set_error(a, "PIN must be 6 hex chars");
        return -2;
    }
    int c0 = hexval(pin[0]), c1 = hexval(pin[1]);
    int n0 = hexval(pin[2]), n1 = hexval(pin[3]);
    int n2 = hexval(pin[4]), n3 = hexval(pin[5]);
    if((c0 | c1 | n0 | n1 | n2 | n3) < 0) {
        atv_set_error(a, "PIN must be hex");
        return -2;
    }
    uint8_t check = (uint8_t)((c0 << 4) | c1);
    uint8_t nonce[2] = {(uint8_t)((n0 << 4) | n1), (uint8_t)((n2 << 4) | n3)};

    const mbedtls_x509_crt* peer = mbedtls_ssl_get_peer_cert(&a->ssl);
    if(!peer) {
        atv_set_error(a, "No server certificate");
        return -1;
    }
    if(mbedtls_pk_get_type(&a->client_crt.pk) != MBEDTLS_PK_RSA ||
       mbedtls_pk_get_type(&peer->pk) != MBEDTLS_PK_RSA) {
        atv_set_error(a, "RSA cert expected");
        return -1;
    }

    uint8_t cn[520], ce[16], sn[520], se[16];
    size_t cnl, cel, snl, sel;
    if(atv_rsa_pub_parts(
           &a->client_crt.pk, cn, sizeof(cn), &cnl, ce, sizeof(ce), &cel) != 0 ||
       atv_rsa_pub_parts(&peer->pk, sn, sizeof(sn), &snl, se, sizeof(se), &sel) != 0) {
        atv_set_error(a, "RSA key export failed");
        return -1;
    }

    uint8_t digest[32];
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    mbedtls_sha256_update(&sha, cn, cnl);
    mbedtls_sha256_update(&sha, ce, cel);
    mbedtls_sha256_update(&sha, sn, snl);
    mbedtls_sha256_update(&sha, se, sel);
    mbedtls_sha256_update(&sha, nonce, sizeof(nonce));
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);

    if(digest[0] != check) {
        atv_set_error(a, "Wrong PIN");
        return -2;
    }

    uint8_t sbuf[64];
    Pb s = {sbuf, 0, sizeof(sbuf)};
    pb_bytes(&s, 1, digest, sizeof(digest)); // Secret.secret
    if(atv_send_outer(a, 40, s.p, s.len) < 0) return -1;

    uint32_t olen;
    if(atv_recv_msg_blocking(a, &olen, 10000) < 0) {
        if(!a->cancel && !a->error[0]) atv_set_wifi_error(a, "No pairing reply");
        return -1;
    }
    uint64_t status = 200;
    if(pb_get_uint(a->rxbuf, olen, 2, &status) && status != 200) {
        atv_set_error(a, "Wrong PIN");
        return -2;
    }
    if(pb_has(a->rxbuf, olen, 41)) return 0; // secret_ack
    atv_set_error(a, "Pairing not acknowledged");
    return -1;
}

static void atv_do_pair(WlanAndroidTv* a) {
    a->state = WlanAtvStateBusy;
    a->error[0] = '\0';

    if(!wlan_hal_is_connected()) {
        atv_set_error(a, "WiFi is off");
        a->state = WlanAtvStateError;
        return;
    }

    if(!atv_cert_load(a) && !atv_cert_generate(a)) {
        if(a->cancel) {
            a->state = WlanAtvStateIdle;
        } else {
            if(!a->error[0]) atv_set_error(a, "Cert generation failed");
            a->state = WlanAtvStateError;
        }
        return;
    }
    if(a->cancel) {
        a->state = WlanAtvStateIdle;
        return;
    }

    int rc = atv_tls_open(a, ATV_PAIR_PORT_NUM);
    if(rc != 0) {
        atv_tls_close(a);
        if(a->cancel || rc == -3) {
            a->state = WlanAtvStateIdle;
        } else if(rc == -1) {
            atv_set_wifi_error(a, "TV unreachable");
            a->state = WlanAtvStateError;
        } else {
            atv_set_wifi_error(a, "TLS handshake failed");
            a->state = WlanAtvStateError;
        }
        return;
    }

    if(atv_pair_phase1(a) < 0) {
        atv_tls_close(a);
        if(a->cancel) {
            a->state = WlanAtvStateIdle;
        } else {
            if(!a->error[0]) atv_set_wifi_error(a, "Pairing setup failed");
            a->state = WlanAtvStateError;
        }
        return;
    }

    // PIN is on the TV screen — wait for the user (pair_finish sets pin_ready).
    a->pin_ready = false;
    a->state = WlanAtvStatePairShowPin;
    uint32_t start = furi_get_tick();
    while(!a->pin_ready) {
        if(a->cancel || !wlan_hal_is_connected() || atv_timed_out(start, 120000)) {
            atv_tls_close(a);
            if(!a->cancel) {
                if(!wlan_hal_is_connected()) {
                    atv_set_error(a, "WiFi is off");
                } else {
                    atv_set_error(a, "PIN timed out");
                }
                a->state = WlanAtvStateError;
            } else {
                a->state = WlanAtvStateIdle;
            }
            return;
        }
        furi_delay_ms(50);
    }

    if(a->cancel) {
        atv_tls_close(a);
        a->state = WlanAtvStateIdle;
        return;
    }

    a->state = WlanAtvStateBusy;
    int p2 = atv_pair_phase2(a, a->pin);
    atv_tls_close(a);
    if(a->cancel) {
        a->state = WlanAtvStateIdle;
    } else if(p2 == 0) {
        a->state = WlanAtvStatePaired;
    } else {
        if(!a->error[0]) atv_set_wifi_error(a, "Pairing failed");
        a->state = WlanAtvStateError;
    }
}

// ===========================================================================
// Remote control (RemoteMessage protocol, port 6466)
// ===========================================================================
static int atv_send_remote(WlanAndroidTv* a, int field, const uint8_t* sub, size_t sublen) {
    Pb m = {a->txbuf, 0, ATV_MSG_MAX};
    pb_bytes(&m, field, sub, sublen);
    if(m.len > ATV_MSG_MAX) return -1;
    return atv_send_msg(a, a->txbuf, m.len);
}

static int atv_send_key_inject(WlanAndroidTv* a, int keycode) {
    uint8_t sbuf[16];
    Pb ki = {sbuf, 0, sizeof(sbuf)};
    pb_uint(&ki, 1, (uint64_t)keycode); // key_code
    pb_uint(&ki, 2, 3); // direction = SHORT
    return atv_send_remote(a, 10, ki.p, ki.len); // remote_key_inject
}

// Handle one incoming RemoteMessage. Returns 1 if this was remote_start
// (session ready), 0 for handled/ignored, -1 on send error.
static int atv_handle_remote(WlanAndroidTv* a, uint32_t len, bool* got_start) {
    const uint8_t* buf = a->rxbuf;
    const uint8_t *sub, *sub2;
    uint32_t sublen, sub2len;

    if(pb_has(buf, len, 8)) { // remote_ping_request -> remote_ping_response
        uint64_t val1 = 0;
        if(pb_get_bytes(buf, len, 8, &sub, &sublen)) pb_get_uint(sub, sublen, 1, &val1);
        uint8_t pbuf[16];
        Pb pr = {pbuf, 0, sizeof(pbuf)};
        pb_uint(&pr, 1, val1);
        return atv_send_remote(a, 9, pr.p, pr.len) < 0 ? -1 : 0;
    }
    if(pb_has(buf, len, 1)) { // remote_configure -> reply + learn device name
        uint64_t supported = ATV_FEATURES;
        if(pb_get_bytes(buf, len, 1, &sub, &sublen)) {
            pb_get_uint(sub, sublen, 1, &supported); // code1
            if(pb_get_bytes(sub, sublen, 2, &sub2, &sub2len)) { // device_info
                const uint8_t *model, *vendor;
                uint32_t ml, vl;
                char m[24] = {0}, ve[24] = {0};
                if(pb_get_bytes(sub2, sub2len, 1, &model, &ml)) {
                    if(ml > sizeof(m) - 1) ml = sizeof(m) - 1;
                    memcpy(m, model, ml);
                }
                if(pb_get_bytes(sub2, sub2len, 2, &vendor, &vl)) {
                    if(vl > sizeof(ve) - 1) vl = sizeof(ve) - 1;
                    memcpy(ve, vendor, vl);
                }
                if(ve[0] || m[0]) {
                    snprintf(
                        a->device_name,
                        sizeof(a->device_name),
                        "%s%s%s",
                        ve,
                        (ve[0] && m[0]) ? " " : "",
                        m);
                }
            }
        }
        uint32_t code1 = (uint32_t)(supported & ATV_FEATURES);
        uint8_t dbuf[64];
        Pb di = {dbuf, 0, sizeof(dbuf)};
        pb_uint(&di, 3, 1); // unknown1
        pb_str(&di, 4, "1"); // unknown2
        pb_str(&di, 5, "atvremote"); // package_name
        pb_str(&di, 6, "1.0.0"); // app_version
        uint8_t rbuf[96];
        Pb rc = {rbuf, 0, sizeof(rbuf)};
        pb_uint(&rc, 1, code1);
        pb_bytes(&rc, 2, di.p, di.len);
        return atv_send_remote(a, 1, rc.p, rc.len) < 0 ? -1 : 0;
    }
    if(pb_has(buf, len, 2)) { // remote_set_active -> reply
        uint8_t sbuf[16];
        Pb sa = {sbuf, 0, sizeof(sbuf)};
        pb_uint(&sa, 1, ATV_FEATURES);
        return atv_send_remote(a, 2, sa.p, sa.len) < 0 ? -1 : 0;
    }
    if(pb_has(buf, len, 40)) { // remote_start -> session ready
        *got_start = true;
        return 1;
    }
    return 0; // volume/ime/... ignored
}

static void atv_do_connect(WlanAndroidTv* a) {
    a->state = WlanAtvStateBusy;
    a->error[0] = '\0';
    a->device_name[0] = '\0';

    if(!wlan_hal_is_connected()) {
        atv_set_error(a, "WiFi is off");
        a->state = WlanAtvStateError;
        return;
    }

    // No stored cert -> we have never paired with any TV.
    if(!atv_cert_load(a)) {
        a->state = WlanAtvStateNeedsPair;
        return;
    }

    int rc = atv_tls_open(a, ATV_REMOTE_PORT_NUM);
    if(rc == -3) {
        atv_tls_close(a);
        a->state = WlanAtvStateIdle;
        return;
    }
    if(rc == -1) {
        atv_tls_close(a);
        atv_set_wifi_error(a, "TV unreachable");
        a->state = WlanAtvStateError;
        return;
    }
    if(rc == -2) {
        atv_tls_close(a);
        if(a->cancel) {
            a->state = WlanAtvStateIdle;
        } else if(!wlan_hal_is_connected()) {
            atv_set_error(a, "WiFi is off");
            a->state = WlanAtvStateError;
        } else {
            // TLS refused/reset -> the TV doesn't know our cert yet.
            a->state = WlanAtvStateNeedsPair;
        }
        return;
    }

    // Remote handshake: reply to remote_configure / set_active until start.
    bool started = false;
    uint32_t start = furi_get_tick();
    while(!started) {
        uint32_t olen;
        int r = atv_recv_msg(a, &olen);
        if(r < 0) {
            atv_tls_close(a);
            if(a->cancel) {
                a->state = WlanAtvStateIdle;
            } else if(!wlan_hal_is_connected()) {
                atv_set_error(a, "WiFi is off");
                a->state = WlanAtvStateError;
            } else {
                a->state = WlanAtvStateNeedsPair;
            }
            return;
        }
        if(r == 0) {
            if(a->cancel) {
                atv_tls_close(a);
                a->state = WlanAtvStateIdle;
                return;
            }
            if(!wlan_hal_is_connected()) {
                atv_tls_close(a);
                atv_set_error(a, "WiFi is off");
                a->state = WlanAtvStateError;
                return;
            }
            if(atv_timed_out(start, 8000)) {
                atv_tls_close(a);
                atv_set_error(a, "No TV response");
                a->state = WlanAtvStateError;
                return;
            }
            continue;
        }
        if(atv_handle_remote(a, olen, &started) < 0) {
            atv_tls_close(a);
            atv_set_wifi_error(a, "Connection lost");
            a->state = WlanAtvStateError;
            return;
        }
    }

    // Session live: drain the key queue, answer pings, until cancel/drop.
    a->session_alive = true;
    a->state = WlanAtvStateConnected;
    bool link_failed = false;
    while(!a->cancel) {
        int kc;
        while(xQueueReceive(a->key_queue, &kc, 0) == pdTRUE) {
            if(atv_send_key_inject(a, kc) < 0) {
                atv_set_wifi_error(a, "Connection lost");
                link_failed = true;
                break;
            }
        }
        if(a->cancel || link_failed) break;

        if(!wlan_hal_is_connected()) {
            atv_set_error(a, "WiFi is off");
            break;
        }

        uint32_t olen;
        int r = atv_recv_msg(a, &olen);
        if(r < 0) {
            atv_set_wifi_error(a, "Connection lost");
            break;
        }
        if(r == 1) {
            bool ignore = false;
            if(atv_handle_remote(a, olen, &ignore) < 0) {
                atv_set_wifi_error(a, "Connection lost");
                break;
            }
        }
    }

    a->session_alive = false;
    atv_tls_close(a);
    if(a->cancel) {
        a->cancel = false;
        a->state = WlanAtvStateIdle;
    } else {
        if(!a->error[0]) atv_set_error(a, "Connection lost");
        a->state = WlanAtvStateError;
    }
}

// ===========================================================================
// Worker task
// ===========================================================================
static void atv_worker(void* ctx) {
    WlanAndroidTv* a = ctx;
    AtvCmdType cmd;
    for(;;) {
        if(xQueueReceive(a->cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) continue;
        if(cmd == AtvCmdQuit) break;

        // Flush any stale queued keys from a previous session.
        int junk;
        while(xQueueReceive(a->key_queue, &junk, 0) == pdTRUE) {
        }

        if(cmd == AtvCmdConnect) {
            atv_do_connect(a);
        } else if(cmd == AtvCmdPairStart) {
            atv_do_pair(a);
        }
        a->cancel = false;
    }
    a->task_done = true;
    vTaskDelete(NULL);
}

// ===========================================================================
// Public API
// ===========================================================================
WlanAndroidTv* wlan_androidtv_alloc(void) {
    wlan_hal_heap_trace(TAG, "ATV", "open");
    const size_t free_internal = furi_hal_memory_sram_free();
    const size_t largest_internal = furi_hal_memory_sram_largest();
    const size_t min_free =
        furi_hal_internal_budget(ATV_MIN_FREE_INTERNAL, ATV_PSRAM_MIN_FREE_INTERNAL);
    const size_t min_largest =
        furi_hal_internal_budget(ATV_MIN_LARGEST_INTERNAL, ATV_PSRAM_MIN_LARGEST_INTERNAL);
    if(free_internal < min_free || largest_internal < min_largest) {
        ESP_LOGW(
            TAG,
            "alloc refused: %u B free, %u B largest (need %u / %u)",
            (unsigned)free_internal,
            (unsigned)largest_internal,
            (unsigned)min_free,
            (unsigned)min_largest);
        return NULL;
    }
    FuriHalPsramStatus alloc_status = FuriHalPsramNoPsram;
    bool a_psram = false;
    size_t a_actual = 0;
    WlanAndroidTv* a = furi_hal_psram_calloc_gate(
        1, sizeof(WlanAndroidTv), 1, &a_psram, &a_actual, &alloc_status);
    if(!a) return NULL;

    a->state = WlanAtvStateIdle;
    a->storage = furi_record_open(RECORD_STORAGE);

    mbedtls_entropy_init(&a->entropy);
    mbedtls_ctr_drbg_init(&a->ctr_drbg);
    mbedtls_x509_crt_init(&a->client_crt);
    mbedtls_pk_init(&a->client_key);
    const char* seed = "wlan-androidtv";
    if(mbedtls_ctr_drbg_seed(
           &a->ctr_drbg,
           mbedtls_entropy_func,
           &a->entropy,
           (const unsigned char*)seed,
           strlen(seed)) != 0) {
        ESP_LOGE(TAG, "ctr_drbg seed failed");
        wlan_androidtv_free(a);
        return NULL;
    }

    bool rx_psram = false;
    bool tx_psram = false;
    size_t rx_actual = 0;
    size_t tx_actual = 0;
    size_t stack_actual = 0;
    a->rxbuf = furi_hal_psram_alloc_gate(
        ATV_MSG_MAX, ATV_MSG_MAX, &rx_psram, &rx_actual, &alloc_status);
    a->txbuf = furi_hal_psram_alloc_gate(
        ATV_MSG_MAX, ATV_MSG_MAX, &tx_psram, &tx_actual, &alloc_status);
    a->stack = furi_hal_memory_alloc_internal(ATV_WORKER_STACK_INTERNAL_BYTES);
    if(!a->stack) {
        a->stack = furi_hal_memory_alloc_critical(ATV_WORKER_STACK_INTERNAL_BYTES);
    }
    if(a->stack) stack_actual = ATV_WORKER_STACK_INTERNAL_BYTES;
    a->task_buf = furi_hal_memory_alloc_critical(sizeof(StaticTask_t));
    a->cmd_queue = xQueueCreate(2, sizeof(AtvCmdType));
    a->key_queue = xQueueCreate(16, sizeof(int));

    if(!a->rxbuf || !a->txbuf || !a->stack || !a->task_buf || !a->cmd_queue || !a->key_queue) {
        ESP_LOGE(TAG, "alloc failed");
        wlan_androidtv_free(a);
        return NULL;
    }

    if(!rx_psram || !tx_psram) {
        ESP_LOGW(
            TAG,
            "Android TV buffers: rx %s, tx %s, stack %u B (internal)",
            rx_psram ? "PSRAM" : "internal",
            tx_psram ? "PSRAM" : "internal",
            (unsigned)stack_actual);
    }

    a->task_done = false;
    a->task = xTaskCreateStaticPinnedToCore(
        atv_worker,
        "AtvWorker",
        (uint32_t)(stack_actual / sizeof(StackType_t)),
        a,
        4,
        a->stack,
        a->task_buf,
        0);
    if(!a->task) {
        ESP_LOGE(TAG, "task create failed");
        wlan_androidtv_free(a);
        return NULL;
    }
    wlan_hal_heap_trace(TAG, "ATV", "ready");
    return a;
}

void wlan_androidtv_free(WlanAndroidTv* a) {
    if(!a) return;
    if(a->task) {
        wlan_androidtv_disconnect(a);
        a->pin_ready = true; // release a pairing wait, if any
        AtvCmdType quit = AtvCmdQuit;
        xQueueSend(a->cmd_queue, &quit, portMAX_DELAY);
        for(int i = 0; i < 2000 && !a->task_done; ++i) furi_delay_ms(10);
        if(a->task_done) furi_delay_ms(20); // let the idle task reclaim the TCB
        a->task = NULL;
    }
    atv_tls_close(a);
    mbedtls_x509_crt_free(&a->client_crt);
    mbedtls_pk_free(&a->client_key);
    mbedtls_ctr_drbg_free(&a->ctr_drbg);
    mbedtls_entropy_free(&a->entropy);
    if(a->cmd_queue) vQueueDelete(a->cmd_queue);
    if(a->key_queue) vQueueDelete(a->key_queue);
    if(a->storage) furi_record_close(RECORD_STORAGE);
    if(a->rxbuf) furi_hal_psram_free(a->rxbuf);
    if(a->txbuf) furi_hal_psram_free(a->txbuf);
    if(a->stack) furi_hal_psram_free(a->stack);
    if(a->task_buf) furi_hal_psram_free(a->task_buf);
    furi_hal_psram_free(a);
    wlan_hal_heap_trace(TAG, "ATV", "close");
}

static void atv_enqueue(WlanAndroidTv* a, AtvCmdType cmd) {
    if(!a || !a->task || !a->cmd_queue) return;
    a->cancel = false;
    a->state = WlanAtvStateBusy;
    xQueueSend(a->cmd_queue, &cmd, portMAX_DELAY);
}

void wlan_androidtv_op_connect(WlanAndroidTv* a, const char* ip) {
    if(!a || !ip) return;
    strncpy(a->ip, ip, sizeof(a->ip) - 1);
    a->ip[sizeof(a->ip) - 1] = '\0';
    atv_enqueue(a, AtvCmdConnect);
}

void wlan_androidtv_op_pair_start(WlanAndroidTv* a, const char* ip) {
    if(!a || !ip) return;
    strncpy(a->ip, ip, sizeof(a->ip) - 1);
    a->ip[sizeof(a->ip) - 1] = '\0';
    a->pin_ready = false;
    atv_enqueue(a, AtvCmdPairStart);
}

void wlan_androidtv_op_pair_finish(WlanAndroidTv* a, const char* pin) {
    if(!a || !pin || a->state != WlanAtvStatePairShowPin) return;
    strncpy(a->pin, pin, sizeof(a->pin) - 1);
    a->pin[sizeof(a->pin) - 1] = '\0';
    a->state = WlanAtvStateBusy;
    a->pin_ready = true; // release the pairing wait in atv_do_pair
}

void wlan_androidtv_send_key(WlanAndroidTv* a, int keycode) {
    if(!a || !a->key_queue || !a->session_alive) return;
    xQueueSend(a->key_queue, &keycode, 0);
}

WlanAtvState wlan_androidtv_state(WlanAndroidTv* a) {
    return a ? a->state : WlanAtvStateIdle;
}

const char* wlan_androidtv_error(WlanAndroidTv* a) {
    return a ? a->error : "";
}

void wlan_androidtv_device_name(WlanAndroidTv* a, char* out, size_t sz) {
    if(!a || !out || sz == 0) return;
    strncpy(out, a->device_name, sz - 1);
    out[sz - 1] = '\0';
}

bool wlan_androidtv_is_connected(WlanAndroidTv* a) {
    return a && a->session_alive;
}

void wlan_androidtv_disconnect(WlanAndroidTv* a) {
    if(!a) return;
    a->cancel = true;
    a->pin_ready = true; // also release a pending pairing wait
    for(int i = 0; i < 1500; ++i) {
        WlanAtvState st = a->state;
        if(st != WlanAtvStateBusy && st != WlanAtvStatePairShowPin &&
           st != WlanAtvStateConnected && !a->session_alive)
            break;
        furi_delay_ms(10);
    }
}
