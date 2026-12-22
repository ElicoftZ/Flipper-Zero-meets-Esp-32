# Shared OTA core ported from ElicoftZ/Momuntum_Flipper_For_T_Embed (GPL-3.0).
# Used by the Dual Boot manager app for safe delayed restarts; the SD-card
# Firmware Update flow keeps its existing `updater` partition lookup and uses
# the same 5 MB factory-slot limit.
idf_component_register(
    SRCS "fw_ota.c"
    INCLUDE_DIRS "." ".."
    REQUIRES furi storage toolbox app_update esp_partition esp_app_format bootloader_support esp_system soc multiboot
)
