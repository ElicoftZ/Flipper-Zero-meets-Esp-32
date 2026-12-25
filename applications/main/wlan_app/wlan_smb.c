#include "wlan_smb.h"
#include "wlan_hal.h"

#include <furi.h>
#include <storage/storage.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <furi_hal_memory.h>

// libsmb2 headers assume the POSIX headers are already in scope.
#include <time.h>
#include <sys/types.h>
#include <fcntl.h>
#include <errno.h>
#include <ctype.h>
#include <strings.h>

#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
#include <smb2/libsmb2-raw.h>
#include <smb2/libsmb2-share-enum.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Fixed-size path joins are always NUL-terminated and intentionally truncate
// pathological lengths; we check the snprintf result where it matters.
#pragma GCC diagnostic ignored "-Wformat-truncation"

#define TAG "WlanSmb"

// The worker stack, listing table, recursive snapshot and download chunk all
// come from PSRAM on the T-Embed. When PSRAM is absent (Cardputer) or full, the
// same helper falls back to the smaller internal sizes below. The TCB/queue
// stay in internal RAM (FreeRTOS touches them from ISR context).
#define WLAN_SMB_WORKER_STACK_PSRAM (32 * 1024)
#define WLAN_SMB_WORKER_STACK_INTERNAL (24 * 1024)
#define WLAN_SMB_DL_CHUNK_PSRAM (32 * 1024)
#define WLAN_SMB_DL_CHUNK_INTERNAL (2 * 1024)
#define WLAN_SMB_ENTRY_CAP_PSRAM WLAN_SMB_MAX_ENTRIES
#define WLAN_SMB_ENTRY_CAP_INTERNAL 24
#define WLAN_SMB_SNAP_MAX_PSRAM 512
#define WLAN_SMB_SNAP_MAX_INTERNAL 32
#define WLAN_SMB_TIMEOUT_S 8
#define WLAN_SMB_MIN_FREE_PSRAM (12 * 1024)
#define WLAN_SMB_MIN_FREE_INTERNAL (42 * 1024)
#define WLAN_SMB_MIN_LARGEST_PSRAM (4 * 1024)

typedef enum {
    SmbCmdNone = 0,
    SmbCmdConnect,
    SmbCmdList,
    SmbCmdDownload,
    SmbCmdQuit,
} SmbCmdType;

typedef enum {
    SmbErrConnect = 0,
    SmbErrDns,
    SmbErrTimeout,
    SmbErrAuth,
    SmbErrShare,
    SmbErrList,
    SmbErrFile,
    SmbErrRead,
    SmbErrWrite,
    SmbErrSd,
    SmbErrHeap,
    SmbErrCancel,
} SmbErrClass;

struct WlanSmb;
typedef struct {
    const char* name;
    int (*connect)(struct WlanSmb* s, const char* server, const char* user, const char* pass);
    int (*enum_shares)(struct WlanSmb* s);
    int (*list)(struct WlanSmb* s, const char* share, const char* path);
    int (*download)(
        struct WlanSmb* s,
        const char* share,
        const char* rpath,
        bool is_dir,
        const char* local_base);
    void (*disconnect)(struct WlanSmb* s);
} WlanSmbBackend;

struct WlanSmb {
    const WlanSmbBackend* backend;

    TaskHandle_t task;
    StaticTask_t* task_buf;
    StackType_t* stack;
    QueueHandle_t cmd_queue;
    size_t stack_bytes;

    volatile WlanSmbState state;
    volatile bool cancel;
    volatile bool worker_exited;
    char error[WLAN_SMB_ERR_MAX];

    char server[64];
    char user[WLAN_SMB_USER_MAX];
    char pass[WLAN_SMB_PASS_MAX];

    SmbCmdType pending_type;
    char arg_share[WLAN_SMB_SHARE_MAX];
    char arg_path[WLAN_SMB_PATH_MAX];
    char arg_local[WLAN_SMB_PATH_MAX];
    bool arg_is_dir;

    WlanSmbEntry* entries;
    volatile uint16_t entry_count;
    uint16_t entry_cap;

    volatile uint32_t dl_files_done;
    volatile uint32_t dl_files_total;
    volatile uint64_t dl_bytes_done;
    char dl_current[WLAN_SMB_NAME_MAX];

    struct smb2_context* smb2;
    uint8_t* chunk;
    size_t chunk_size;
    bool prefer_psram;

    Storage* storage;
};

static char s_alloc_error[WLAN_SMB_ERR_MAX];

static bool smb_has_psram(void) {
    return furi_hal_psram_available();
}

static void* smb_alloc_sized(
    size_t psram_bytes,
    size_t internal_bytes,
    bool prefer_psram,
    bool* used_psram,
    size_t* actual_bytes) {
    if(prefer_psram) {
        FuriHalPsramStatus status = FuriHalPsramNoPsram;
        void* p = furi_hal_psram_alloc_gate(
            psram_bytes, internal_bytes, used_psram, actual_bytes, &status);
        if(p) return p;
    }
    if(used_psram) *used_psram = false;
    if(actual_bytes) *actual_bytes = internal_bytes;
    return furi_hal_memory_alloc_internal(internal_bytes);
}

