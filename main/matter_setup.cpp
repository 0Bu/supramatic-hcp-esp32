// SPDX-License-Identifier: AGPL-3.0-only
// Matter commissions station Wi-Fi and remains active as the drive-lamp accessory.
#include "matter_setup.hpp"
#include "monitoring.hpp"
#include "matter_store.hpp"
#include "network_health.hpp"
#include "ota.hpp"
#include "board_profile.hpp"
#include "hcp_bus_esp32.hpp"
#include "diagnostics.hpp"
#include "status_led.hpp"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "driver/gpio.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <esp_matter.h>
#include <esp_matter_providers.h>
#include <data_model_provider/esp_matter_data_model_provider.h>
#include <app/server/Server.h>
#include <app/AttributeAccessInterface.h>
#include <app/AttributeAccessInterfaceRegistry.h>
#include <app/AttributePathParams.h>
#include <app/CommandHandler.h>
#include <app/data-model/Decode.h>
#include <crypto/CHIPCryptoPAL.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/ESP32/ConfigurationManagerImpl.h>
#include <platform/CommissionableDataProvider.h>
#include <platform/internal/GenericDeviceInstanceInfoProvider.ipp>
#include <setup_payload/OnboardingCodesUtil.h>
#include <lib/dnssd/ServiceNaming.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace supramatic::matter_setup {
namespace {
std::atomic<bool>        monitor_running{}, monitor_pending{};
Config                   config;
bool                     running{}, wifi_provisioned{};
std::atomic<bool>        fault{}; // Read by the CHIP command task and written by the setup owner.
std::atomic<const char*> fault_reason{"none"};
std::atomic<uint32_t>    fault_code{};
std::atomic<bool>        light_report_queued{}, code_report_queued{};
std::atomic<bool>        commissioned{}, credentials_dirty{}, initial_fabric_state_known{};
std::atomic<bool>        ble_memory_released{}, last_fabric_removed{};
std::atomic<bool>        network_repair_pending{}, commissioning_window_open{};
char                     cached_qr[128]{}, cached_manual[32]{};
// Guards the cache only. Code generation itself stays on the CHIP task.
std::atomic_flag pairing_lock = ATOMIC_FLAG_INIT;
uint64_t         now_ms() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }
void             record_fault(const char* reason, uint32_t code = 0) {
    // Owner-only writer, immutable literal reasons; preserve the first cause.
    if (fault.load()) return;
    fault_reason.store(reason);
    fault_code.store(code);
    fault.store(true);
    diagnostics::print("MATTER_FAULT reason=%s code=%u\n", reason, static_cast<unsigned>(code));
}
bool persist(Mode mode) {
    Config next = config;
    next.mode   = mode;
    seal(next);
    const auto result = save_config(next);
    if (result != ESP_OK) {
        record_fault("config_write", result);
        ESP_LOGE("matter_setup", "State persistence failed; no erase or restart");
        return false;
    }
    // The commissionable provider reads the immutable identity on the CHIP thread.
    config.mode = next.mode;
    config.crc  = next.crc;
    return true;
}
// Each board gets its own persisted passcode, discriminator and PAKE salt.
class SetupProvider final : public chip::DeviceLayer::CommissionableDataProvider {
public:
    CHIP_ERROR GetSetupDiscriminator(uint16_t& value) override {
        value = config.discriminator;
        return CHIP_NO_ERROR;
    }
    CHIP_ERROR SetSetupDiscriminator(uint16_t) override { return CHIP_ERROR_NOT_IMPLEMENTED; }
    CHIP_ERROR GetSetupPasscode(uint32_t& value) override {
        value = config.passcode;
        return CHIP_NO_ERROR;
    }
    CHIP_ERROR SetSetupPasscode(uint32_t) override { return CHIP_ERROR_NOT_IMPLEMENTED; }
    CHIP_ERROR GetSpake2pIterationCount(uint32_t& value) override {
        value = 1000;
        return CHIP_NO_ERROR;
    }
    CHIP_ERROR GetSpake2pSalt(chip::MutableByteSpan& output) override {
        if (output.size() < sizeof(config.salt)) return CHIP_ERROR_BUFFER_TOO_SMALL;
        std::memcpy(output.data(), config.salt, sizeof(config.salt));
        output.reduce_size(sizeof(config.salt));
        return CHIP_NO_ERROR;
    }
    CHIP_ERROR GetSpake2pVerifier(chip::MutableByteSpan& output, size_t& length) override {
        length = chip::Crypto::kSpake2p_VerifierSerialized_Length;
        if (output.size() < length) return CHIP_ERROR_BUFFER_TOO_SMALL;
        chip::Crypto::Spake2pVerifier verifier;
        CHIP_ERROR result = verifier.Generate(1000, chip::ByteSpan(config.salt), config.passcode);
        if (result == CHIP_NO_ERROR) result = verifier.Serialize(output);
        chip::Crypto::ClearSecretData(reinterpret_cast<uint8_t*>(&verifier), sizeof(verifier));
        return result;
    }
} provider;
using ProductInfoBase = chip::DeviceLayer::Internal::GenericDeviceInstanceInfoProvider<
    chip::DeviceLayer::Internal::ESP32Config>;
