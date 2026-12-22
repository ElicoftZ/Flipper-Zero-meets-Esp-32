if(NOT DEFINED FLIPPER_BOARD)
    set(FLIPPER_BOARD "m5stack_cardputer_adv")
endif()

# Hotspot Arcade is a T-Embed-only port; Cardputer profiles build nothing.
if(FLIPPER_BOARD STREQUAL "lilygo_t_embed_cc1101")
    idf_component_register(
        SRCS
            "hotspot_arcade_runtime.c"
        INCLUDE_DIRS "."
        REQUIRES
            furi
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
