#include "flipper_application.h"
#include "elf/elf_file.h"

#if defined(CONFIG_IDF_TARGET_ESP32S3)
#include <esp_intr_alloc.h> /* esp_intr_noniram_disable/enable */
#endif

#include <toolbox/path.h>

#include <stddef.h>
#include <string.h>

#define TAG "Fap"

struct FlipperApplication {
    ELFDebugInfo state;
    FlipperApplicationManifest manifest;
    ELFFile* elf;
    FuriThread* thread;
    void* ep_thread_args;
};

FlipperApplication*
    flipper_application_alloc(Storage* storage, const ElfApiInterface* api_interface) {
    furi_check(storage);

    FlipperApplication* app = calloc(1, sizeof(FlipperApplication));
    furi_check(app);

    app->elf = elf_file_alloc(storage, api_interface);
    if(!app->elf) {
        free(app);
        return NULL;
    }

    app->thread = NULL;
    app->ep_thread_args = NULL;

    return app;
}

bool flipper_application_is_plugin(FlipperApplication* app) {
    furi_check(app);
    return app->manifest.stack_size == 0;
}

void flipper_application_free(FlipperApplication* app) {
    if(!app) return;

    if(app->thread) {
        furi_thread_join(app->thread);
        furi_thread_free(app->thread);
    }

    elf_file_clear_debug_info(&app->state);

    if(elf_file_is_init_complete(app->elf)) {
        elf_file_call_fini(app->elf);
    }

    elf_file_free(app->elf);

    if(app->ep_thread_args) {
        free(app->ep_thread_args);
        app->ep_thread_args = NULL;
    }

    free(app);
}

static FlipperApplicationPreloadStatus flipper_application_validate_manifest(
    FlipperApplication* app) {
    furi_check(app);

    if(!flipper_application_manifest_is_valid(&app->manifest)) {
        return FlipperApplicationPreloadStatusInvalidManifest;
    }

    if(!flipper_application_manifest_is_target_compatible(&app->manifest)) {
        return FlipperApplicationPreloadStatusTargetMismatch;
    }

    const ElfApiInterface* api_interface = elf_file_get_api_interface(app->elf);
    if(api_interface) {
        if(!flipper_application_manifest_is_too_old(&app->manifest, api_interface)) {
            return FlipperApplicationPreloadStatusApiTooOld;
        }

        if(!flipper_application_manifest_is_too_new(&app->manifest, api_interface)) {
            return FlipperApplicationPreloadStatusApiTooNew;
        }
    }

    return FlipperApplicationPreloadStatusSuccess;
}

static bool flipper_application_process_manifest_section(
    File* file,
    size_t offset,
    size_t size,
    void* context) {
    FlipperApplicationManifest* manifest = context;

    if(size < sizeof(FlipperApplicationManifest)) {
        return false;
    }

    if(manifest == NULL) {
        return true;
    }

    return storage_file_seek(file, offset, true) &&
           storage_file_read(file, manifest, sizeof(FlipperApplicationManifest)) ==
               sizeof(FlipperApplicationManifest);
}

