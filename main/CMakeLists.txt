set(sources app_main.cpp hcp_bus.cpp hcp_bus_esp32.cpp)
set(dependencies esp_timer esp_system esp_driver_uart esp_driver_gpio freertos)
# IDF expands REQUIRES in a separate CMake process, before normal configuration.
# Custom cache variables are not inherited there; build properties are.
idf_build_get_property(active_profile SUPRAMATIC_PROFILE)
idf_build_get_property(active_transport SUPRAMATIC_HCP_TRANSPORT)
idf_build_get_property(resident_bundle SUPRAMATIC_ULP_RESIDENT_BUNDLE)
idf_build_get_property(resident_role SUPRAMATIC_ULP_RESIDENT_ROLE)
idf_build_get_property(ota_channel SUPRAMATIC_OTA_CHANNEL)
if(active_profile STREQUAL "homekit_matter" AND active_transport STREQUAL "ulp" AND
   ota_channel STREQUAL "stable" AND NOT resident_bundle)
    set(stable_updates ON)
    list(APPEND sources ota_release.cpp ota_release_source.cpp)
    list(APPEND dependencies esp-tls json)
endif()
if(active_transport STREQUAL "ulp")
    list(APPEND sources hcp_ulp.cpp)
    list(APPEND dependencies ulp esp_hw_support mbedtls)
endif()
if(active_profile MATCHES "^homekit")
    if(active_transport STREQUAL "ulp")
        list(APPEND sources ulp_flash_probe.cpp ulp_update_guard.cpp)
        if(resident_bundle)
            list(APPEND sources hcp_ulp_migration.cpp)
            list(APPEND dependencies espressif__libsodium)
        endif()
        list(APPEND dependencies spi_flash)
    endif()
    list(APPEND sources homekit_adapter.cpp hap_platform.cpp native_wifi.cpp provisioning.cpp setup_store.cpp status_led.cpp diagnostics.cpp monitoring.cpp ota.cpp wifi_station_policy.cpp network_health.cpp syslog.cpp syslog_store.cpp syslog_udp.cpp mcp_server.cpp)
    list(APPEND dependencies esp_hap_core esp_hap_platform esp_hap_apple_profiles esp_event esp_wifi nvs_flash app_update esp_http_server esp_hw_support heap esp_netif
         esp_driver_usb_serial_jtag esp_driver_rmt espcoredump esp_partition espressif__mdns mbedtls vfs lwip)
endif()
if(active_profile STREQUAL "homekit_matter")
    list(APPEND sources matter_setup.cpp matter_store.cpp)
    list(APPEND dependencies esp_matter chip)
endif()
if(active_profile MATCHES "^homekit")
    # Only the station-network UI is embedded; Wi-Fi onboarding uses Matter/BLE.
    set(embedded "${CMAKE_CURRENT_BINARY_DIR}/ui.html.gz")
    idf_component_register(SRCS ${sources} INCLUDE_DIRS "." REQUIRES ${dependencies}
                           EMBED_FILES ${embedded})
    idf_build_get_property(python PYTHON)
    set(bundle_ui "${CMAKE_SOURCE_DIR}/scripts/bundle-home-ui.py")
    add_custom_command(
        OUTPUT "${embedded}"
        COMMAND "${python}" "${bundle_ui}" "${embedded}"
        DEPENDS "${bundle_ui}" "${CMAKE_CURRENT_SOURCE_DIR}/www/ui.html"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/door-graffiti.jpg"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/door-graffiti-portrait.jpg"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/garage-toolbar.png"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/garage-workshop.jpg"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/garage-workshop-portrait.jpg"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/graffiti-wall.jpg"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/popup-spray.webp"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/pairing-lettering.png"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/pairing-spray.png"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/popup-config.webp"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/popup-actions.webp"
                "${CMAKE_CURRENT_SOURCE_DIR}/www/wall-tag.webp"
        COMMENT "Bundling and gzipping the home-network UI"
        VERBATIM)
    add_custom_target(supramatic_pages_gz DEPENDS ${embedded})
    add_dependencies(${COMPONENT_LIB} supramatic_pages_gz)
else()
    idf_component_register(SRCS ${sources} INCLUDE_DIRS "." REQUIRES ${dependencies})
endif()
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror -fstack-usage)
if(ota_channel STREQUAL "stable")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SUPRAMATIC_OTA_STABLE_BUILD=1)
endif()
if(stable_updates)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SUPRAMATIC_STABLE_OTA=1)
    target_add_binary_data(${COMPONENT_LIB} "${CMAKE_SOURCE_DIR}/security/ota-public-key.txt" TEXT)
