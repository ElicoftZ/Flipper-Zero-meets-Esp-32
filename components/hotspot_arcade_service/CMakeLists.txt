# Hotspot Arcade is a T-Embed-only port; Cardputer profiles build nothing.
# ESP-IDF's early requirement pass does not forward -DFLIPPER_BOARD (and
# furi_hal defaults it to Cardputer), so always capture the T-Embed dependency
# superset there. The real configure/build pass still selects the empty branch
# for Cardputer boards.
if(CMAKE_BUILD_EARLY_EXPANSION OR FLIPPER_BOARD STREQUAL "lilygo_t_embed_cc1101")
    idf_component_register(
        SRCS
            "hotspot_arcade_service.cpp"
        INCLUDE_DIRS "."
        PRIV_INCLUDE_DIRS "compat" "vendor/engine"
        REQUIRES hotspot_arcade_runtime
        PRIV_REQUIRES esp_timer esp_system heap freertos log furi storage btshim furi_hal notification
    )

    target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_17)
else()
    idf_component_register()
endif()