class ProductInfo final : public ProductInfoBase {
    static CHIP_ERROR name(char* output, size_t capacity) {
        constexpr char product[] = "supramatic-hcp-esp32";
        if (capacity < sizeof(product)) return CHIP_ERROR_BUFFER_TOO_SMALL;
        std::memcpy(output, product, sizeof(product));
        return CHIP_NO_ERROR;
    }

public:
    ProductInfo()
        : ProductInfoBase(chip::DeviceLayer::ConfigurationManagerImpl::GetDefaultInstance()) {}
    CHIP_ERROR GetVendorName(char* output, size_t capacity) override {
        return name(output, capacity);
    }
    CHIP_ERROR GetProductName(char* output, size_t capacity) override {
        return name(output, capacity);
    }
};
// --- MATTER LIGHT ADAPTER BEGIN ---
uint16_t                light_endpoint_id{};
esp_matter::endpoint_t* light_endpoint{};
uint64_t                next_light_report{}, next_code_report{};
bool                    light_reachable{};
bool light_feedback_available(const GarageObservation& observation, uint64_t now_us) {
    return !fault.load() && bus_contact_fresh(observation, now_us) &&
           observation_fresh(observation.garage.light_valid, observation.garage.last_light_us,
                             now_us, bus_max_age_us);
}
// The pinned SDK declares READ but does not invoke that application callback.
// Its data provider does invoke AAI before reading the cached OnOff value.
class LightReadAccess final : public chip::app::AttributeAccessInterface {
public:
    LightReadAccess()
        : AttributeAccessInterface(chip::Optional<chip::EndpointId>(),
                                   chip::app::Clusters::OnOff::Id) {}
    CHIP_ERROR Read(const chip::app::ConcreteReadAttributePath& path,
                    chip::app::AttributeValueEncoder&           encoder) override {
        if (path.mEndpointId == light_endpoint_id &&
            path.mAttributeId == chip::app::Clusters::OnOff::Attributes::OnOff::Id) {
            // The SDK's local get_val() uses an empty subject and needs the stored
            // value to publish HCP feedback before the endpoint becomes reachable.
            if (encoder.GetSubjectDescriptor().authMode == chip::Access::AuthMode::kNone)
                return CHIP_NO_ERROR;
            const auto observation = read_hcp_observation();
            if (!light_reachable || !light_feedback_available(observation, esp_timer_get_time()))
                return CHIP_IM_GLOBAL_STATUS(Failure);
            const auto control = read_light_control_status();
            return encoder.Encode(control.pending ||
                                          observation.garage.last_light_us < control.feedback_us
                                      ? control.target
                                      : observation.garage.light_on);
        }
        return CHIP_NO_ERROR; // Let the SDK encode other attributes.
    }
} light_read_access;
esp_err_t light_command_cb(const chip::app::ConcreteCommandPath& path, chip::TLV::TLVReader& reader,
                           void* opaque) {
    using namespace chip::app::Clusters::OnOff;
    auto* handler = static_cast<chip::app::CommandHandler*>(opaque);
    if (!handler) return ESP_FAIL;
    CHIP_ERROR decoded = CHIP_IM_GLOBAL_STATUS(InvalidCommand);
    if (path.mCommandId == Commands::On::Id) {
        Commands::On::DecodableType command;
        decoded = chip::app::DataModel::Decode(reader, command);
    } else if (path.mCommandId == Commands::Off::Id) {
        Commands::Off::DecodableType command;
        decoded = chip::app::DataModel::Decode(reader, command);
    } else if (path.mCommandId == Commands::Toggle::Id) {
        Commands::Toggle::DecodableType command;
        decoded = chip::app::DataModel::Decode(reader, command);
    }
    if (decoded != CHIP_NO_ERROR || path.mEndpointId != light_endpoint_id ||
        path.mClusterId != Id || !light_reachable ||
        !light_feedback_available(read_hcp_observation(), esp_timer_get_time())) {
        handler->AddStatus(path, chip::Protocols::InteractionModel::Status::Failure);
        return ESP_FAIL;
    }
    uint64_t revision{};
    // A command is a new explicit intent even if the SDK's cached value matches.
    // Otherwise Off can be swallowed while a UI-originated On is still in flight.
    const bool accepted =
        path.mCommandId == Commands::Toggle::Id
            ? toggle_light_command(&revision)
            : submit_light_command(path.mCommandId == Commands::On::Id, 0, &revision);
    diagnostics::print("MATTER_LIGHT command=%u accepted=%u revision=%llu\n",
                       static_cast<unsigned>(path.mCommandId), accepted ? 1U : 0U,
                       static_cast<unsigned long long>(revision));
    if (!accepted) {
        handler->AddStatus(path, chip::Protocols::InteractionModel::Status::Failure);
        return ESP_FAIL;
    }
    handler->AddStatus(path, chip::Protocols::InteractionModel::Status::Success);
    // The legacy dispatcher invokes the default handler only for ESP_OK. We
    // already decoded, admitted and answered this command. Consuming it avoids
    // a cached-value no-op or a second Toggle/attribute callback changing the goal.
    return ESP_ERR_NOT_FINISHED;
}
bool create_light(esp_matter::node_t* node) {
    esp_matter::endpoint::on_off_light::config_t light_config{};
    light_config.on_off.on_off = false;
    light_endpoint             = esp_matter::endpoint::on_off_light::create(
        node, &light_config, esp_matter::ENDPOINT_FLAG_BRIDGE, nullptr);
    if (!light_endpoint) return false;
    light_endpoint_id = esp_matter::endpoint::get_id(light_endpoint);
    auto* onoff       = esp_matter::cluster::get(light_endpoint, chip::app::Clusters::OnOff::Id);
    for (const auto id : {chip::app::Clusters::OnOff::Commands::Off::Id,
                          chip::app::Clusters::OnOff::Commands::On::Id,
                          chip::app::Clusters::OnOff::Commands::Toggle::Id}) {
        auto* command = esp_matter::command::get(onoff, id, esp_matter::COMMAND_FLAG_ACCEPTED);
        if (!command || (esp_matter::command::get_flags(command) & esp_matter::COMMAND_FLAG_CUSTOM))
            return false;
        esp_matter::command::set_user_callback(command, light_command_cb);
    }
    // Create the lamp first to retain its existing endpoint/OnOff paths and ACLs.
    // Static composition avoids dynamic endpoint allocation or a new NVS schema.
    esp_matter::endpoint::bridged_node::config_t bridged{};
    bridged.bridged_device_basic_information.reachable = false;
    uint8_t mac[6]{};
    if (esp_efuse_mac_get_default(mac) != ESP_OK) return false;
    std::snprintf(bridged.bridged_device_basic_information.unique_id,
                  sizeof(bridged.bridged_device_basic_information.unique_id),
                  "hcp-lamp-%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4],
                  mac[5]);
    if (esp_matter::endpoint::bridged_node::add(light_endpoint, &bridged) != ESP_OK) return false;
    esp_matter::endpoint::aggregator::config_t aggregator{};
    auto*                                      parent = esp_matter::endpoint::aggregator::create(
        node, &aggregator, esp_matter::ENDPOINT_FLAG_NONE, nullptr);
    return parent && esp_matter::endpoint::set_parent_endpoint(light_endpoint, parent) == ESP_OK &&
           chip::app::AttributeAccessInterfaceRegistry::Instance().Register(&light_read_access);
}

