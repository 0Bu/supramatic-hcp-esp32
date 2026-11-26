idf_component_register(SRCS "main.cpp" INCLUDE_DIRS "."
    REQUIRES esp_system esp_timer esp_driver_gpio esp_driver_uart esp_driver_rmt
             esp_app_format esp_hw_support)
include(${CMAKE_CURRENT_LIST_DIR}/../../capture-board.cmake)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    SUPRAMATIC_BOARD_ATOMS3_LITE_A131=1 SUPRAMATIC_CAPTURE_MAC=${capture_mac_bytes})
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror -fstack-usage)