static FlipperApplicationPreloadStatus
    flipper_application_load(FlipperApplication* app, const char* path, bool load_full) {
    FURI_LOG_I(TAG, "Loading FAP: %s (full=%d)", path, load_full);

    if(!elf_file_open(app->elf, path)) {
        FURI_LOG_E(TAG, "elf_file_open failed for %s", path);
        return FlipperApplicationPreloadStatusInvalidFile;
    }

    // if we are loading full file
    if(load_full) {
        FURI_LOG_I(TAG, "Loading section table...");
        ElfLoadSectionTableResult load_result = elf_file_load_section_table(app->elf);
        if(load_result == ElfLoadSectionTableResultError) {
            FURI_LOG_E(TAG, "Section table load failed");
            return FlipperApplicationPreloadStatusInvalidFile;
        } else if(load_result == ElfLoadSectionTableResultNoMemory) {
            FURI_LOG_E(TAG, "Not enough RAM for section table");
            return FlipperApplicationPreloadStatusNotEnoughMemory;
        } else if(load_result == ElfLoadSectionTableResultUnsupportedCode) {
            return FlipperApplicationPreloadStatusUnsupportedCode;
        }
        FURI_LOG_I(TAG, "Section table loaded OK");
    }

    // load manifest section
    FURI_LOG_I(TAG, "Looking for .fapmeta section...");
    ElfProcessSectionResult meta_result = elf_process_section(
        app->elf, ".fapmeta", flipper_application_process_manifest_section, &app->manifest);
    if(meta_result != ElfProcessSectionResultSuccess) {
        FURI_LOG_E(TAG, ".fapmeta section result: %d (0=NotFound, 1=CannotProcess, 2=Success)", meta_result);
        return FlipperApplicationPreloadStatusInvalidFile;
    }

    FURI_LOG_I(
        TAG,
        "Manifest: magic=0x%08lX ver=%lu api=%u.%u target=%u stack=%u name='%s'",
        (unsigned long)app->manifest.base.manifest_magic,
        (unsigned long)app->manifest.base.manifest_version,
        app->manifest.base.api_version.major,
        app->manifest.base.api_version.minor,
        app->manifest.base.hardware_target_id,
        app->manifest.stack_size,
        app->manifest.name);

    return flipper_application_validate_manifest(app);
}

FlipperApplicationPreloadStatus
    flipper_application_preload_manifest(FlipperApplication* app, const char* path) {
    furi_check(app);
    furi_check(path);

    return flipper_application_load(app, path, false);
}

FlipperApplicationPreloadStatus flipper_application_preload(FlipperApplication* app, const char* path) {
    furi_check(app);
    furi_check(path);

    return flipper_application_load(app, path, true);
}

const FlipperApplicationManifest* flipper_application_get_manifest(FlipperApplication* app) {
    furi_check(app);

    return &app->manifest;
}

FlipperApplicationLoadStatus flipper_application_map_to_memory(FlipperApplication* app) {
    furi_check(app);

    ELFFileLoadStatus status = elf_file_load_sections(app->elf);

    switch(status) {
    case ELFFileLoadStatusSuccess:
        elf_file_init_debug_info(app->elf, &app->state);

        /* Cache coherency: relocated values were written via data cache.
         * 1. Write back data cache to PSRAM (so PSRAM has the new values)
         * 2. Invalidate instruction cache (so CPU fetches fresh code from PSRAM)
         * ROM functions Cache_WriteBack_All / Cache_Invalidate_ICache_All are only
         * present on Xtensa ESP32-S3.  Skip on RISC-V targets (C6 etc.). */
#if defined(CONFIG_IDF_TARGET_ESP32S3)
        extern void Cache_WriteBack_All(void);
        extern void Cache_Invalidate_ICache_All(void);
        /* The ROM Cache_* helpers briefly disable the cache. Any non-IRAM ISR
         * firing in that window faults with "Cache disabled but cached memory
         * region accessed" (seen as an RMT TX ISR crash during plugin load).
         * Mask non-IRAM interrupts across the cache ops — the same guard the
         * IDF flash driver uses for cache-disabled sections. */
        esp_intr_noniram_disable();
        Cache_WriteBack_All();
        Cache_Invalidate_ICache_All();
        esp_intr_noniram_enable();
        FURI_LOG_I(TAG, "Cache flushed: DCache writeback + ICache invalidate");
#endif

        return FlipperApplicationLoadStatusSuccess;
    case ELFFileLoadStatusMissingImports:
        return FlipperApplicationLoadStatusMissingImports;
    case ELFFileLoadStatusNoMemory:
        return FlipperApplicationLoadStatusNotEnoughMemory;
    default:
        return FlipperApplicationLoadStatusUnspecifiedError;
    }
}

