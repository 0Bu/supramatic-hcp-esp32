#pragma once
using esp_err_t                                      = int;
inline constexpr esp_err_t ESP_OK                    = 0;
inline constexpr esp_err_t ESP_FAIL                  = -1;
inline constexpr esp_err_t ESP_ERR_INVALID_ARG       = 0x102;
inline constexpr esp_err_t ESP_ERR_INVALID_STATE     = 0x103;
inline constexpr esp_err_t ESP_ERR_INVALID_SIZE      = 0x104;
inline constexpr esp_err_t ESP_ERR_NVS_NOT_FOUND     = 0x1102;
inline constexpr esp_err_t ESP_ERR_NVS_NO_FREE_PAGES = 0x110d;

inline constexpr esp_err_t ESP_ERR_NOT_FOUND   = 0x105;
inline constexpr esp_err_t ESP_ERR_INVALID_CRC = 0x109;
inline constexpr esp_err_t ESP_ERR_TIMEOUT     = 0x107;
inline constexpr esp_err_t ESP_ERR_NO_MEM      = 0x101;
inline constexpr esp_err_t ESP_ERR_NOT_ALLOWED = 0x106;