bool report_light_value(uint32_t cluster_id, uint32_t attribute_id, bool target) {
    auto* cluster = esp_matter::cluster::get(light_endpoint, cluster_id);
    auto* attr    = cluster ? esp_matter::attribute::get(cluster, attribute_id) : nullptr;
    esp_matter_attr_val_t value = esp_matter_invalid(nullptr);
    if (!attr || esp_matter::attribute::get_val(attr, &value) != ESP_OK) return false;
    if (value.val.b == target) return true;
    value = esp_matter_bool(target);
    return esp_matter::attribute::report(light_endpoint_id, cluster_id, attribute_id, &value) ==
           ESP_OK;
}
void report_light_reachable(bool reachable) {
    using namespace chip::app::Clusters;
    const bool was_reachable = light_reachable;
    // Reads fail closed even if updating the availability attribute fails.
    if (!reachable) light_reachable = false;
    if (report_light_value(BridgedDeviceBasicInformation::Id,
                           BridgedDeviceBasicInformation::Attributes::Reachable::Id, reachable))
        light_reachable = reachable;
    if (light_reachable != was_reachable) {
        // An OnOff subscription may have received Failure while HCP was unavailable.
        // Refresh that path even if the cached boolean still matches the lamp.
        esp_matter::data_model::provider::get_instance().ReportAttributeChanged(
            chip::app::AttributePathParams(light_endpoint_id, OnOff::Id,
                                           OnOff::Attributes::OnOff::Id));
        diagnostics::print("MATTER_LIGHT endpoint=%u reachable=%u\n", light_endpoint_id,
                           light_reachable ? 1U : 0U);
    }
}
void report_light(intptr_t) {
    if (!light_endpoint || light_endpoint_id == 0) return;
    const auto observation = read_hcp_observation();
    const auto control     = read_light_control_status();
    const auto now_us      = static_cast<uint64_t>(esp_timer_get_time());
    if (!light_feedback_available(observation, now_us)) {
        report_light_reachable(false);
        return;
    }
    // The shared owner covers UI and Matter alike. Do not undo an accepted
    // target with pre-dispatch feedback while debounce/confirmation is pending.
    if (control.pending || observation.garage.last_light_us < control.feedback_us) return;
    const bool current_on = observation.garage.light_on;

    auto* cluster = esp_matter::cluster::get(light_endpoint, chip::app::Clusters::OnOff::Id);
    auto* attr =
        cluster
            ? esp_matter::attribute::get(cluster, chip::app::Clusters::OnOff::Attributes::OnOff::Id)
            : nullptr;
    if (!attr) {
        report_light_reachable(false);
        return;
    }
    esp_matter_attr_val_t value = esp_matter_invalid(nullptr);
    if (esp_matter::attribute::get_val(attr, &value) != ESP_OK) {
        report_light_reachable(false);
        return;
    }
    if (value.val.b != current_on) {
        // A UI request can arrive while the CHIP task looks up the attribute.
        const auto latest = read_light_control_status();
        if (latest.pending || latest.revision != control.revision ||
            observation.garage.last_light_us < latest.feedback_us)
            return;
        // The SDK report API skips command callbacks. Physical feedback cannot
        // become another request, even while a different target is still pending.
        value             = esp_matter_bool(current_on);
        const auto result = esp_matter::attribute::report(
            light_endpoint_id, chip::app::Clusters::OnOff::Id,
            chip::app::Clusters::OnOff::Attributes::OnOff::Id, &value);
        diagnostics::print("MATTER_LIGHT report on=%u result=%d pending=%u\n", current_on ? 1U : 0U,
                           result, 0U);
        if (result != ESP_OK) {
            report_light_reachable(false);
            return;
        }
    }
    // Publish availability only after restoring actual feedback, never default Off.
    report_light_reachable(true);
}

