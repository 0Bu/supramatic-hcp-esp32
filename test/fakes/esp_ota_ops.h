#pragma once
#include "esp_app_desc.h"
#include "esp_partition.h"
using esp_ota_handle_t = unsigned;
enum esp_ota_img_states_t {
    ESP_OTA_IMG_NEW,
    ESP_OTA_IMG_PENDING_VERIFY,
    ESP_OTA_IMG_VALID,
    ESP_OTA_IMG_INVALID,
    ESP_OTA_IMG_ABORTED,
    ESP_OTA_IMG_UNDEFINED = -1
};
inline constexpr size_t OTA_WITH_SEQUENTIAL_WRITES = 0xfffffffe;
const esp_partition_t*  esp_ota_get_running_partition();
const esp_partition_t*  esp_ota_get_boot_partition();
const esp_partition_t*  esp_ota_get_next_update_partition(const esp_partition_t*);
esp_err_t               esp_ota_get_state_partition(const esp_partition_t*, esp_ota_img_states_t*);
esp_err_t               esp_ota_begin(const esp_partition_t*, size_t, esp_ota_handle_t*);
esp_err_t               esp_ota_write(esp_ota_handle_t, const void*, size_t);
esp_err_t               esp_ota_end(esp_ota_handle_t);
esp_err_t               esp_ota_abort(esp_ota_handle_t);
esp_err_t               esp_ota_set_boot_partition(const esp_partition_t*);
esp_err_t               esp_ota_get_partition_description(const esp_partition_t*, esp_app_desc_t*);
esp_err_t               esp_ota_mark_app_invalid_rollback();
esp_err_t               esp_ota_mark_app_valid_cancel_rollback();
esp_err_t               esp_ota_mark_app_invalid_rollback_and_reboot();
