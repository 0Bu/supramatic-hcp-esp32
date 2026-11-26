// SPDX-License-Identifier: AGPL-3.0-only
// Actual pinned SDK persistence/publication and add/remove endpoint behavior.
#include "esp_hap_controllers.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#define ESP_MFI_DEBUG(...) ((void)0)
#define HAP_KEYSTORE_NAMESPACE_CTRL "hap_ctrl"
constexpr int HAP_SUCCESS = 0, HAP_FAIL = -1, STATE_M2 = 2, STATE_M4 = 4;
constexpr int HAP_EVENT_CTRL_PAIRED = 1, HAP_EVENT_CTRL_UNPAIRED = 2;
constexpr int kTLVError_Unknown = 1, kTLVError_MaxPeers = 2, kTLVType_Identifier = 1,
              kTLVType_PublicKey = 2, kTLVType_Permissions = 3, kTLVType_State = 4;
struct {
    hap_ctrl_data_t controllers[HAP_MAX_CONTROLLERS]{};
    char*           setup_code{};
} hap_priv;
struct hap_tlv_data_t {
    uint8_t* bufptr;
    int      bufsize, curlen;
};
bool        fail_save{}, fail_delete{}, error_tlv{};
unsigned    events{}, closed{}, deletes{};
std::string incoming_id          = "new-controller";
uint8_t     incoming_permissions = 1;
int         hap_keystore_set(const char*, const char*, const uint8_t*, size_t) {
    return fail_save ? HAP_FAIL : HAP_SUCCESS;
}
int hap_keystore_delete(const char*, const char*) {
    ++deletes;
    return fail_delete ? HAP_FAIL : HAP_SUCCESS;
}
void hap_close_sessions_of_ctrl(hap_ctrl_data_t* ctrl) {
    assert(ctrl->valid);
    ++closed;
}
void hap_report_event(int, const char*, size_t) { ++events; }
void hap_prepare_error_tlv(int, int, uint8_t*, int, int* length) {
    error_tlv = true;
    *length   = 1;
}
int add_tlv(hap_tlv_data_t*, int, int, const void*) { return 0; }
int get_value_from_tlv(uint8_t*, int, int type, void* out, size_t size) {
    if (type == kTLVType_Identifier) {
        assert(incoming_id.size() < size);
        std::memcpy(out, incoming_id.c_str(), incoming_id.size() + 1);
        return incoming_id.size();
    }
    if (type == kTLVType_PublicKey) {
        std::memset(out, 0, size);
        return size;
    }
    *static_cast<uint8_t*>(out) = incoming_permissions;
    return 1;
}
constexpr int PROCESS_PAIR_SETUP = 1, kTLVError_Authentication = 3;
struct pair_setup_ctx_t {
    int      process;
    uint32_t project_code_generation;
};
unsigned setup_cleaned{};
void     hap_pair_setup_ctx_clean(void*) { ++setup_cleaned; }
void     hap_platform_memory_free(void* ptr) { std::free(ptr); }
#include "hap_controller_methods.inc"
int main() {
    uint8_t buffer[256]{};
    int     length{};
    fail_save = true;
    assert(hap_process_pair_add(buffer, 0, sizeof(buffer), &length) == HAP_FAIL && error_tlv);
    assert(hap_get_paired_controller_count() == 0 && events == 0);
    fail_save = false;
    error_tlv = false;
    assert(hap_process_pair_add(buffer, 0, sizeof(buffer), &length) == HAP_SUCCESS && !error_tlv);
    assert(hap_get_paired_controller_count() == 1 && events == 1);
    incoming_permissions = 0;
    fail_save            = true;
    assert(hap_process_pair_add(buffer, 0, sizeof(buffer), &length) == HAP_FAIL && error_tlv);
    assert(hap_priv.controllers[0].info.perms == 1 && hap_priv.controllers[0].valid);
    fail_save = false;
    error_tlv = false;
    assert(hap_process_pair_add(buffer, 0, sizeof(buffer), &length) == HAP_SUCCESS);
    assert(hap_priv.controllers[0].info.perms == 0);
    fail_delete = true;
    assert(hap_remove_all_controllers() == HAP_FAIL);
    assert(hap_get_paired_controller_count() == 1 && closed == 0);
    fail_delete = false;
    assert(hap_remove_all_controllers() == HAP_SUCCESS);
    assert(hap_get_paired_controller_count() == 0 && closed == 1 && deletes == 2);
    hap_set_setup_code("638-20-597");
    pair_setup_ctx_t exchange{PROCESS_PAIR_SETUP, project_code_generation};
    void*            context = &exchange;
    assert(hap_pair_setup_process(&context, buffer, 0, sizeof(buffer), &length) == HAP_SUCCESS);
    assert(context == &exchange && setup_cleaned == 0);
    hap_set_setup_code("135-79-246");
    assert(hap_pair_setup_process(&context, buffer, 0, sizeof(buffer), &length) == HAP_FAIL);
    assert(context == nullptr && setup_cleaned == 1 && error_tlv);
    std::free(hap_priv.setup_code);
    std::puts("Native SDK controllers: add/update failure returns error, old admin preserved, "
              "checked delete before session revocation/publication passed");
}