esp_err_t attribute_cb(esp_matter::attribute::callback_type_t type, uint16_t endpoint_id,
                       uint32_t cluster_id, uint32_t attribute_id, esp_matter_attr_val_t* val,
                       void*) {
    if (type == esp_matter::attribute::PRE_UPDATE && endpoint_id == light_endpoint_id &&
        cluster_id == chip::app::Clusters::OnOff::Id &&
        attribute_id == chip::app::Clusters::OnOff::Attributes::OnOff::Id && val != nullptr) {
        const bool new_val = val->val.b;
        if (!light_feedback_available(read_hcp_observation(), esp_timer_get_time())) {
            diagnostics::print("MATTER_LIGHT write on=%u accepted=0 reason=feedback_unavailable\n",
                               new_val ? 1U : 0U);
            return ESP_FAIL;
        }
        uint64_t   revision{};
        const bool accepted = submit_light_command(new_val, 0, &revision);
        diagnostics::print("MATTER_LIGHT write on=%u accepted=%u revision=%llu\n",
                           new_val ? 1U : 0U, accepted ? 1U : 0U,
                           static_cast<unsigned long long>(revision));
        return accepted ? ESP_OK : ESP_FAIL;
    }
    return ESP_OK;
}
// --- MATTER LIGHT ADAPTER END ---