endif()
if(active_transport STREQUAL "ulp")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SUPRAMATIC_HCP_ULP=1)
    target_compile_options(${COMPONENT_LIB} PRIVATE -fno-strict-aliasing)
    target_link_options(${COMPONENT_LIB} INTERFACE "LINKER:--undefined=hcp_ulp_target_intents")
    if(resident_bundle)
        target_link_options(${COMPONENT_LIB} INTERFACE "LINKER:--undefined=hcp_ulp_candidate_target_intents")
    endif()
    # The SDK helper inherits a variable named sources. The component inventory
    # has already been consumed; do not feed HP sources into the ULP project.
    set(sources "")
    ulp_add_project(ulp_hcp "${CMAKE_CURRENT_SOURCE_DIR}/ulp")
    set(contract_header "${CMAKE_CURRENT_BINARY_DIR}/ulp_product_contract.h")
    set(candidate_header "${CMAKE_CURRENT_BINARY_DIR}/ulp_candidate_contract.h")
    add_custom_command(OUTPUT "${candidate_header}"
        COMMAND ${PYTHON} "${CMAKE_SOURCE_DIR}/scripts/product-ulp-contract.py"
            --ulp-elf "${CMAKE_CURRENT_BINARY_DIR}/ulp_hcp/ulp_hcp.elf"
            --header "${candidate_header}"
            --macro-prefix HCP_ULP_CANDIDATE
        DEPENDS ulp_hcp "${CMAKE_CURRENT_BINARY_DIR}/ulp_hcp/ulp_hcp.bin"
                "${CMAKE_SOURCE_DIR}/scripts/product-ulp-contract.py"
                "${CMAKE_CURRENT_SOURCE_DIR}/ulp/mailbox.hpp"
        VERBATIM)
    if(resident_bundle)
        set(resident_bin "${CMAKE_CURRENT_BINARY_DIR}/ulp_resident.bin")
        set(resident_metadata "${CMAKE_CURRENT_BINARY_DIR}/ulp_resident.json")
        file(GLOB resident_parts "${resident_bundle}/*.bin")
        add_custom_command(OUTPUT "${contract_header}" "${resident_bin}" "${resident_metadata}"
            COMMAND ${PYTHON} "${CMAKE_SOURCE_DIR}/scripts/prepare-ulp-resident.py"
                --bundle "${resident_bundle}" --header "${contract_header}"
                --role "${resident_role}"
                --binary "${resident_bin}" --metadata "${resident_metadata}"
            DEPENDS "${CMAKE_SOURCE_DIR}/scripts/prepare-ulp-resident.py"
                "${CMAKE_SOURCE_DIR}/scripts/verify-ota-artifact.py"
                "${CMAKE_SOURCE_DIR}/scripts/check-product-ulp.py"
                "${resident_bundle}/ota-artifact.json" "${resident_bundle}/ulp-contract.json"
                "${resident_bundle}/ulp_hcp.bin" "${resident_bundle}/supramatic-hcp-esp32.elf"
                ${resident_parts} "${CMAKE_SOURCE_DIR}/security/ota-public-key.txt"
            VERBATIM)
        target_add_binary_data(${COMPONENT_LIB} "${resident_bin}" BINARY)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE SUPRAMATIC_ULP_RESIDENT_BRIDGE=1)
    else()
        add_custom_command(OUTPUT "${contract_header}"
            COMMAND ${PYTHON} "${CMAKE_SOURCE_DIR}/scripts/product-ulp-contract.py"
                --ulp-elf "${CMAKE_CURRENT_BINARY_DIR}/ulp_hcp/ulp_hcp.elf"
                --header "${contract_header}"
            DEPENDS "${candidate_header}" "${CMAKE_SOURCE_DIR}/scripts/product-ulp-contract.py"
            VERBATIM)
    endif()
    add_custom_target(supramatic_ulp_contract DEPENDS "${contract_header}" "${candidate_header}")
    add_dependencies(${COMPONENT_LIB} supramatic_ulp_contract)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()
if(active_profile STREQUAL "homekit_matter")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SUPRAMATIC_PROFILE_HOMEKIT_MATTER=1)
    # ESP-Matter relaxes SDK warnings globally; retain the native project-unit checks.
    target_compile_options(${COMPONENT_LIB} PRIVATE
        -Wmissing-field-initializers
        -Werror=uninitialized -Werror=maybe-uninitialized -Werror=array-bounds)
endif()
if(active_profile MATCHES "^homekit")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SUPRAMATIC_PROFILE_HOMEKIT=1)
    target_include_directories(${COMPONENT_LIB} PRIVATE
        "${CMAKE_SOURCE_DIR}/.cache/vendor/esp-homekit-sdk/components/homekit/esp_hap_core/src/priv_includes")
    target_link_options(${COMPONENT_LIB} INTERFACE "LINKER:--undefined=hap_platform_keystore_init_partition")
    target_link_options(${COMPONENT_LIB} INTERFACE "LINKER:--undefined=supramatic_ota_identity")
    target_link_options(${COMPONENT_LIB} INTERFACE "LINKER:--wrap=esp_wifi_set_config")
    target_link_options(${COMPONENT_LIB} INTERFACE "LINKER:--undefined=__wrap_esp_wifi_set_config")
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SUPRAMATIC_PROFILE_BUS_ONLY=1)
endif()

idf_build_get_property(active_board SUPRAMATIC_BOARD)
if(NOT active_board STREQUAL "atoms3_lite_a131")
    message(FATAL_ERROR "Unsupported board: only AtomS3 Lite + A131 is supported")
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE SUPRAMATIC_BOARD_ATOMS3_LITE_A131=1)