static void* smb_realloc_sized(
    void* old_ptr,
    size_t old_alloc_bytes,
    size_t psram_bytes,
    size_t internal_bytes,
    bool prefer_psram,
    bool* used_psram,
    size_t* actual_bytes) {
    if(prefer_psram) {
        FuriHalPsramStatus status = FuriHalPsramNoPsram;
        void* p = furi_hal_psram_realloc_gate(
            old_ptr,
            old_alloc_bytes,
            psram_bytes,
            internal_bytes,
            used_psram,
            actual_bytes,
            &status);
        if(p) return p;
        return NULL;
    }
    void* p = furi_hal_memory_alloc_internal(internal_bytes);
    if(!p) return NULL;
    if(old_ptr) {
        const size_t copy_bytes =
            old_alloc_bytes < internal_bytes ? old_alloc_bytes : internal_bytes;
        if(copy_bytes) memcpy(p, old_ptr, copy_bytes);
        furi_hal_psram_free(old_ptr);
    }
    if(used_psram) *used_psram = false;
    if(actual_bytes) *actual_bytes = internal_bytes;
    return p;
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
static void smb_set_error_text(WlanSmb* s, const char* msg) {
    strncpy(s->error, msg ? msg : "unknown error", sizeof(s->error) - 1);
    s->error[sizeof(s->error) - 1] = '\0';
}

static bool smb_has_ci(const char* hay, const char* needle) {
    if(!hay || !needle || !*needle) return false;
    size_t n = strlen(needle);
    for(const char* p = hay; *p; ++p) {
        size_t i = 0;
        while(i < n && p[i] &&
              tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if(i == n) return true;
    }
    return false;
}

static void smb_set_error_class(WlanSmb* s, SmbErrClass cls, const char* raw) {
    const char* msg = "Connection failed";

    if(smb_has_ci(raw, "out of memory") || smb_has_ci(raw, "failed to alloc") ||
       smb_has_ci(raw, "malloc") || smb_has_ci(raw, "alloc failed")) {
        cls = SmbErrHeap;
    } else if(smb_has_ci(raw, "name or service") || smb_has_ci(raw, "nodename") ||
              smb_has_ci(raw, "getaddrinfo") || smb_has_ci(raw, "resolve") ||
              smb_has_ci(raw, "dns")) {
        cls = SmbErrDns;
    } else if(smb_has_ci(raw, "timeout") || smb_has_ci(raw, "timed out")) {
        cls = SmbErrTimeout;
    } else if(
        smb_has_ci(raw, "socket connect failed") ||
        smb_has_ci(raw, "connect failed with errno") ||
        smb_has_ci(raw, "connection refused") || smb_has_ci(raw, "network is unreachable") ||
        smb_has_ci(raw, "no route")) {
        cls = SmbErrConnect;
    }

    switch(cls) {
    case SmbErrHeap:
        msg = "Not enough RAM for SMB";
        break;
    case SmbErrDns:
        msg = "DNS lookup failed";
        break;
    case SmbErrTimeout:
        msg = "Server timeout";
        break;
    case SmbErrAuth:
        msg = "Login failed (user/pass)";
        break;
    case SmbErrShare:
        if(smb_has_ci(raw, "bad_network_name")) {
            msg = "Share not found";
        } else if(smb_has_ci(raw, "access_denied")) {
            msg = "Share access denied";
        } else {
            msg = "Share open failed";
        }
        break;
    case SmbErrList:
        if(smb_has_ci(raw, "access_denied")) {
            msg = "Folder access denied";
        } else {
            msg = "Folder open failed";
        }
        break;
    case SmbErrFile:
        if(smb_has_ci(raw, "not found") || smb_has_ci(raw, "object_name")) {
            msg = "File not found";
        } else {
            msg = "File open failed";
        }
        break;
    case SmbErrRead:
        msg = "SMB read failed";
        break;
    case SmbErrWrite:
        msg = "SD write failed";
        break;
    case SmbErrSd:
        msg = "SD card error";
        break;
    case SmbErrCancel:
        msg = "Cancelled";
        break;
    case SmbErrConnect:
    default:
        msg = "Connection failed";
        break;
    }
    smb_set_error_text(s, msg);
}

static void smb_entries_reset(WlanSmb* s) {
    s->entry_count = 0;
}

static int smb_entry_cmp(const void* a, const void* b) {
    const WlanSmbEntry* ea = a;
    const WlanSmbEntry* eb = b;
    if(ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

static void smb_entries_sort(WlanSmb* s) {
    if(s->entry_count > 1) qsort(s->entries, s->entry_count, sizeof(WlanSmbEntry), smb_entry_cmp);
}

static WlanSmbEntry* smb_entry_push(WlanSmb* s) {
    if(!s->entries || s->entry_count >= s->entry_cap) return NULL;
    WlanSmbEntry* e = &s->entries[s->entry_count++];
    memset(e, 0, sizeof(*e));
    return e;
}

static bool smb_ensure_entries(WlanSmb* s) {
    if(s->entries) return true;
    bool used_psram = false;
    size_t actual_bytes = 0;
    s->entries = smb_alloc_sized(
        sizeof(WlanSmbEntry) * WLAN_SMB_ENTRY_CAP_PSRAM,
        sizeof(WlanSmbEntry) * WLAN_SMB_ENTRY_CAP_INTERNAL,
        s->prefer_psram,
        &used_psram,
        &actual_bytes);
    s->entry_cap = s->entries ? (uint16_t)(actual_bytes / sizeof(WlanSmbEntry)) : 0;
    if(!s->entries) {
        s->entry_cap = 0;
        smb_set_error_text(s, "Not enough RAM for SMB");
        return false;
    }
    return true;
}

void wlan_smb_release_entries(WlanSmb* s) {
    if(!s) return;
    furi_hal_psram_free(s->entries);
    s->entries = NULL;
    s->entry_count = 0;
    s->entry_cap = 0;
}

static void smb_sanitize_component(char* name) {
    for(char* p = name; *p; ++p) {
        char c = *p;
        if(c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
           c == '>' || c == '|') {
            *p = '_';
        }
    }
}

static bool smb_mkdir_p(Storage* st, const char* path) {
    char buf[WLAN_SMB_PATH_MAX];
    if(!st || !path || !path[0]) return false;
    if(strlen(path) >= sizeof(buf)) return false;
    strcpy(buf, path);
    // Skip the leading slash so we do not call mkdir("") first.
    for(char* p = buf + 1; *p; ++p) {
        if(*p == '/') {
            *p = '\0';
            if(!storage_simply_mkdir(st, buf)) return false;
            *p = '/';
        }
    }
    return storage_simply_mkdir(st, buf);
}

// Build the local destination used by both the browser's overwrite check and
// the worker's download.  Keeping one function guarantees they agree.
bool wlan_smb_local_target(
    const char* share,
    const char* remote_path,
    bool is_dir,
    const char* local_base,
    char* out,
    size_t sz) {
    UNUSED(is_dir);
    if(!share || !share[0] || !local_base || !out || sz == 0) return false;

    char share_clean[WLAN_SMB_SHARE_MAX];
    strncpy(share_clean, share, sizeof(share_clean) - 1);
    share_clean[sizeof(share_clean) - 1] = '\0';
    smb_sanitize_component(share_clean);
    if(!share_clean[0]) return false;

    int n = snprintf(out, sz, "%s/%s", local_base, share_clean);
    if(n < 0 || (size_t)n >= sz) return false;

    const char* rpath = remote_path ? remote_path : "";
    if(!rpath[0]) return true;

    const char* last_slash = strrchr(rpath, '/');
    const char* parent_end = last_slash ? last_slash : rpath;
    const char* base = last_slash ? last_slash + 1 : rpath;

    // Append every parent path component, sanitized for FatFS.
    const char* p = rpath;
    while(p < parent_end) {
        while(p < parent_end && *p == '/') p++;
        if(p >= parent_end) break;
        const char* e = p;
        while(e < parent_end && *e != '/') e++;

        char seg[WLAN_SMB_NAME_MAX];
        size_t len = (size_t)(e - p);
        if(len >= sizeof(seg)) len = sizeof(seg) - 1;
        memcpy(seg, p, len);
        seg[len] = '\0';
        smb_sanitize_component(seg);

        size_t cur = strlen(out);
        n = snprintf(out + cur, sz - cur, "/%s", seg);
        if(n < 0 || (size_t)n >= sz - cur) return false;
        p = e;
    }

    if(base && *base) {
        char seg[WLAN_SMB_NAME_MAX];
        size_t len = strlen(base);
        if(len >= sizeof(seg)) len = sizeof(seg) - 1;
        memcpy(seg, base, len);
        seg[len] = '\0';
        smb_sanitize_component(seg);

        size_t cur = strlen(out);
        n = snprintf(out + cur, sz - cur, "/%s", seg);
        if(n < 0 || (size_t)n >= sz - cur) return false;
    }
    return true;
}

// ===========================================================================
// libsmb2 backend
// ===========================================================================
static int smb2_be_apply_error(WlanSmb* s, SmbErrClass cls, const char* what) {
    const char* e = s->smb2 ? smb2_get_error(s->smb2) : NULL;
    const char* raw = (e && *e) ? e : "failed";
    ESP_LOGW(TAG, "%s: %s", what, raw);
    smb_set_error_class(s, cls, raw);
    return -1;
}

static void smb2_be_disconnect(WlanSmb* s) {
    if(s->smb2) {
        smb2_disconnect_share(s->smb2);
        smb2_destroy_context(s->smb2);
        s->smb2 = NULL;
    }
}

static struct smb2_context* smb2_be_new_ctx(WlanSmb* s) {
    struct smb2_context* c = smb2_init_context();
    if(!c) return NULL;
    smb2_set_security_mode(c, SMB2_NEGOTIATE_SIGNING_ENABLED);
    smb2_set_timeout(c, WLAN_SMB_TIMEOUT_S);
    // Always set an explicit user, even "": libsmb2 otherwise keeps a
    // getlogin_r default that can be a dangling pointer on this port.  A
    // non-empty username with an empty password still uses NTLMv2 with an
    // empty password; empty user + empty pass attempts the guest/anonymous
    // session without the NTLMv2 hash path.
    smb2_set_user(c, s->user);
    if(s->user[0] || s->pass[0]) smb2_set_password(c, s->pass);
    return c;
}

static int smb2_be_open_share(WlanSmb* s, const char* share, SmbErrClass cls) {
    smb2_be_disconnect(s);
    s->smb2 = smb2_be_new_ctx(s);
    if(!s->smb2) {
        smb_set_error_text(s, "Not enough RAM for SMB");
        return -1;
    }
    int conn_rc = smb2_connect_share(s->smb2, s->server, share, s->user[0] ? s->user : "");
    if(conn_rc < 0) {
        int rc;
        if(conn_rc == -ENOMEM) {
            smb_set_error_text(s, "Not enough RAM for SMB");
            rc = -1;
        } else {
            rc = smb2_be_apply_error(s, cls, "connect");
        }
        smb2_be_disconnect(s);
        return rc;
    }
    return 0;
}

static int smb2_be_connect(WlanSmb* s, const char* server, const char* user, const char* pass) {
    strncpy(s->server, server, sizeof(s->server) - 1);
    s->server[sizeof(s->server) - 1] = '\0';
    strncpy(s->user, user ? user : "", sizeof(s->user) - 1);
    s->user[sizeof(s->user) - 1] = '\0';
    strncpy(s->pass, pass ? pass : "", sizeof(s->pass) - 1);
    s->pass[sizeof(s->pass) - 1] = '\0';

    // Validate the credentials by opening IPC$, then drop the session.  The
    // context keeps the credentials for per-share reconnects.
    if(smb2_be_open_share(s, "IPC$", SmbErrAuth) < 0) return -1;
    smb2_be_disconnect(s);
    return 0;
}

static int smb2_be_enum_shares(WlanSmb* s) {
    smb_entries_reset(s);
    if(smb2_be_open_share(s, "IPC$", SmbErrShare) < 0) return -1;

    struct srvsvc_NetrShareEnum_rep* rep = smb2_share_enum_sync(s->smb2, SHARE_INFO_1);
    if(!rep || rep->status != 0) {
        // A server that refuses the share enumeration still let us log in,
        // but the list cannot be shown; surface the reason instead of an
        // unexplained empty list.
        if(rep) {
            smb2_free_data(s->smb2, rep);
            smb_set_error_text(s, "Share list failed");
        } else {
            smb2_be_apply_error(s, SmbErrShare, "share list");
        }
        smb2_be_disconnect(s);
        return -1;
    }

    if(!smb_ensure_entries(s)) {
        smb2_free_data(s->smb2, rep);
        smb2_be_disconnect(s);
        return -1;
    }

    struct srvsvc_SHARE_INFO_1_CONTAINER* c1 = &rep->ses.ShareEnum.Level1;
    for(uint32_t i = 0; i < c1->EntriesRead; ++i) {
        struct srvsvc_SHARE_INFO_1* si = &c1->share_info_1[i];
        if(!si->netname) continue;
        uint32_t stype = si->type & 0x0F;
        if(stype != SRVSVC_SHARE_TYPE_DISKTREE) continue; // skip IPC$/printers
        WlanSmbEntry* e = smb_entry_push(s);
        if(!e) break;
        strncpy(e->name, si->netname, sizeof(e->name) - 1);
        e->name[sizeof(e->name) - 1] = '\0';
        e->is_dir = true;
        e->size = 0;
    }
    smb2_free_data(s->smb2, rep);
    smb_entries_sort(s);
    smb2_be_disconnect(s);
    return 0;
}

static int smb2_be_list(WlanSmb* s, const char* share, const char* path) {
    smb_entries_reset(s);
    if(smb2_be_open_share(s, share, SmbErrShare) < 0) return -1;

    struct smb2dir* dir = smb2_opendir(s->smb2, path ? path : "");
    if(!dir) {
        int rc = smb2_be_apply_error(s, SmbErrList, "opendir");
        smb2_be_disconnect(s);
        return rc;
    }

    if(!smb_ensure_entries(s)) {
        smb2_closedir(s->smb2, dir);
        smb2_be_disconnect(s);
        return -1;
    }

    struct smb2dirent* ent;
    while((ent = smb2_readdir(s->smb2, dir)) != NULL) {
        if(!ent->name) continue;
        if(strcmp(ent->name, ".") == 0 || strcmp(ent->name, "..") == 0) continue;
        WlanSmbEntry* e = smb_entry_push(s);
        if(!e) break;
        strncpy(e->name, ent->name, sizeof(e->name) - 1);
        e->name[sizeof(e->name) - 1] = '\0';
        e->is_dir = (ent->st.smb2_type == SMB2_TYPE_DIRECTORY);
        e->size = ent->st.smb2_size;
    }
    smb2_closedir(s->smb2, dir);
    smb_entries_sort(s);
    smb2_be_disconnect(s);
    return 0;
}

static int smb2_be_pull_file(WlanSmb* s, const char* remote, const char* local_path) {
    struct smb2fh* fh = smb2_open(s->smb2, remote, O_RDONLY);
    if(!fh) return smb2_be_apply_error(s, SmbErrFile, "open");

    File* out = storage_file_alloc(s->storage);
    if(!out) {
        smb2_close(s->smb2, fh);
        smb_set_error_text(s, "Not enough RAM for SMB");
        return -1;
    }
    if(!storage_file_open(out, local_path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(out);
        smb2_close(s->smb2, fh);
        smb_set_error_text(s, "SD write failed");
        return -1;
    }

    strncpy(s->dl_current, remote, sizeof(s->dl_current) - 1);
    s->dl_current[sizeof(s->dl_current) - 1] = '\0';

    int rc = 0;
    for(;;) {
        if(s->cancel) {
            rc = -1;
            smb_set_error_text(s, "Cancelled");
            break;
        }
        int n = smb2_read(s->smb2, fh, s->chunk, (uint32_t)s->chunk_size);
        if(n < 0) {
            rc = smb2_be_apply_error(s, SmbErrRead, "read");
            break;
        }
        if(n == 0) break; // EOF is authoritative; do not rely on stat size
        if(storage_file_write(out, s->chunk, (size_t)n) != (size_t)n) {
            smb_set_error_text(s, "SD write failed");
            rc = -1;
            break;
        }
        s->dl_bytes_done += (uint64_t)n;
    }

    storage_file_close(out);
    storage_file_free(out);
    smb2_close(s->smb2, fh);
    return rc;
}

static int smb2_be_pull_dir(WlanSmb* s, const char* rpath, const char* local_dir) {
    if(s->cancel) {
        smb_set_error_text(s, "Cancelled");
        return -1;
    }

    struct smb2dir* dir = smb2_opendir(s->smb2, rpath[0] ? rpath : "");
    if(!dir) return smb2_be_apply_error(s, SmbErrList, "opendir");

    // Snapshot this level; readdir pointers are invalidated by closedir.
    typedef struct {
        char name[WLAN_SMB_NAME_MAX];
        bool is_dir;
        uint64_t size;
    } Snap;
    uint32_t cap = 4;
    uint32_t max_cap = s->prefer_psram ? WLAN_SMB_SNAP_MAX_PSRAM : WLAN_SMB_SNAP_MAX_INTERNAL;
    uint32_t cnt = 0;
    if(cap > max_cap) cap = max_cap;
    bool snap_psram = false;
    size_t snap_actual = 0;
    Snap* snap = smb_alloc_sized(
        (size_t)cap * sizeof(Snap),
        (size_t)cap * sizeof(Snap),
        s->prefer_psram,
        &snap_psram,
        &snap_actual);
    if(!snap) {
        smb2_closedir(s->smb2, dir);
        smb_set_error_text(s, "Not enough RAM for SMB");
        return -1;
    }
    cap = (uint32_t)(snap_actual / sizeof(Snap));
    if(!snap_psram) max_cap = WLAN_SMB_SNAP_MAX_INTERNAL;
    if(cap < 1) cap = 1;

    struct smb2dirent* ent;
    while((ent = smb2_readdir(s->smb2, dir)) != NULL) {
        if(!ent->name) continue;
        if(strcmp(ent->name, ".") == 0 || strcmp(ent->name, "..") == 0) continue;
        if(cnt == cap) {
            if(cap >= max_cap) {
                smb2_closedir(s->smb2, dir);
                furi_hal_psram_free(snap);
                smb_set_error_text(s, "Folder has too many entries");
                return -1;
            }
            uint32_t ncap = cap * 2;
            if(ncap > max_cap) ncap = max_cap;
            uint32_t internal_cap =
                ncap > WLAN_SMB_SNAP_MAX_INTERNAL ? WLAN_SMB_SNAP_MAX_INTERNAL : ncap;
            bool new_psram = false;
            size_t new_actual = 0;
            Snap* n = smb_realloc_sized(
                snap,
                snap_actual,
                (size_t)ncap * sizeof(Snap),
                (size_t)internal_cap * sizeof(Snap),
                s->prefer_psram && snap_psram,
                &new_psram,
                &new_actual);
            if(!n) {
                smb2_closedir(s->smb2, dir);
                furi_hal_psram_free(snap);
                smb_set_error_text(s, "Not enough RAM for SMB");
                return -1;
            }
            snap = n;
            snap_actual = new_actual;
            snap_psram = new_psram;
            cap = (uint32_t)(snap_actual / sizeof(Snap));
            if(!snap_psram && max_cap > WLAN_SMB_SNAP_MAX_INTERNAL) {
                max_cap = WLAN_SMB_SNAP_MAX_INTERNAL;
            }
            if(cnt >= cap) {
                smb2_closedir(s->smb2, dir);
                furi_hal_psram_free(snap);
                smb_set_error_text(s, "Not enough RAM for SMB");
                return -1;
            }
        }
        strncpy(snap[cnt].name, ent->name, sizeof(snap[cnt].name) - 1);
        snap[cnt].name[sizeof(snap[cnt].name) - 1] = '\0';
        snap[cnt].is_dir = (ent->st.smb2_type == SMB2_TYPE_DIRECTORY);
        snap[cnt].size = ent->st.smb2_size;
        cnt++;
    }
    smb2_closedir(s->smb2, dir);

    if(!smb_mkdir_p(s->storage, local_dir)) {
        furi_hal_psram_free(snap);
        smb_set_error_text(s, "SD card error");
        return -1;
    }

    int rc = 0;
    for(uint32_t i = 0; i < cnt && rc == 0; ++i) {
        if(s->cancel) {
            rc = -1;
            smb_set_error_text(s, "Cancelled");
            break;
        }
        char child_remote[WLAN_SMB_PATH_MAX];
        int nr = snprintf(
            child_remote, sizeof(child_remote), "%s%s%s", rpath, rpath[0] ? "/" : "", snap[i].name);
        if(nr < 0 || (size_t)nr >= sizeof(child_remote)) {
            rc = -1;
            smb_set_error_text(s, "Path too long");
            break;
        }

        char local_name[WLAN_SMB_NAME_MAX];
        strncpy(local_name, snap[i].name, sizeof(local_name) - 1);
        local_name[sizeof(local_name) - 1] = '\0';
        smb_sanitize_component(local_name);

        char child_local[WLAN_SMB_PATH_MAX];
        int nl = snprintf(child_local, sizeof(child_local), "%s/%s", local_dir, local_name);
        if(nl < 0 || (size_t)nl >= sizeof(child_local)) {
            rc = -1;
            smb_set_error_text(s, "Path too long");
            break;
        }

        if(snap[i].is_dir) {
            rc = smb2_be_pull_dir(s, child_remote, child_local);
        } else {
            rc = smb2_be_pull_file(s, child_remote, child_local);
            if(rc == 0) s->dl_files_done++;
        }
    }
    furi_hal_psram_free(snap);
    return rc;
}

static int
    smb2_be_download(WlanSmb* s, const char* share, const char* rpath, bool is_dir, const char* local_base) {
    s->dl_files_done = 0;
    s->dl_files_total = is_dir ? 0 : 1;
    s->dl_bytes_done = 0;
    s->dl_current[0] = '\0';

    if(smb2_be_open_share(s, share, SmbErrShare) < 0) return -1;

    char target_local[WLAN_SMB_PATH_MAX];
    if(!wlan_smb_local_target(share, rpath, is_dir, local_base, target_local, sizeof(target_local))) {
        smb_set_error_text(s, "Path too long");
        smb2_be_disconnect(s);
        return -1;
    }

    // Parent directory is the target minus the final component, except for a
    // whole-share download (rpath == "") where the target is the directory.
    char parent_local[WLAN_SMB_PATH_MAX];
    strncpy(parent_local, target_local, sizeof(parent_local) - 1);
    parent_local[sizeof(parent_local) - 1] = '\0';
    if(rpath && rpath[0]) {
        char* slash = strrchr(parent_local, '/');
        if(slash) *slash = '\0';
    }
    if(!smb_mkdir_p(s->storage, parent_local)) {
        smb_set_error_text(s, "SD card error");
        smb2_be_disconnect(s);
        return -1;
    }

    int rc;
    if(is_dir) {
        rc = smb2_be_pull_dir(s, rpath ? rpath : "", target_local);
    } else {
        rc = smb2_be_pull_file(s, rpath ? rpath : "", target_local);
        if(rc == 0) s->dl_files_done = 1;
    }
    smb2_be_disconnect(s);
    return rc;
}

static const WlanSmbBackend g_smb2_backend = {
    .name = "libsmb2 (SMB2/3)",
    .connect = smb2_be_connect,
    .enum_shares = smb2_be_enum_shares,
    .list = smb2_be_list,
    .download = smb2_be_download,
    .disconnect = smb2_be_disconnect,
};

// ===========================================================================
// Worker task
// ===========================================================================
static void smb_worker(void* ctx) {
    WlanSmb* s = ctx;
    SmbCmdType cmd;
    for(;;) {
        if(xQueueReceive(s->cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) continue;
        if(cmd == SmbCmdQuit) break;

        int rc = -1;
        switch(cmd) {
        case SmbCmdConnect:
            rc = s->backend->connect(s, s->server, s->user, s->pass);
            break;
        case SmbCmdList:
            if(s->arg_share[0] == '\0')
                rc = s->backend->enum_shares(s);
            else
                rc = s->backend->list(s, s->arg_share, s->arg_path);
            break;
        case SmbCmdDownload:
            rc = s->backend->download(
                s, s->arg_share, s->arg_path, s->arg_is_dir, s->arg_local);
            break;
        default:
            break;
        }
        s->state = (rc == 0) ? WlanSmbStateReady : WlanSmbStateError;
    }
    s->state = WlanSmbStateIdle;
    s->worker_exited = true;
    vTaskDelete(NULL);
}

// ===========================================================================
// Public API
// ===========================================================================
const char* wlan_smb_alloc_error(void) {
    return s_alloc_error;
}

WlanSmb* wlan_smb_alloc(void) {
    s_alloc_error[0] = '\0';
    wlan_hal_heap_trace(TAG, "SMB", "open");
    const size_t internal_min_largest = WLAN_SMB_WORKER_STACK_INTERNAL + 1024;
    const bool psram = smb_has_psram() &&
                       furi_hal_psram_gate(
                           sizeof(WlanSmbEntry) * WLAN_SMB_ENTRY_CAP_PSRAM, NULL, NULL) ==
                           FuriHalPsramAvailable &&
                       furi_hal_psram_gate(
                           WLAN_SMB_DL_CHUNK_PSRAM, NULL, NULL) == FuriHalPsramAvailable;
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t min_free = psram ? WLAN_SMB_MIN_FREE_PSRAM : WLAN_SMB_MIN_FREE_INTERNAL;
    size_t min_largest = psram ? WLAN_SMB_MIN_LARGEST_PSRAM : internal_min_largest;
    if(free_internal < min_free || largest_internal < min_largest) {
        if(largest_internal < min_largest) {
            snprintf(
                s_alloc_error,
                sizeof(s_alloc_error),
                "SMB needs %uK contiguous RAM, have %uK",
                (unsigned)(min_largest / 1024),
                (unsigned)(largest_internal / 1024));
        } else {
            snprintf(
                s_alloc_error,
                sizeof(s_alloc_error),
                "SMB needs %uK free RAM, have %uK",
                (unsigned)(min_free / 1024),
                (unsigned)(free_internal / 1024));
        }
        return NULL;
    }

    bool s_psram = false;
    size_t s_actual = 0;
    WlanSmb* s =
        smb_alloc_sized(sizeof(WlanSmb), sizeof(WlanSmb), psram, &s_psram, &s_actual);
    if(!s) {
        snprintf(s_alloc_error, sizeof(s_alloc_error), "SMB: out of memory");
        return NULL;
    }
    s->backend = &g_smb2_backend;
    s->state = WlanSmbStateIdle;
    s->prefer_psram = psram;
    s->storage = furi_record_open(RECORD_STORAGE);

    s->entries = NULL;
    s->entry_cap = 0;

    bool chunk_psram = false;
    size_t chunk_actual = 0;
    s->chunk = smb_alloc_sized(
        WLAN_SMB_DL_CHUNK_PSRAM,
        WLAN_SMB_DL_CHUNK_INTERNAL,
        psram,
        &chunk_psram,
        &chunk_actual);
    s->chunk_size = chunk_actual;

    bool stack_psram = false;
    size_t stack_actual = 0;
    s->stack = smb_alloc_sized(
        WLAN_SMB_WORKER_STACK_PSRAM,
        WLAN_SMB_WORKER_STACK_INTERNAL,
        psram,
        &stack_psram,
        &stack_actual);
    s->stack_bytes = stack_actual;
    s->task_buf = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s->cmd_queue = xQueueCreate(2, sizeof(SmbCmdType));

    if(!s->chunk || !s->stack || !s->task_buf || !s->cmd_queue || !s->storage) {
        snprintf(s_alloc_error, sizeof(s_alloc_error), "Not enough RAM for SMB");
        ESP_LOGE(TAG, "alloc failed");
        wlan_smb_free(s);
        return NULL;
    }

    if(!chunk_psram || !stack_psram) {
        ESP_LOGW(
            TAG,
            "SMB buffers: chunk %u B (%s), stack %u B (%s)",
            (unsigned)s->chunk_size,
            chunk_psram ? "PSRAM" : "internal",
            (unsigned)s->stack_bytes,
            stack_psram ? "PSRAM" : "internal");
    }

    s->task = xTaskCreateStaticPinnedToCore(
        smb_worker,
        "SmbWorker",
        (uint32_t)(s->stack_bytes / sizeof(StackType_t)),
        s,
        4,
        s->stack,
        s->task_buf,
        0);
    if(!s->task) {
        snprintf(s_alloc_error, sizeof(s_alloc_error), "SMB worker failed");
        wlan_smb_free(s);
        return NULL;
    }
    wlan_hal_heap_trace(TAG, "SMB", "ready");
    return s;
}

void wlan_smb_free(WlanSmb* s) {
    if(!s) return;
    if(s->task) {
        wlan_smb_cancel(s);
        SmbCmdType quit = SmbCmdQuit;
        xQueueSend(s->cmd_queue, &quit, portMAX_DELAY);
        // Wait until vTaskDelete() has finished with the TCB before freeing
        // the static stack and TCB memory.
        for(int i = 0; i < 2000 && eTaskGetState(s->task) != eDeleted; ++i) {
            furi_delay_ms(5);
        }
        // Let the idle task finish reaping the terminated static task before
        // its TCB/stack are returned to the heap.
        furi_delay_ms(20);
    }
    if(s->smb2) {
        smb2_disconnect_share(s->smb2);
        smb2_destroy_context(s->smb2);
        s->smb2 = NULL;
    }
    if(s->cmd_queue) vQueueDelete(s->cmd_queue);
    if(s->storage) furi_record_close(RECORD_STORAGE);
    furi_hal_psram_free(s->entries);
    furi_hal_psram_free(s->chunk);
    furi_hal_psram_free(s->stack);
    furi_hal_psram_free(s->task_buf);
    furi_hal_psram_free(s);
    wlan_hal_heap_trace(TAG, "SMB", "close");
}

static void smb_enqueue(WlanSmb* s, SmbCmdType cmd) {
    s->cancel = false;
    s->error[0] = '\0';
    s->state = WlanSmbStateBusy;
    xQueueSend(s->cmd_queue, &cmd, portMAX_DELAY);
}

void wlan_smb_op_connect(WlanSmb* s, const char* server_ip, const char* user, const char* pass) {
    if(!s) return;
    strncpy(s->server, server_ip, sizeof(s->server) - 1);
    s->server[sizeof(s->server) - 1] = '\0';
    strncpy(s->user, user ? user : "", sizeof(s->user) - 1);
    s->user[sizeof(s->user) - 1] = '\0';
    strncpy(s->pass, pass ? pass : "", sizeof(s->pass) - 1);
    s->pass[sizeof(s->pass) - 1] = '\0';
    smb_enqueue(s, SmbCmdConnect);
}

void wlan_smb_op_list(WlanSmb* s, const char* share, const char* path) {
    if(!s) return;
    strncpy(s->arg_share, share ? share : "", sizeof(s->arg_share) - 1);
    s->arg_share[sizeof(s->arg_share) - 1] = '\0';
    strncpy(s->arg_path, path ? path : "", sizeof(s->arg_path) - 1);
    s->arg_path[sizeof(s->arg_path) - 1] = '\0';
    smb_enqueue(s, SmbCmdList);
}

void wlan_smb_op_download(
    WlanSmb* s,
    const char* share,
    const char* remote_path,
    bool is_dir,
    const char* local_base) {
    if(!s) return;
    strncpy(s->arg_share, share ? share : "", sizeof(s->arg_share) - 1);
    s->arg_share[sizeof(s->arg_share) - 1] = '\0';
    strncpy(s->arg_path, remote_path ? remote_path : "", sizeof(s->arg_path) - 1);
    s->arg_path[sizeof(s->arg_path) - 1] = '\0';
    strncpy(s->arg_local, local_base ? local_base : "", sizeof(s->arg_local) - 1);
    s->arg_local[sizeof(s->arg_local) - 1] = '\0';
    s->arg_is_dir = is_dir;
    smb_enqueue(s, SmbCmdDownload);
}

WlanSmbState wlan_smb_state(WlanSmb* s) {
    return s ? s->state : WlanSmbStateIdle;
}

const char* wlan_smb_error(WlanSmb* s) {
    return s ? s->error : "";
}

uint16_t wlan_smb_entry_count(WlanSmb* s) {
    return s ? s->entry_count : 0;
}

bool wlan_smb_entry(WlanSmb* s, uint16_t idx, WlanSmbEntry* out) {
    if(!s || !out || idx >= s->entry_count) return false;
    *out = s->entries[idx];
    return true;
}

uint32_t wlan_smb_dl_files_done(WlanSmb* s) {
    return s ? s->dl_files_done : 0;
}

uint32_t wlan_smb_dl_files_total(WlanSmb* s) {
    return s ? s->dl_files_total : 0;
}

uint64_t wlan_smb_dl_bytes_done(WlanSmb* s) {
    return s ? s->dl_bytes_done : 0;
}

void wlan_smb_dl_current(WlanSmb* s, char* out, size_t sz) {
    if(!s || !out || sz == 0) return;
    strncpy(out, s->dl_current, sz - 1);
    out[sz - 1] = '\0';
}

bool wlan_smb_local_exists(
    WlanSmb* s,
    const char* share,
    const char* remote_path,
    bool is_dir,
    const char* local_base) {
    if(!s || !s->storage) return false;
    char target[WLAN_SMB_PATH_MAX];
    if(!wlan_smb_local_target(share, remote_path, is_dir, local_base, target, sizeof(target))) {
        return false;
    }
    return storage_common_exists(s->storage, target);
}

void wlan_smb_request_cancel(WlanSmb* s) {
    if(s) s->cancel = true;
}

void wlan_smb_cancel(WlanSmb* s) {
    if(!s) return;
    s->cancel = true;
    if(s->state != WlanSmbStateBusy) return;
    for(int i = 0; i < 1500 && s->state == WlanSmbStateBusy; ++i) {
        furi_delay_ms(10);
    }
}

void wlan_smb_disconnect(WlanSmb* s) {
    if(!s) return;
    wlan_smb_cancel(s);
    if(s->smb2) {
        smb2_disconnect_share(s->smb2);
        smb2_destroy_context(s->smb2);
        s->smb2 = NULL;
    }
    s->state = WlanSmbStateIdle;
}