void event_cb(const chip::DeviceLayer::ChipDeviceEvent* event, intptr_t) {
    using namespace chip::DeviceLayer;
    if (event->Type == DeviceEventType::kCommissioningComplete) {
        commissioned.store(true);
        commissioning_window_open.store(false);
        credentials_dirty.store(true);
        std::printf("MATTER_EVENT commissioning_complete\n");
    } else if (event->Type == DeviceEventType::kBLEDeinitialized) {
        // This event follows the SDK's actual controller/host memory reclamation.
        ble_memory_released.store(true);
        diagnostics::trace_memory("matter_ble_released");
        std::printf("MATTER_EVENT ble_memory_released\n");
    } else if (event->Type == DeviceEventType::kSecureSessionEstablished) {
        diagnostics::trace_memory("matter_session_open");
    } else if (event->Type == DeviceEventType::kFabricRemoved) {
        const bool empty = chip::Server::GetInstance().GetFabricTable().FabricCount() == 0;
        commissioned.store(!empty);
        if (empty) {
            commissioning_window_open.store(false);
            credentials_dirty.store(false);
            last_fabric_removed.store(true);
        }
        std::printf(
            "MATTER_EVENT fabric_removed remaining=%u\n",
            static_cast<unsigned>(chip::Server::GetInstance().GetFabricTable().FabricCount()));
    } else if (event->Type == DeviceEventType::kFailSafeTimerExpired) {
        std::printf("MATTER_EVENT commissioning_expired; retry while setup window is open\n");
    }
}
esp_err_t identify_cb(esp_matter::identification::callback_type_t type, uint16_t, uint8_t effect,
                      uint8_t, void*) {
    using namespace esp_matter::identification;
    if (type == START)
        status_led::set_matter_identify(true);
    else if (type == STOP)
        status_led::set_matter_identify(false);
    else if (type == EFFECT) {
        // Finish/Stop cancel the effect. Other effects use the bounded identify pattern.
        status_led::set_matter_identify(false);
        if (effect < 0xFE) status_led::identify();
    }
    return ESP_OK;
}
bool remove_fabrics() {
    auto& table = chip::Server::GetInstance().GetFabricTable();
    while (table.FabricCount() != 0) {
        const auto index = table.begin()->GetFabricIndex();
        if (table.Delete(index) != CHIP_NO_ERROR) return false;
    }
    return true;
}
// CHIP task only: the commissioning window manager and the code generators are not thread safe.
void update_pairing_codes() {
    if (!chip::Server::GetInstance().GetCommissioningWindowManager().IsCommissioningWindowOpen()) {
        // Keep the owner-visible flag in step with the window; the CHIP task polls it while the
        // device is uncommissioned, so no other task has to call into CHIP for this answer.
        commissioning_window_open.store(false);
        return;
    }
    char                  qr[128]{}, manual[32]{};
    chip::MutableCharSpan qr_span(qr), manual_span(manual);
    const auto            flags = chip::RendezvousInformationFlags(
        chip::RendezvousInformationFlag::kBLE, chip::RendezvousInformationFlag::kOnNetwork);
    if (GetQRCode(qr_span, flags) == CHIP_NO_ERROR &&
        GetManualPairingCode(manual_span, flags) == CHIP_NO_ERROR) {
        commissioning_window_open.store(true);
        while (pairing_lock.test_and_set(std::memory_order_acquire)) {}
        std::snprintf(cached_qr, sizeof(cached_qr), "%s", qr);
        std::snprintf(cached_manual, sizeof(cached_manual), "%s", manual);
        pairing_lock.clear(std::memory_order_release);
        std::printf("MATTER_SETUP payload=%s manual=%s\n", qr, manual);
    }
}
void print_codes(intptr_t) { update_pairing_codes(); }
void network_diagnostics() {
    static char     previous[80]{};
    static uint64_t next_report{}, next_probe{};
    const auto      now = now_ms();
    if (now < next_probe) return;
    next_probe                = now + 1000;
    auto*               netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    wifi_ap_record_t    ap{};
    const bool          associated = netif && esp_netif_is_netif_up(netif);
    esp_netif_ip_info_t ip{};
    const bool ipv4     = netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0;
    const bool have_ap  = associated && ipv4 && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    char       rssi[12] = "unknown";
    if (have_ap) std::snprintf(rssi, sizeof(rssi), "%d", static_cast<int>(ap.rssi));
    esp_netif_dhcp_status_t status{};
    const char*             dhcp = "unavailable";
    if (netif && esp_netif_dhcpc_get_status(netif, &status) == ESP_OK) {
        switch (status) {
        case ESP_NETIF_DHCP_INIT:
            dhcp = "init";
            break;
        case ESP_NETIF_DHCP_STARTED:
            dhcp = "started";
            break;
        case ESP_NETIF_DHCP_STOPPED:
            dhcp = "stopped";
            break;
        default:
            break;
        }
    }
    char state[80]{};
    std::snprintf(state, sizeof(state), "associated=%u ipv4=%u dhcp=%s",
                  static_cast<unsigned>(associated), static_cast<unsigned>(ipv4), dhcp);
    if (std::strcmp(previous, state) == 0 && now < next_report) return;
    std::strcpy(previous, state);
    next_report         = now + 15000;
    constexpr auto caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    // No SSID, password, address, fabric identity or pairing material in diagnostics.
    std::printf("MATTER_NETWORK %s rssi=%s heap=%u largest=%u minimum=%u\n", state, rssi,
                static_cast<unsigned>(heap_caps_get_free_size(caps)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(caps)),
                static_cast<unsigned>(heap_caps_get_minimum_free_size(caps)));
}
} // namespace
bool shared_mdns_hostname(char* output, size_t capacity) {
    uint8_t               bytes[chip::DeviceLayer::ConfigurationManager::kPrimaryMACAddressLength];
    chip::MutableByteSpan mac(bytes);
    // Use the same source and formatter as CHIP's operational/commissionable advertiser.
    return chip::DeviceLayer::ConfigurationMgr().GetPrimaryMACAddress(mac) == CHIP_NO_ERROR &&
           chip::Dnssd::MakeHostName(output, capacity, mac) == CHIP_NO_ERROR;
}
bool start(bool wifi_configured, bool paired) {
    wifi_provisioned = wifi_configured;
    // An explicit full reset defers partition erasure until no CHIP task is running.
    nvs_handle_t reset_handle{};
    esp_err_t    reset_result = nvs_open("sm_matter", NVS_READONLY, &reset_handle);
    uint8_t      reset_pending{};
    if (reset_result == ESP_OK) {
        reset_result = nvs_get_u8(reset_handle, "reset", &reset_pending);
        nvs_close(reset_handle);
    }
    if (reset_result != ESP_OK && reset_result != ESP_ERR_NVS_NOT_FOUND) {
        record_fault("reset_read", reset_result);
        return false;
    }
    if (reset_pending > 1) {
        record_fault("reset_value", reset_pending);
        return false;
    }
    if (reset_pending && !erase()) {
        record_fault("reset_erase");
        return false;
    }
    bool       missing{};
    const auto loaded = load_config(config, missing);
    if (loaded != ESP_OK) {
        record_fault("config_read", loaded);
        return false;
    }
    if (missing) {
        config      = {};
        config.mode = Mode::Commissioning;
        do {
            config.passcode = 1 + esp_random() % 99'999'998;
        } while (!passcode_valid(config.passcode));
        config.discriminator = esp_random() & 4095;
        esp_fill_random(config.salt, sizeof(config.salt));
        if (!persist(config.mode)) return false;
    }
    // A persisted request from older firmware now re-enters Matter instead.
    if ((config.mode == Mode::HomeKitOnly || config.mode == Mode::Portal) &&
        !persist(Mode::Commissioning))
        return false;
    if (!should_start(config.mode)) {
        monitor_running.store(true);
        std::printf("MATTER_MODE state=%s\n", state());
        return true;
    }
    esp_matter::set_custom_commissionable_data_provider(&provider);
    // Construct only after HCP, NVS and native network startup; no SDK calls in global
    // constructors.
    static ProductInfo product_info;
    esp_matter::set_custom_device_instance_info_provider(&product_info);
    esp_matter::node::config_t node_config;
    std::strcpy(node_config.root_node.basic_information.node_label, "Antriebsbeleuchtung");
    auto* node = esp_matter::node::create(&node_config, attribute_cb, identify_cb);
    if (!node) {
        record_fault("node_create");
        return false;
    }
    auto* root  = esp_matter::endpoint::get(node, 0);
    auto* basic = esp_matter::cluster::get(root, chip::app::Clusters::BasicInformation::Id);
    if (!basic || !esp_matter::cluster::basic_information::event::create_leave(basic)) {
        record_fault("leave_event_create");
        return false;
    }
    if (!create_light(node)) {
        record_fault("light_create");
        return false;
    }
    running = true; // suppress project reconnects before Matter starts its network worker
    const auto started = esp_matter::start(event_cb);
    if (started != ESP_OK) {
        record_fault("stack_start", started);
        return false;
    }
    const CHIP_ERROR scheduled = chip::DeviceLayer::PlatformMgr().ScheduleWork(
        [](intptr_t context) {
            report_light(0);
            if (fault) return;
            std::printf("MATTER_LIGHT endpoint=%u type=0x0100\n", light_endpoint_id);
            const auto mode = static_cast<Mode>(context);
            if (chip::Server::GetInstance().GetFabricTable().FabricCount() != 0) {
                commissioned.store(true);
                credentials_dirty.store(true);
            } else if (mode == Mode::Commissioning)
                print_codes(0);
            initial_fabric_state_known.store(true);
        },
        static_cast<intptr_t>(config.mode));
    if (scheduled != CHIP_NO_ERROR) {
        record_fault("initial_schedule", scheduled.AsInteger());
        return false;
    }
    monitor_running.store(true);
    std::printf("MATTER_MODE state=%s\n", state());
    return true;
}
void probe() {
    if (!monitor_running.load() || monitor_pending.exchange(true)) return;
    monitoring::expect(monitoring::Service::Matter);
    const auto result = chip::DeviceLayer::PlatformMgr().ScheduleWork(
        [](intptr_t) {
            monitoring::beat(monitoring::Service::Matter, true);
            monitor_pending.store(false);
        },
        0);
    if (result != CHIP_NO_ERROR) monitor_pending.store(false);
}
bool owns_network() { return running && !wifi_provisioned; }
bool http_start_ready() {
    if (!running) return true;
    if (!initial_fabric_state_known.load()) return false;
    return commissioned.load() ? ble_memory_released.load() : wifi_provisioned;
}
bool repair_network(bool dhcp_only) {
    if (!running || fault) return false;
    if (network_repair_pending.exchange(true)) return true;
    const auto result = chip::DeviceLayer::PlatformMgr().ScheduleWork(
        [](intptr_t context) {
            const ota::ManagementGuard management(true);
            const bool                 ok = management && !ota::busy() &&
                            (context ? network::start_dhcp() : esp_wifi_disconnect() == ESP_OK);
            std::printf("MATTER_REPAIR action=%s accepted=%u\n", context ? "dhcp" : "reassociate",
                        static_cast<unsigned>(ok));
            network_repair_pending.store(false);
        },
        dhcp_only ? 1 : 0);
    if (result == CHIP_NO_ERROR) return true;
    network_repair_pending.store(false);
    return false;
}

