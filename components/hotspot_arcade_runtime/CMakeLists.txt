# Hotspot Arcade is a T-Embed-only port; Cardputer profiles build nothing.
# ESP-IDF's early requirement pass does not forward -DFLIPPER_BOARD (and
# furi_hal defaults it to Cardputer), so always capture the T-Embed dependency
# superset there. The real configure/build pass still selects the empty branch
# for Cardputer boards.
if(CMAKE_BUILD_EARLY_EXPANSION OR FLIPPER_BOARD STREQUAL "lilygo_t_embed_cc1101")
    idf_component_register(
        SRCS
            "hotspot_arcade_runtime.c"
        INCLUDE_DIRS "."
        REQUIRES
            furi
            furi_hal
            storage
            btshim
            esp_wifi
            esp_netif
            esp_event
            esp_http_server
            lwip
        WHOLE_ARCHIVE
    )
else()
    idf_component_register()
endif()
