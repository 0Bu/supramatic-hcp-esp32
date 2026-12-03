// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

namespace supramatic::board {
// Explicit build selection; no electrical board detection or pin probing.
#if defined(SUPRAMATIC_BOARD_XIAO_BENCH)
#error "Unsupported legacy board selection; only AtomS3 Lite + A131 is supported"
#endif
#if defined(ESP_PLATFORM) && !defined(SUPRAMATIC_BOARD_ATOMS3_LITE_A131)
#error "Unsupported board profile; only atoms3_lite_a131 is supported"
#endif
inline constexpr char     name[]         = "atoms3_lite_a131";
inline constexpr char     model[]        = "AtomS3 Lite + A131";
inline constexpr char     description[]  = "AtomS3 Lite + A131";
inline constexpr char     setup_button[] = "Atom";
inline constexpr int      rx_gpio        = 5;
inline constexpr int      tx_gpio        = 6;
inline constexpr int      led_gpio       = 35; // SK6812 RGB pixel (GRB)
inline constexpr bool     led_rgb        = true;
inline constexpr int      button_gpio    = 41;
inline constexpr int      uart_number    = 1;
inline constexpr int      baud_rate      = 57600;
inline constexpr unsigned flash_bytes    = 8U * 1024U * 1024U;
} // namespace supramatic::board
