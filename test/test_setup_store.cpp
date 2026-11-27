#include "setup_store.hpp"
#include "nvs.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace supramatic::setup;
namespace {
std::vector<uint8_t> stored, stored_name;
esp_err_t            open_error{}, set_error{}, commit_error{}, read_error{};
bool                 too_large{}, second_read_error{};
unsigned             opens{}, closes{}, reads{}, sets{}, commits{};
Config               good() {
    Config c{};
    std::strcpy(c.code, "27841359");
    std::strcpy(c.setup_id, "AB12");
    seal(c);
    return c;
}
std::vector<uint8_t>& blob(const char* key) {
    if (std::strcmp(key, "config") == 0) return stored;
    assert(std::strcmp(key, "door_name") == 0);
    return stored_name;
}
void reset() {
    stored.clear();
    stored_name.clear();
    open_error = set_error = commit_error = read_error = 0;
    too_large = second_read_error = false;
    opens = closes = reads = sets = commits = 0;
}
} // namespace
esp_err_t nvs_open(const char* name, int, nvs_handle_t* h) {
    assert(std::strcmp(name, "sm_setup") == 0);
    if (open_error) return open_error;
    ++opens;
    *h = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) {
    assert(h == 1);
    ++closes;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char* key, void* out, size_t* size) {
    assert(h == 1);
    const auto& value = blob(key);
    ++reads;
    if (read_error) return read_error;
    if (value.empty()) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) {
        *size = too_large ? value.size() + 1 : value.size();
        return ESP_OK;
    }
    if (second_read_error) return ESP_FAIL;
    if (*size < value.size()) return ESP_ERR_INVALID_SIZE;
    std::memcpy(out, value.data(), value.size());
    *size = value.size();
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char* key, const void* in, size_t size) {
    assert(h == 1);
    ++sets;
    if (set_error) return set_error;
    blob(key).assign(static_cast<const uint8_t*>(in), static_cast<const uint8_t*>(in) + size);
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) {
    assert(h == 1);
    ++commits;
    return commit_error;
}
void test_door_name_store() {
    reset();
    const auto config = good();
    assert(save_config(config) == ESP_OK);
    const auto config_bytes = stored;

    DoorCardName name{}, loaded{};
    assert(normalize_door_name("Garage \"Nord\" \\ 🚗", name));
    loaded                   = name;
    const auto original_sets = sets;
    assert(load_door_name(loaded) == ESP_OK && loaded == DoorCardName{} && sets == original_sets);
    open_error = ESP_ERR_NVS_NOT_FOUND;
    assert(load_door_name(loaded) == ESP_OK && loaded == DoorCardName{});
    open_error = ESP_OK;

    assert(save_door_name(name) == ESP_OK);
    assert(load_door_name(loaded) == ESP_OK && loaded == name && stored == config_bytes);
    assert(save_door_name({}) == ESP_OK);
    assert(load_door_name(loaded) == ESP_OK && loaded == DoorCardName{});
    assert(stored == config_bytes);

    assert(save_door_name(name) == ESP_OK);
    read_error = ESP_FAIL;
    assert(load_door_name(loaded) == ESP_FAIL && loaded == DoorCardName{});
    assert(save_door_name(name) == ESP_FAIL);
    read_error = ESP_OK;
    stored_name.resize(name.size() - 1);
    assert(load_door_name(loaded) == ESP_ERR_INVALID_SIZE && loaded == DoorCardName{});
    stored_name.resize(name.size());
    stored_name[0] = 0x7f;
    assert(load_door_name(loaded) == ESP_ERR_INVALID_STATE && loaded == DoorCardName{});
    assert(save_door_name(name) == ESP_OK && load_door_name(loaded) == ESP_OK && loaded == name);
    assert(stored == config_bytes && opens == closes);

    auto invalid      = name;
    invalid.back()    = 'x';
    const auto writes = sets;
    assert(save_door_name(invalid) == ESP_ERR_INVALID_ARG && sets == writes);
    set_error = ESP_FAIL;
    assert(save_door_name(name) == ESP_FAIL && opens == closes);
    set_error    = ESP_OK;
    commit_error = ESP_FAIL;
    assert(save_door_name(name) == ESP_FAIL && opens == closes);
}

int main() {
    const uint8_t text[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    assert(config_crc(text, sizeof(text)) == 0xCBF43926U);
    Config value = good(), output = good();
    bool   missing{};
    assert(config_valid(value));
    // Deployed v1 records with an AP password load unchanged. Its bytes are now
    // reserved; neither a schema migration nor a WLAN/HomeKit reset is needed.
    Config legacy = value;
    std::strcpy(legacy.reserved, "abcdef0123456789");
    seal(legacy);
    assert(config_valid(legacy));
    assert(save_config(legacy) == ESP_OK);
    assert(load_config(output, missing) == ESP_OK && !missing &&
           std::memcmp(&legacy, &output, sizeof(legacy)) == 0);
    reset();
    assert(load_config(output, missing) == ESP_OK && missing);
    assert(save_config(value) == ESP_OK && opens == closes);
    assert(load_config(output, missing) == ESP_OK && !missing &&
           std::memcmp(&value, &output, sizeof(value)) == 0);
    value.active.ssid[0] = 'x';
    assert(!config_valid(value));
    seal(value);
    assert(config_valid(value));
    value.active.password[0] = 'x';
    seal(value);
    assert(!config_valid(value));
    reset();
    value     = good();
    set_error = ESP_FAIL;
    assert(save_config(value) == ESP_FAIL && commits == 0 && opens == closes);
    reset();
    commit_error = ESP_FAIL;
    assert(save_config(value) == ESP_FAIL && reads == 0 && opens == closes);
    reset();
    read_error = ESP_FAIL;
    assert(save_config(value) == ESP_FAIL && opens == closes);
    reset();
    too_large = true;
    assert(save_config(value) == ESP_ERR_INVALID_SIZE && opens == closes);
    reset();
    second_read_error = true;
    assert(save_config(value) == ESP_FAIL && opens == closes);
    reset();
    assert(save_config(value) == ESP_OK);
    stored.back() ^= 1;
    const auto before = output;
    assert(load_config(output, missing) == ESP_ERR_INVALID_STATE &&
           std::memcmp(&before, &output, sizeof(output)) == 0);
    assert(opens == closes);
    assert(token_equal("0123456789abcdef0123456789abcdef", "0123456789abcdef0123456789abcdef"));
    assert(!token_equal("0123456789abcdef0123456789abcdef", "0123456789abcdef0123456789abcdee"));
    assert(!token_equal("", ""));
    assert(!new_lease_proven(true, true, 4, 7, 4, 7));  // old live IP is not a new trial
    assert(!new_lease_proven(true, true, 4, 8, 4, 7));  // new IP from old association
    assert(!new_lease_proven(true, true, 5, 7, 4, 7));  // association without fresh DHCP
    assert(!new_lease_proven(true, false, 5, 8, 4, 7)); // wrong network
    assert(!new_lease_proven(false, true, 5, 8, 4, 7)); // historical IP event after disconnect
    assert(new_lease_proven(true, true, 5, 8, 4, 7));
    test_door_name_store();
    std::puts("Production setup store: CRC, missing/error/size/readback/commit failures, atomic "
              "publication and tokens passed");
}