static int32_t flipper_application_thread(void* context) {
    furi_check(context);
    FlipperApplication* app = (FlipperApplication*)context;

    FURI_LOG_I(TAG, "FAP thread started, calling init arrays...");
    elf_file_call_init(app->elf);

    FlipperApplicationEntryPoint entry_point = elf_file_get_entry_point(app->elf);
    FURI_LOG_I(TAG, "FAP entry point: %p, calling...", entry_point);

    /* NOTE: a debug "literal pool dump" used to be here. It data-READ the bytes
     * around the entry via `data_base - 256`, converting only the PSRAM range
     * (0x42..→0x3C..). On the no-PSRAM path the entry is an internal-SRAM
     * instruction address (0x403x..) which is FETCH-ONLY — the data read faulted
     * with "Cache disabled but cached memory region accessed" before the FAP ever
     * ran. Removed; the entry is executed directly below. */

    /* Test: call furi_record_open from FIRMWARE context to verify it works */
    FURI_LOG_I(TAG, "Test: furi_record_open from firmware...");
    void* test_gui = furi_record_open("gui");
    FURI_LOG_I(TAG, "Test: furi_record_open OK: %p", test_gui);
    furi_record_close("gui");
    FURI_LOG_I(TAG, "Test: furi_record_close OK");

    FURI_LOG_I(TAG, "Calling FAP entry point %p", entry_point);
    int32_t ret_code = entry_point(app->ep_thread_args);

    FURI_LOG_I(TAG, "FAP returned: %ld, calling fini arrays...", (long)ret_code);
    elf_file_call_fini(app->elf);

    return ret_code;
}

FuriThread* flipper_application_alloc_thread(FlipperApplication* app, const char* args) {
    furi_check(app);
    furi_check(app->thread == NULL);
    furi_check(!flipper_application_is_plugin(app));

    if(app->ep_thread_args) {
        free(app->ep_thread_args);
    }

    if(args) {
        app->ep_thread_args = strdup(args);
    } else {
        app->ep_thread_args = NULL;
    }

    const FlipperApplicationManifest* manifest = flipper_application_get_manifest(app);
    app->thread = furi_thread_alloc_ex(
        manifest->name, manifest->stack_size, flipper_application_thread, app);

    return app->thread;
}

const FlipperAppPluginDescriptor*
    flipper_application_plugin_get_descriptor(FlipperApplication* app) {
    furi_check(app);

    if(!flipper_application_is_plugin(app)) {
        return NULL;
    }

    if(!elf_file_is_init_complete(app->elf)) {
        elf_file_call_init(app->elf);
    }

    typedef const FlipperAppPluginDescriptor* (*get_lib_descriptor_t)(void);
    get_lib_descriptor_t lib_ep = elf_file_get_entry_point(app->elf);
    furi_check(lib_ep);

    const FlipperAppPluginDescriptor* lib_descriptor = lib_ep();

    FURI_LOG_D(
        TAG,
        "Library for %s, API v. %lu loaded",
        lib_descriptor->appid,
        lib_descriptor->ep_api_version);

    return lib_descriptor;
}

const char* flipper_application_preload_status_to_string(FlipperApplicationPreloadStatus status) {
    switch(status) {
    case FlipperApplicationPreloadStatusSuccess:
        return "Success";
    case FlipperApplicationPreloadStatusInvalidFile:
        return "Invalid file";
    case FlipperApplicationPreloadStatusNotEnoughMemory:
        return "Not enough RAM";
    case FlipperApplicationPreloadStatusInvalidManifest:
        return "Invalid file manifest";
    case FlipperApplicationPreloadStatusApiTooOld:
        return "Update Application to use with this Firmware (ApiTooOld)";
    case FlipperApplicationPreloadStatusApiTooNew:
        return "Update Firmware to use with this Application (ApiTooNew)";
    case FlipperApplicationPreloadStatusTargetMismatch:
        return "Hardware target mismatch";
    case FlipperApplicationPreloadStatusUnsupportedCode:
        return "SD app code cannot run in RAM on this build. Use a built-in app.";
    default:
        return "Unknown error";
    }
}

