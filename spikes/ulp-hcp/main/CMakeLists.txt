idf_component_register(SRCS "main.cpp" INCLUDE_DIRS "." "shared"
    REQUIRES ulp esp_system esp_hw_support esp_timer esp_driver_gpio esp_app_format
             mbedtls spi_flash esp_partition)
target_compile_definitions(${COMPONENT_LIB} PRIVATE SUPRAMATIC_BOARD_ATOMS3_LITE_A131=1
    POC_GENERATION=${POC_GENERATION})
set(contract_script "${CMAKE_CURRENT_SOURCE_DIR}/../../../scripts/ulp-owner-contract.py")
execute_process(COMMAND ${PYTHON} "${contract_script}" --header
    "${CMAKE_CURRENT_BINARY_DIR}/owner_contract.h" COMMAND_ERROR_IS_FATAL ANY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${contract_script}"
    "../owner-contract.json" "shared/probe.h" "shared/restart_proof.h" "shared/owner_state.h")
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror -fstack-usage)
ulp_embed_binary(ulp_probe "ulp/probe.c" "main.cpp")
