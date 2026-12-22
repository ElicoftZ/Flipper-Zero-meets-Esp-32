# Dynamic multi-boot core ported from ElicoftZ/Momuntum_Flipper_For_T_Embed
# (GPL-3.0). The partition table is partitions_multiboot_16mb.csv.
idf_component_register(SRCS "multiboot.c" "layout.c" "launcher_bridge.c" INCLUDE_DIRS "."
    REQUIRES furi storage app_update esp_partition bootloader_support spi_flash
             esp_rom esp_hw_support nvs_flash)