const char* flipper_application_load_status_to_string(FlipperApplicationLoadStatus status) {
    switch(status) {
    case FlipperApplicationLoadStatusSuccess:
        return "Success";
    case FlipperApplicationLoadStatusUnspecifiedError:
        return "Unknown error";
    case FlipperApplicationLoadStatusMissingImports:
        return "Update Firmware to use with this Application (MissingImports)";
    case FlipperApplicationLoadStatusNotEnoughMemory:
        return "Not enough RAM";
    default:
        return "Unknown error";
    }
}

/* -------------------------------------------------------------------------- */
/* FAP name/icon cache                                                        */
/*                                                                            */
/* Preloading a .fap manifest (open file + parse ELF + read .fapmeta) costs    */
/* ~15-40 ms per file on the SD card. Browsing a folder full of FAPs repeats   */
/* this for every entry on every open, which is why the app list is slow with  */
/* many apps. This memoises the extracted name + 10x10 icon per path, keyed    */
/* by file size and mtime, in a bounded persistent SD file so warm opens skip  */
/* the ELF parse. Any failure (no SD, allocation failure, corrupt cache)       */
/* transparently falls back to parsing, so the cache can only ever speed       */
/* things up, never break them.                                                */
/*                                                                            */
/* Adapted from Sor3nt v2.0.0's FAP name/icon cache (GPL-3.0). Unlike that      */
/* version this keeps a fixed-size hash index in internal RAM (no PSRAM          */
/* dependency), keys entries by path+size+mtime, caps the cache file at 64      */
/* records and verifies per-record checksums so a damaged cache is rebuilt.     */
/* -------------------------------------------------------------------------- */

#define FAP_ICON_CACHE_DIR         EXT_PATH("apps_data")
#define FAP_ICON_CACHE_PATH        EXT_PATH("apps_data/.fap_icon_cache")
#define FAP_ICON_CACHE_MAGIC       0x32434946u /* 'FIC2' */
#define FAP_ICON_CACHE_VERSION     1u
#define FAP_ICON_CACHE_MAX_ENTRIES 64u
#define FAP_ICON_CACHE_PATH_MAX    128u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t record_size;
    uint32_t count;
    uint32_t checksum;
} FapIconCacheHeader;

typedef struct {
    char path[FAP_ICON_CACHE_PATH_MAX];
    uint32_t size;
    uint32_t mtime;
    uint8_t has_icon;
    char name[FAP_MANIFEST_MAX_APP_NAME_LENGTH];
    uint8_t icon[FAP_MANIFEST_MAX_ICON_SIZE];
    uint8_t reserved[3];
    uint32_t checksum;
} FapIconCacheRecord;

typedef struct {
    uint32_t path_hash;
    uint32_t key_hash;
    uint32_t offset;
} FapIconCacheIndexEntry;

_Static_assert(sizeof(FapIconCacheHeader) == 20, "FAP icon cache header layout");
_Static_assert(sizeof(FapIconCacheRecord) == 208, "FAP icon cache record layout");

static struct {
    FuriMutex* mutex;
    bool load_attempted;
    bool disabled;
    uint32_t count;
    FapIconCacheIndexEntry entries[FAP_ICON_CACHE_MAX_ENTRIES];
} fap_icon_cache;

static uint32_t fap_icon_cache_hash_update(uint32_t hash, const void* data, size_t len) {
    const uint8_t* bytes = data;
    for(size_t i = 0; i < len; i++) {
        hash ^= bytes[i];
        hash *= 16777619u;
    }
    return hash;
}

static uint32_t fap_icon_cache_path_hash(const char* path) {
    return fap_icon_cache_hash_update(2166136261u, path, strlen(path));
}

static uint32_t fap_icon_cache_key_hash(const char* path, uint32_t size, uint32_t mtime) {
    uint32_t hash = fap_icon_cache_path_hash(path);
    hash = fap_icon_cache_hash_update(hash, &size, sizeof(size));
    hash = fap_icon_cache_hash_update(hash, &mtime, sizeof(mtime));
    return hash;
}

