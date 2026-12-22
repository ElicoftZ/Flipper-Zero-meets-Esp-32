find_package(Python3 REQUIRED COMPONENTS Interpreter)

get_filename_component(ESP32_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

set(ESP32_FAM_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(ESP32_FAM_REGISTRY_C "${ESP32_FAM_GENERATED_DIR}/applications.c")
set(ESP32_FAM_PORTED_CMAKE "${ESP32_FAM_GENERATED_DIR}/ported_apps.cmake")

if(NOT DEFINED FLIPPER_BOARD)
    set(FLIPPER_BOARD "waveshare_c6_1.9")
endif()

set(ENV{FLIPPER_BOARD} "${FLIPPER_BOARD}")

# The app list lives in fam_config.py, which CMake cannot see on its own. Without
# this, adding or removing an app leaves the previous generated registry and
# source list in place and the new app silently never builds.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ESP32_DIR}/fam_config.py")

execute_process(
    COMMAND
        ${Python3_EXECUTABLE}
        "${ESP32_DIR}/tools/fam/generate.py"
        --project-dir "${ESP32_DIR}"
        --config "${ESP32_DIR}/fam_config.py"
        --registry-out "${ESP32_FAM_REGISTRY_C}"
        --cmake-out "${ESP32_FAM_PORTED_CMAKE}"
    RESULT_VARIABLE ESP32_FAM_GENERATE_RESULT
    OUTPUT_VARIABLE ESP32_FAM_GENERATE_STDOUT
    ERROR_VARIABLE ESP32_FAM_GENERATE_STDERR
)

if(NOT ESP32_FAM_GENERATE_RESULT EQUAL 0)
    message(FATAL_ERROR "ESP32 FAM generation failed:\n${ESP32_FAM_GENERATE_STDOUT}\n${ESP32_FAM_GENERATE_STDERR}")
endif()

idf_component_register(
    SRCS "app_main.c" "firmware_update_boot.c" "${ESP32_FAM_REGISTRY_C}"
    INCLUDE_DIRS "."
    REQUIRES furi furi_hal input notification gui locale storage loader desktop btshim app_update momentum crashlog nvs_flash esp_app_format esp_http_client esp_wifi esp_netif esp_event lwip libsmb2 wifi
    LDFRAGMENTS "main.lf"
    EMBED_FILES "${ESP32_DIR}/sdcard/dolphin/firstboot.bin"
)

# Control Center tiles have no live caller yet. Keep I_CC_Icons and the icon
# sections it references in flash until the Control Center port lands.
idf_build_set_property(LINK_OPTIONS "-Wl,--undefined=I_CC_Icons" APPEND)

# QEMU bring-up (main/Kconfig.projbuild): the fail-soft paths in app_main.c are
# gated on the FLIPPER_QEMU macro, which only the QEMU sdkconfig overlay sets.
if(CONFIG_FLIPPER_QEMU)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FLIPPER_QEMU=1)
endif()

# Apps that own the panel directly (Meshtasic's colour canvas) need the same
# gate furi_hal uses so they can feed the QEMU display sink instead of esp_lcd.
if(CONFIG_FLIPPER_QEMU_DISPLAY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE FLIPPER_QEMU_DISPLAY)
endif()

if(NOT CMAKE_SCRIPT_MODE_FILE)
    include("${ESP32_FAM_PORTED_CMAKE}")

    add_dependencies(${COMPONENT_LIB} esp32_fam_stage_assets)

    set(ESP32_FAM_PORTED_COMPONENT_LIBS
        idf::app_update
        idf::archive
        idf::assets
        idf::ble_hid
        idf::ble_profile
        idf::btshim
        idf::datetime
        idf::desktop
        idf::dialogs
        idf::flipper_application
        idf::furi
        idf::furi_hal
        idf::fw_ota
        idf::gui
        idf::input
        idf::loader
        idf::locale
        idf::mbedtls
        idf::notification
        idf::storage
        idf::nfc
        idf::bit_lib
        idf::infrared
        idf::subghz
        idf::toolbox
        idf::esp_http_client
        idf::esp_http_server
        idf::lfrfid
        idf::libsmb2
        idf::mjs
        idf::micropython_embed
        idf::momentum
        idf::multiboot
        idf::nvs_flash
        idf::esp_app_format
        idf::wifi
    )

    # Hotspot Arcade service/runtime are T-Embed-only components.
    if(FLIPPER_BOARD STREQUAL "lilygo_t_embed_cc1101")
        list(APPEND ESP32_FAM_PORTED_COMPONENT_LIBS idf::hotspot_arcade_service)
    endif()

    foreach(esp32_fam_target IN LISTS ESP32_FAM_PORTED_OBJECT_TARGETS)
        target_link_libraries(${esp32_fam_target} PRIVATE ${ESP32_FAM_PORTED_COMPONENT_LIBS})
        target_include_directories(${esp32_fam_target} PRIVATE
            "${ESP32_DIR}/components"
            "${ESP32_DIR}/components/micropython_embed"
            "${ESP32_DIR}/lib"
            "${ESP32_DIR}/lib/subghz"
            "${ESP32_DIR}/lib/infrared"
            "${ESP32_DIR}/lib/infrared/encoder_decoder"
            "${ESP32_DIR}/lib/infrared/signal"
            "${ESP32_DIR}/lib/infrared/worker"
            "${ESP32_DIR}/lib/lfrfid"
            "${ESP32_DIR}/lib/lfrfid/protocols"
            "${ESP32_DIR}/lib/lfrfid/tools"
            "${ESP32_DIR}/lib/mjs"
            "${ESP32_DIR}/lib/mjs/common"
            "${ESP32_DIR}"
            "${ESP32_DIR}/applications"
            "${ESP32_DIR}/applications/main"
            "${ESP32_DIR}/applications/services"
            "${ESP32_DIR}/applications/settings"
            "${ESP32_DIR}/applications/system"
            "${ESP32_DIR}/applications/drivers"
            "${ESP32_DIR}/applications/debug"
            "${ESP32_DIR}/port_apps"
        )
        target_sources(${COMPONENT_LIB} PRIVATE $<TARGET_OBJECTS:${esp32_fam_target}>)
    endforeach()
endif()
