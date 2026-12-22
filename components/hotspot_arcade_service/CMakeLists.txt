if(NOT DEFINED FLIPPER_BOARD)
    set(FLIPPER_BOARD "m5stack_cardputer_adv")
endif()

# Hotspot Arcade is a T-Embed-only port; Cardputer profiles build nothing.
if(FLIPPER_BOARD STREQUAL "lilygo_t_embed_cc1101")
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