static uint32_t fap_icon_cache_header_checksum(const FapIconCacheHeader* header) {
    return fap_icon_cache_hash_update(
        2166136261u, header, offsetof(FapIconCacheHeader, checksum));
}

static FapIconCacheHeader fap_icon_cache_header_make(uint32_t count) {
    FapIconCacheHeader header;
    memset(&header, 0, sizeof(header));
    header.magic = FAP_ICON_CACHE_MAGIC;
    header.version = FAP_ICON_CACHE_VERSION;
    header.record_size = (uint32_t)sizeof(FapIconCacheRecord);
    header.count = count;
    header.checksum = fap_icon_cache_header_checksum(&header);
    return header;
}

static bool fap_icon_cache_header_is_valid(const FapIconCacheHeader* header) {
    return header->magic == FAP_ICON_CACHE_MAGIC &&
           header->version == FAP_ICON_CACHE_VERSION &&
           header->record_size == (uint32_t)sizeof(FapIconCacheRecord) &&
           header->count <= FAP_ICON_CACHE_MAX_ENTRIES &&
           header->checksum == fap_icon_cache_header_checksum(header);
}

static uint32_t fap_icon_cache_record_checksum(const FapIconCacheRecord* record) {
    return fap_icon_cache_hash_update(
        2166136261u, record, offsetof(FapIconCacheRecord, checksum));
}

static bool fap_icon_cache_record_is_valid(const FapIconCacheRecord* record) {
    return record->path[0] != '\0' && record->path[FAP_ICON_CACHE_PATH_MAX - 1] == '\0' &&
           record->has_icon <= 1 && record->checksum == fap_icon_cache_record_checksum(record);
}

static void fap_icon_cache_ensure_mutex(void) {
    /* The first metadata load happens on one thread (one file browser is active
     * at a time), so lazy mutex creation without an outer lock is safe. */
    if(!fap_icon_cache.mutex) {
        fap_icon_cache.mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    }
}

static bool fap_icon_cache_read_at(File* file, uint32_t offset, void* out, size_t size) {
    return storage_file_seek(file, offset, true) && storage_file_read(file, out, size) == size;
}

static bool fap_icon_cache_write_at(File* file, uint32_t offset, const void* data, size_t size) {
    return storage_file_seek(file, offset, true) && storage_file_write(file, data, size) == size;
}