bool take_credentials(setup::Credentials& output) {
    if (!running || fault || !credentials_dirty.load()) return false;
    wifi_ap_record_t    ap{};
    wifi_config_t       wifi{};
    auto*               netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip{};
    if (!netif || esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0 ||
        esp_wifi_sta_get_ap_info(&ap) != ESP_OK ||
        esp_wifi_get_config(WIFI_IF_STA, &wifi) != ESP_OK)
        return false;
    setup::Credentials next{};
    std::memcpy(next.ssid, wifi.sta.ssid, sizeof(wifi.sta.ssid));
    std::memcpy(next.password, wifi.sta.password, sizeof(wifi.sta.password));
    std::memset(&wifi, 0, sizeof(wifi));
    if (!setup::credentials_valid(next, false) ||
        std::memcmp(ap.ssid, next.ssid, sizeof(ap.ssid)) != 0)
        return false;
    output = next;
    std::memset(&next, 0, sizeof(next));
    return true;
}
void credentials_saved() {
    credentials_dirty.store(false);
    wifi_provisioned = true;
}
void poll(bool storage_ok) {
    if (!running || fault || !storage_ok) return;
    network_diagnostics();
    const auto now = now_ms();
    if (last_fabric_removed.exchange(false))
        std::printf("MATTER_EVENT last_fabric_removed; native_homekit_preserved\n");
    // Reconnects/reloads must reconstruct the current QR, even if the first line was missed.
    if (now >= next_code_report && !commissioned.load()) {
        next_code_report = now + 5000;
        if (!code_report_queued.exchange(true)) {
            const auto result = chip::DeviceLayer::PlatformMgr().ScheduleWork([](intptr_t) {
                print_codes(0);
                code_report_queued.store(false);
            });
            if (result != CHIP_NO_ERROR) {
                code_report_queued.store(false);
                record_fault("codes_schedule", result.AsInteger());
                return;
            }
        }
    }
    if (!monitoring::degraded() && commissioned.load() && now >= next_light_report) {
        next_light_report = now + 100;
        if (!light_report_queued.exchange(true)) {
            const auto result = chip::DeviceLayer::PlatformMgr().ScheduleWork([](intptr_t) {
                report_light(0);
                light_report_queued.store(false);
            });
            if (result != CHIP_NO_ERROR) {
                light_report_queued.store(false);
                record_fault("light_schedule", result.AsInteger());
                return;
            }
        }
    }
}
bool erase() {
    wifi_provisioned = false;
    if (running) {
        auto& platform = chip::DeviceLayer::PlatformMgr();
        if (!platform.TryLockChipStack()) return false;
        const bool removed = remove_fabrics();
        platform.UnlockChipStack();
        if (!removed) return false;
    }
    if (!running && nvs_flash_erase_partition("matter_nvs") != ESP_OK) return false;
    nvs_handle_t handle{};
    esp_err_t    result = nvs_open("sm_matter", NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = running ? nvs_set_u8(handle, "reset", 1) : nvs_erase_all(handle);
        if (result == ESP_OK) result = nvs_commit(handle);
        if (result == ESP_OK && running) {
            uint8_t readback{};
            result = nvs_get_u8(handle, "reset", &readback);
            if (result == ESP_OK && readback != 1) result = ESP_ERR_INVALID_STATE;
        }
        nvs_close(handle);
    }
    if (result != ESP_OK) return false;
    return true;
}
bool is_commissioned() { return commissioned.load(); }
// Owner/HTTP task only: reads the CHIP-task-maintained flag. Never queries CHIP here.
bool        is_commissioning_open() { return running && commissioning_window_open.load(); }
const char* state() {
    if (fault) return "error";
    if (commissioned.load()) return "active";
    if (!wifi_provisioned || is_commissioning_open()) return "commissioning";
    return "closed";
}
const char* error_reason() { return fault_reason.load(); }
uint32_t    error_code() { return fault_code.load(); }
bool        open_commissioning() {
    if (!running || fault.load()) return false;
    auto& platform = chip::DeviceLayer::PlatformMgr();
    if (!platform.TryLockChipStack()) return false;
    auto&      server = chip::Server::GetInstance();
    auto&      mgr    = server.GetCommissioningWindowManager();
    const bool opened =
        server.GetFabricTable().FabricCount() == 0 &&
        (mgr.IsCommissioningWindowOpen() ||
         mgr.OpenBasicCommissioningWindow(chip::System::Clock::Seconds32(900)) == CHIP_NO_ERROR);
    if (opened) update_pairing_codes();
    platform.UnlockChipStack();
    return opened;
}
bool unpair() {
    if (!running || fault.load()) return false;
    auto& platform = chip::DeviceLayer::PlatformMgr();
    if (!platform.TryLockChipStack()) return false;
    chip::Server::GetInstance().GetCommissioningWindowManager().CloseCommissioningWindow();
    const bool removed = remove_fabrics();
    commissioning_window_open.store(false);
    if (removed) commissioned.store(false);
    platform.UnlockChipStack();
    return removed;
}
// Any task. Reads the cache under the lock and never calls into CHIP: generating codes here
// raced with the CHIP task and used thread-unsafe SDK APIs from the HTTP handler.
bool get_pairing_codes(char* qr, size_t qr_cap, char* manual, size_t manual_cap) {
    if (!qr || !manual || qr_cap == 0 || manual_cap == 0) return false;
    if (!commissioning_window_open.load()) return false;
    char cached_copy_qr[sizeof(cached_qr)]{}, cached_copy_manual[sizeof(cached_manual)]{};
    while (pairing_lock.test_and_set(std::memory_order_acquire)) {}
    std::memcpy(cached_copy_qr, cached_qr, sizeof(cached_copy_qr));
    std::memcpy(cached_copy_manual, cached_manual, sizeof(cached_copy_manual));
    pairing_lock.clear(std::memory_order_release);
    if (!cached_copy_qr[0] || !cached_copy_manual[0]) return false;
    std::snprintf(qr, qr_cap, "%s", cached_copy_qr);
    std::snprintf(manual, manual_cap, "%s", cached_copy_manual);
    return true;
}
} // namespace supramatic::matter_setup
