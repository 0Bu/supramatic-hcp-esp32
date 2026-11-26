#pragma once
#include <cstddef>
#include <cstdint>
#include "freertos/queue.h"
#include "esp_err.h"
using uart_port_t                     = int;
inline constexpr int UART_DATA_8_BITS = 3, UART_PARITY_EVEN = 2, UART_STOP_BITS_1 = 1;
inline constexpr int UART_HW_FLOWCTRL_DISABLE = 0, UART_SCLK_DEFAULT = 1, UART_PIN_NO_CHANGE = -1;
inline constexpr int UART_DATA     = 0;
inline constexpr int UART_FIFO_OVF = 1, UART_BUFFER_FULL = 2, UART_PARITY_ERR = 3,
                     UART_FRAME_ERR = 4, UART_BREAK = 5;
struct uart_config_t {
    int baud_rate{}, data_bits{}, parity{}, stop_bits{}, flow_ctrl{}, source_clk{};
};
struct uart_event_t {
    int    type{};
    size_t size{};
    bool   timeout_flag{};
};
esp_err_t uart_param_config(uart_port_t, const uart_config_t*);
esp_err_t uart_set_pin(uart_port_t, int, int, int, int);
esp_err_t uart_driver_install(uart_port_t, int, int, int, QueueHandle_t*, int);
esp_err_t uart_set_rx_timeout(uart_port_t, uint8_t);
void      uart_set_always_rx_timeout(uart_port_t, bool);
esp_err_t uart_wait_tx_done(uart_port_t, TickType_t);
esp_err_t uart_flush_input(uart_port_t);
int       uart_read_bytes(uart_port_t, void*, uint32_t, uint32_t);
int       uart_write_bytes(uart_port_t, const void*, size_t);