static bool fap_icon_cache_read_record(
    Storage* storage,
    uint32_t offset,
    FapIconCacheRecord* record) {
    File* file = storage_file_alloc(storage);
    if(!file) return false;

    bool ok = false;
    if(storage_file_open(file, FAP_ICON_CACHE_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        if(fap_icon_cache_read_at(file, offset, record, sizeof(*record))) {
            ok = fap_icon_cache_record_is_valid(record);
        }
    }
    storage_file_close(file);
    storage_file_free(file);
    return ok;
}

static bool fap_icon_cache_write_record(
    Storage* storage,
    uint32_t offset,
    const FapIconCacheRecord* record) {
    File* file = storage_file_alloc(storage);
    if(!file) return false;

    bool ok = false;
    if(storage_file_open(file, FAP_ICON_CACHE_PATH, FSAM_READ_WRITE, FSOM_OPEN_EXISTING)) {
        ok = fap_icon_cache_write_at(file, offset, record, sizeof(*record));
    }
    storage_file_close(file);
    storage_file_free(file);
    return ok;
}

static void fap_icon_cache_rewrite_empty_locked(Storage* storage) {
    storage_simply_mkdir(storage, FAP_ICON_CACHE_DIR);
    File* file = storage_file_alloc(storage);
    if(!file) return;

    if(storage_file_open(file, FAP_ICON_CACHE_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        FapIconCacheHeader header = fap_icon_cache_header_make(0);
        storage_file_write(file, &header, sizeof(header));
    }
    storage_file_close(file);
    storage_file_free(file);
}

static bool fap_icon_cache_load_locked(Storage* storage) {
    if(fap_icon_cache.disabled) return false;
    if(fap_icon_cache.load_attempted) return true;
    fap_icon_cache.load_attempted = true;
    fap_icon_cache.count = 0;

    File* file = storage_file_alloc(storage);
    if(!file) {
        fap_icon_cache.disabled = true;
        return false;
    }

    bool opened = storage_file_open(file, FAP_ICON_CACHE_PATH, FSAM_READ, FSOM_OPEN_EXISTING);
    bool valid = false;

    if(opened) {
        const uint64_t file_size = storage_file_size(file);
        FapIconCacheHeader header;
        if(file_size >= sizeof(header) &&
           fap_icon_cache_read_at(file, 0, &header, sizeof(header)) &&
           fap_icon_cache_header_is_valid(&header) &&
           file_size ==
               (uint64_t)sizeof(header) + (uint64_t)header.count * header.record_size) {
            valid = true;
            for(uint32_t i = 0; i < header.count; i++) {
                FapIconCacheRecord record;
                const uint32_t offset =
                    (uint32_t)sizeof(header) + i * (uint32_t)sizeof(FapIconCacheRecord);
                if(storage_file_read(file, &record, sizeof(record)) != sizeof(record) ||
                   !fap_icon_cache_record_is_valid(&record)) {
                    valid = false;
                    break;
                }
                fap_icon_cache.entries[i].path_hash = fap_icon_cache_path_hash(record.path);
                fap_icon_cache.entries[i].key_hash =
                    fap_icon_cache_key_hash(record.path, record.size, record.mtime);
                fap_icon_cache.entries[i].offset = offset;
            }
            if(valid) {
                fap_icon_cache.count = header.count;
            }
        }
    }

    storage_file_close(file);
    storage_file_free(file);

    if(opened && !valid) {
        /* Corrupt or old-format cache: reset to an empty file. The manifest
         * parser rebuilds entries on the next misses. */
        fap_icon_cache.count = 0;
        fap_icon_cache_rewrite_empty_locked(storage);
        FURI_LOG_W(TAG, "Icon cache rebuilt: corrupt or stale format");
    }

    return true;
}

static bool fap_icon_cache_try_get(
    Storage* storage,
    const char* path,
    uint32_t size,
    uint32_t mtime,
    uint8_t** icon_ptr,
    FuriString* item_name) {
    fap_icon_cache_ensure_mutex();
    if(!fap_icon_cache.mutex) return false;

    bool hit = false;
    furi_mutex_acquire(fap_icon_cache.mutex, FuriWaitForever);
    if(fap_icon_cache_load_locked(storage) && !fap_icon_cache.disabled) {
        const uint32_t path_hash = fap_icon_cache_path_hash(path);
        const uint32_t key_hash = fap_icon_cache_key_hash(path, size, mtime);

        for(uint32_t i = 0; i < fap_icon_cache.count; i++) {
            if(fap_icon_cache.entries[i].path_hash != path_hash ||
               fap_icon_cache.entries[i].key_hash != key_hash) {
                continue;
            }

            FapIconCacheRecord record;
            if(!fap_icon_cache_read_record(storage, fap_icon_cache.entries[i].offset, &record)) {
                continue;
            }
            if(record.size != size || record.mtime != mtime ||
               strncmp(record.path, path, FAP_ICON_CACHE_PATH_MAX) != 0) {
                continue;
            }

            if(record.has_icon && *icon_ptr) {
                memcpy(*icon_ptr, record.icon, FAP_MANIFEST_MAX_ICON_SIZE);
            }
            furi_string_set_strn(
                item_name,
                record.name,
                strnlen(record.name, FAP_MANIFEST_MAX_APP_NAME_LENGTH));
            hit = true;
            break;
        }
    }
    furi_mutex_release(fap_icon_cache.mutex);
    return hit;
}

static bool fap_icon_cache_append_record_locked(
    Storage* storage,
    uint32_t count_before,
    const FapIconCacheRecord* record) {
    storage_simply_mkdir(storage, FAP_ICON_CACHE_DIR);
    const bool exists = storage_common_stat(storage, FAP_ICON_CACHE_PATH, NULL) == FSE_OK;
    File* file = storage_file_alloc(storage);
    if(!file) return false;

    bool ok = false;
    const FS_OpenMode open_mode = exists ? FSOM_OPEN_EXISTING : FSOM_CREATE_ALWAYS;
    if(storage_file_open(file, FAP_ICON_CACHE_PATH, FSAM_READ_WRITE, open_mode)) {
        uint64_t file_size = storage_file_size(file);
        if(file_size == 0) {
            FapIconCacheHeader header = fap_icon_cache_header_make(0);
            if(fap_icon_cache_write_at(file, 0, &header, sizeof(header))) {
                file_size = sizeof(header);
            }
        }

        const uint64_t expected =
            (uint64_t)sizeof(FapIconCacheHeader) +
            (uint64_t)count_before * sizeof(FapIconCacheRecord);
        if(file_size == expected) {
            if(fap_icon_cache_write_at(file, (uint32_t)expected, record, sizeof(*record))) {
                FapIconCacheHeader header = fap_icon_cache_header_make(count_before + 1);
                if(fap_icon_cache_write_at(file, 0, &header, sizeof(header))) {
                    ok = true;
                }
            }
        }
    }
    storage_file_close(file);
    storage_file_free(file);
    return ok;
}

static void fap_icon_cache_put(
    Storage* storage,
    const char* path,
    uint32_t size,
    uint32_t mtime,
    bool has_icon,
    const char* name,
    const void* icon) {
    const size_t path_len = strlen(path);
    if(path_len == 0 || path_len >= FAP_ICON_CACHE_PATH_MAX) return;

    fap_icon_cache_ensure_mutex();
    if(!fap_icon_cache.mutex) return;

    FapIconCacheRecord record;
    memset(&record, 0, sizeof(record));
    memcpy(record.path, path, path_len);
    record.size = size;
    record.mtime = mtime;
    record.has_icon = has_icon ? 1 : 0;
    if(name) {
        const size_t name_len = strnlen(name, FAP_MANIFEST_MAX_APP_NAME_LENGTH);
        memcpy(record.name, name, name_len);
    }
    if(has_icon && icon) {
        memcpy(record.icon, icon, FAP_MANIFEST_MAX_ICON_SIZE);
    }
    record.checksum = fap_icon_cache_record_checksum(&record);

    const uint32_t path_hash = fap_icon_cache_path_hash(path);
    const uint32_t key_hash = fap_icon_cache_key_hash(path, size, mtime);

    furi_mutex_acquire(fap_icon_cache.mutex, FuriWaitForever);
    if(fap_icon_cache_load_locked(storage) && !fap_icon_cache.disabled) {
        int32_t existing = -1;
        for(uint32_t i = 0; i < fap_icon_cache.count; i++) {
            if(fap_icon_cache.entries[i].path_hash != path_hash) continue;

            FapIconCacheRecord old;
            if(fap_icon_cache_read_record(storage, fap_icon_cache.entries[i].offset, &old) &&
               strncmp(old.path, path, FAP_ICON_CACHE_PATH_MAX) == 0) {
                existing = (int32_t)i;
                break;
            }
        }

        if(existing >= 0) {
            /* Same path, new size/mtime (or refreshed metadata): update the
             * slot in place so no stale name/icon can ever be returned. */
            if(fap_icon_cache_write_record(
                   storage, fap_icon_cache.entries[existing].offset, &record)) {
                fap_icon_cache.entries[existing].key_hash = key_hash;
            }
        } else if(fap_icon_cache.count < FAP_ICON_CACHE_MAX_ENTRIES) {
            const uint32_t index = fap_icon_cache.count;
            if(fap_icon_cache_append_record_locked(storage, index, &record)) {
                fap_icon_cache.entries[index].path_hash = path_hash;
                fap_icon_cache.entries[index].key_hash = key_hash;
                fap_icon_cache.entries[index].offset =
                    (uint32_t)sizeof(FapIconCacheHeader) +
                    index * (uint32_t)sizeof(FapIconCacheRecord);
                fap_icon_cache.count++;
            } else {
                /* File out of sync with the index: reset to empty and retry
                 * once, still bounded by the fixed slot count. */
                fap_icon_cache.count = 0;
                fap_icon_cache_rewrite_empty_locked(storage);
                if(fap_icon_cache_append_record_locked(storage, 0, &record)) {
                    fap_icon_cache.entries[0].path_hash = path_hash;
                    fap_icon_cache.entries[0].key_hash = key_hash;
                    fap_icon_cache.entries[0].offset = (uint32_t)sizeof(FapIconCacheHeader);
                    fap_icon_cache.count = 1;
                }
            }
        } else {
            /* Bounded cache is full: replace the oldest slot (FIFO). */
            const uint32_t offset = fap_icon_cache.entries[0].offset;
            if(fap_icon_cache_write_record(storage, offset, &record)) {
                memmove(
                    &fap_icon_cache.entries[0],
                    &fap_icon_cache.entries[1],
                    (FAP_ICON_CACHE_MAX_ENTRIES - 1) * sizeof(FapIconCacheIndexEntry));
                FapIconCacheIndexEntry* last =
                    &fap_icon_cache.entries[FAP_ICON_CACHE_MAX_ENTRIES - 1];
                last->path_hash = path_hash;
                last->key_hash = key_hash;
                last->offset = offset;
            }
        }
    }
    furi_mutex_release(fap_icon_cache.mutex);
}

bool flipper_application_load_name_and_icon(
    FuriString* path,
    Storage* storage,
    uint8_t** icon_ptr,
    FuriString* item_name) {
    furi_check(path);
    furi_check(storage);
    furi_check(icon_ptr);
    furi_check(item_name);

    const char* path_cstr = furi_string_get_cstr(path);

    uint32_t file_size = 0;
    uint32_t file_mtime = 0;
    bool cacheable = path_cstr[0] != '\0' && strlen(path_cstr) < FAP_ICON_CACHE_PATH_MAX;
    if(cacheable) {
        FileInfo info;
        if(storage_common_stat(storage, path_cstr, &info) == FSE_OK &&
           !file_info_is_dir(&info) && info.size <= 0xFFFFFFFFu &&
           storage_common_timestamp(storage, path_cstr, &file_mtime) == FSE_OK &&
           file_mtime != 0) {
            file_size = (uint32_t)info.size;
        } else {
            cacheable = false;
        }
    }

    if(cacheable &&
       fap_icon_cache_try_get(storage, path_cstr, file_size, file_mtime, icon_ptr, item_name)) {
        return true;
    }

    FlipperApplication* app = flipper_application_alloc(storage, NULL);
    if(!app) {
        return false;
    }

    FlipperApplicationPreloadStatus preload_res =
        flipper_application_preload_manifest(app, path_cstr);

    bool load_success = false;

    if(preload_res == FlipperApplicationPreloadStatusSuccess) {
        const FlipperApplicationManifest* manifest = flipper_application_get_manifest(app);
        const bool has_icon = manifest->has_icon != 0;

        /* Cache before touching item_name: callers like loader_menu pass the
         * same FuriString as both path and item_name, so setting the name
         * invalidates path_cstr. */
        if(cacheable) {
            fap_icon_cache_put(
                storage,
                path_cstr,
                file_size,
                file_mtime,
                has_icon,
                manifest->name,
                has_icon ? manifest->icon : NULL);
        }

        if(has_icon && *icon_ptr) {
            memcpy(*icon_ptr, manifest->icon, FAP_MANIFEST_MAX_ICON_SIZE);
        }
        furi_string_set_strn(
            item_name, manifest->name, strnlen(manifest->name, FAP_MANIFEST_MAX_APP_NAME_LENGTH));
        load_success = true;
    } else {
        FURI_LOG_W(
            TAG,
            "Metadata preload failed for %s: %s",
            path_cstr,
            flipper_application_preload_status_to_string(preload_res));
    }

    flipper_application_free(app);
    return load_success;
}
