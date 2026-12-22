/**
 * @file fw_ota.h
 * @brief Shared OTA core for the T-Embed ESP32 port.
 *
 * Ported from ElicoftZ/Momuntum_Flipper_For_T_Embed (GPL-3.0).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Shared OTA core for the ESP32 port.
 *
 *  Layout requirement: Dual-OTA partition table (partitions_ota_16mb.csv,
 *  ota_0/ota_1/otadata) OR the multiboot layout with the reserved `updater`
 *  slot (partitions_multiboot_16mb.csv). On single-app layouts
 *  fw_ota_is_supported() returns false, leaving the USB/web flasher (esptool).
 *  In the multiboot layout `updater` is the only update target; the Dual Boot
 *  pool (ota_1..ota_15) is never overwritten.
 *
 *  Threading: fw_ota_flash_file() MUST run from an xTaskCreate task with an
 *  INTERNAL DRAM stack (esp_ota_write briefly disables the flash cache;
 *  a PSRAM stack causes a DoubleException). The other functions are pure
 *  storage IO and can be called from any thread. */

/** Staging path shared by every update path. */
#define FW_OTA_STAGE_DIR "/ext/update"
#define FW_OTA_STAGE_BIN FW_OTA_STAGE_DIR "/furi_esp32.bin"
/** FW marker: running version on SD (separate from /ext/version.txt = SD sync). */
#define FW_OTA_MARKER "/ext/.fw_version"
/** Project name ESP-IDF writes into the app descriptor (project(furi_esp32)). */
#define FW_OTA_PROJECT_NAME "furi_esp32"

typedef enum {
    FwOtaImageOk = 0,
    FwOtaImageFileNotFound,   /* file missing / empty */
    FwOtaImageNotAnImage,     /* no ESP image header (magic 0xE9) */
    FwOtaImageChipMismatch,   /* image built for another chip */
    FwOtaImageWrongProject,   /* app descriptor: not "furi_esp32" */
    FwOtaImageReadError,
} FwOtaImageStatus;

typedef struct {
    char version[32];      /* esp_app_desc_t.version (version_get_version) */
    char project_name[32]; /* esp_app_desc_t.project_name */
    char date[16];         /* build date */
    char time[16];         /* build time */
    uint16_t chip_id;      /* esp_chip_id_t from the image header */
    uint32_t size;         /* file size */
} FwOtaImageInfo;

/** true when an inactive OTA partition exists (Dual-OTA layout). */
bool fw_ota_is_supported(void);

/** Label of the running app partition ("ota_0", "ota_1", "factory"). */
const char* fw_ota_running_partition_label(void);

/** Reads the file's image header + app descriptor and checks magic, chip ID
 *  and project name. out may be NULL. Pure file IO. */
FwOtaImageStatus fw_ota_inspect_image(const char* path, FwOtaImageInfo* out);

/** Human-readable FwOtaImageStatus (for logs/UI). */
const char* fw_ota_image_status_str(FwOtaImageStatus status);

/** Progress callback: bytes_done/bytes_total (called per chunk). */
typedef void (*FwOtaProgressCb)(uint32_t bytes_done, uint32_t bytes_total, void* ctx);

/** Flashes the .bin synchronously into the inactive OTA partition and sets it
 *  as the boot partition. On failure the reason is stored in err (if non-NULL).
 *  ONLY call from a task with an internal DRAM stack (see above). */
bool fw_ota_flash_file(
    const char* path,
    FwOtaProgressCb progress,
    void* progress_ctx,
    char* err,
    size_t err_size);

/** Read the FW marker /ext/.fw_version (trimmed). false when missing. */
bool fw_ota_marker_read(char* out, size_t out_size);

/** Write the FW marker. */
void fw_ota_marker_write(const char* version);

/** Sync the marker to the compiled version (version_get_version(NULL)) when it
 *  is missing or different. No-op when it already matches. */
void fw_ota_marker_sync(void);

/** One-shot flag "start the qFlipper bridge again after the reboot".
 *  Lives in RTC_NOINIT memory and survives esp_restart() (not power-on).
 *  Set by the OTA updater when the update came over USB RPC (qT-Embed) so the
 *  host finds the device again after restart; consumed by the desktop at boot
 *  (take = read + clear). */
void fw_ota_set_resume_qflipper(bool set);
bool fw_ota_take_resume_qflipper(void);

/** Restart from a dedicated task with an internal stack after delay_ms.
 *  Safe from any context (including PSRAM-stacked FuriThreads / RPC). */
void fw_ota_reboot_async(uint32_t delay_ms);

/** Restart into ROM download mode (serial bootloader, esptool protocol over
 *  USB-Serial-JTAG). Sets RTC_CNTL_FORCE_DOWNLOAD_BOOT and reboots after
 *  delay_ms from a task with an internal stack. Returns false when the chip
 *  cannot do it (not ESP32-S3/S2). */
bool fw_ota_reboot_to_download_mode_async(uint32_t delay_ms);

#ifdef __cplusplus
}
#endif
