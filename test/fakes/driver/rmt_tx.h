#pragma once
#include "esp_err.h"
#include "gpio.h"
#include <cstddef>
#include <cstdint>
using rmt_channel_handle_t               = void*;
using rmt_encoder_handle_t               = void*;
inline constexpr int RMT_CLK_SRC_DEFAULT = 1;
struct rmt_tx_channel_config_t {
    gpio_num_t gpio_num{};
    int        clk_src{};
    uint32_t   resolution_hz{}, mem_block_symbols{}, trans_queue_depth{};
};
struct rmt_symbol_word_t {
    unsigned level0{}, duration0{}, level1{}, duration1{};
};
struct rmt_bytes_encoder_config_t {
    rmt_symbol_word_t bit0, bit1;
    struct {
        unsigned msb_first{};
    } flags;
};
struct rmt_transmit_config_t {};
esp_err_t rmt_new_tx_channel(const rmt_tx_channel_config_t*, rmt_channel_handle_t*);
esp_err_t rmt_new_bytes_encoder(const rmt_bytes_encoder_config_t*, rmt_encoder_handle_t*);
esp_err_t rmt_enable(rmt_channel_handle_t);
esp_err_t rmt_transmit(rmt_channel_handle_t, rmt_encoder_handle_t, const void*, size_t,
                       const rmt_transmit_config_t*);
esp_err_t rmt_tx_wait_all_done(rmt_channel_handle_t, int);
