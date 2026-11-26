#pragma once
#include <cstddef>
#include <cstdint>
struct uart_dev_t {
    bool idle;
};
extern uart_dev_t migration_fake_uart;
#define UART_LL_GET_HW(port) (&migration_fake_uart)
inline bool uart_ll_is_tx_idle(uart_dev_t* hw) { return hw->idle; }
void        uart_ll_write_txfifo(uart_dev_t*, const uint8_t*, size_t);
