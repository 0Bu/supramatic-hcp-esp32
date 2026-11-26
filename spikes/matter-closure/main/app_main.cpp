// Matter closure spike: one Closure endpoint tagged as a garage door. Commands are logged and
// simulated with a timer; nothing drives hardware. Skeleton follows esp-matter
// examples/generic_switch and all_device_types_app (release/v1.6).
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#include <cstdio>

#include <esp_matter.h>
#include <clusters/closure_control/integration.h>
#include <data_model_provider/esp_matter_data_model_provider.h>

#include <app/clusters/closure-control-server/ClosureControlCluster.h>
#include <app/clusters/closure-control-server/ClosureControlClusterDelegate.h>
#include <setup_payload/OnboardingCodesUtil.h>
#include <platform/CHIPDeviceLayer.h>

#ifndef SPIKE_WITH_WINDOW_COVERING
#define SPIKE_WITH_WINDOW_COVERING 0
#endif

using namespace esp_matter;
using namespace chip::app::Clusters;
using chip::Protocols::InteractionModel::Status;
using ClosureControl::CurrentPositionEnum;
using ClosureControl::TargetPositionEnum;

namespace {
const char*       TAG               = "closure_spike";
constexpr uint8_t kNamespaceClosure = 0x44; // Matter spec Namespace-Closure
constexpr uint8_t kTagGarageDoor    = 0x05;
const chip::app::DataModel::Provider::SemanticTag kGarageTags[] = {
    {.namespaceID = kNamespaceClosure, .tag = kTagGarageDoor},
};
uint16_t           closure_endpoint = 0;
TargetPositionEnum pending_target   = TargetPositionEnum::kMoveToFullyClosed;

ClosureControl::ClosureControlCluster* closure_cluster() {
    auto* server = esp_matter::data_model::provider::get_instance().registry().Get(
        chip::app::ConcreteClusterPath(closure_endpoint, ClosureControl::Id));
    return static_cast<ClosureControl::ClosureControlCluster*>(server);
}

CurrentPositionEnum reached(TargetPositionEnum target) {
    switch (target) {
    case TargetPositionEnum::kMoveToFullyClosed: return CurrentPositionEnum::kFullyClosed;
    case TargetPositionEnum::kMoveToFullyOpen: return CurrentPositionEnum::kFullyOpened;
    case TargetPositionEnum::kMoveToPedestrianPosition: return CurrentPositionEnum::kOpenedForPedestrian;
    case TargetPositionEnum::kMoveToVentilationPosition: return CurrentPositionEnum::kOpenedForVentilation;
    default: return CurrentPositionEnum::kPartiallyOpened;
    }
}

// Runs on the Matter thread (scheduled work, timer or command handler).
void report_position(CurrentPositionEnum position) {
    auto* cluster = closure_cluster();
    if (cluster == nullptr) {
        ESP_LOGE(TAG, "closure cluster is not registered");
        return;
    }
    ClosureControl::GenericOverallCurrentState state;
    state.position    = chip::MakeOptional(chip::app::DataModel::MakeNullable(position));
    state.secureState = chip::app::DataModel::MakeNullable(position == CurrentPositionEnum::kFullyClosed);
    const CHIP_ERROR overall = cluster->SetOverallCurrentState(chip::app::DataModel::MakeNullable(state));
    const CHIP_ERROR main    = cluster->SetMainState(ClosureControl::MainStateEnum::kStopped);
    std::printf("SPIKE_STATE position=%u main=stopped overall_err=%" CHIP_ERROR_FORMAT
                " main_err=%" CHIP_ERROR_FORMAT "\n",
                static_cast<unsigned>(position), overall.Format(), main.Format());
}

void finish_move(chip::System::Layer*, void*) { report_position(reached(pending_target)); }

class SpikeClosureDelegate final : public ClosureControl::ClosureControlClusterDelegate {
public:
    Status HandleStopCommand() override {
        std::printf("SPIKE_COMMAND stop\n");
        chip::DeviceLayer::SystemLayer().CancelTimer(finish_move, nullptr);
        report_position(CurrentPositionEnum::kPartiallyOpened);
        return Status::Success;
    }
    Status HandleMoveToCommand(const chip::Optional<TargetPositionEnum>& position,
                               const chip::Optional<bool>& latch,
                               const chip::Optional<Globals::ThreeLevelAutoEnum>& speed) override {
        std::printf("SPIKE_COMMAND move_to position=%d latch=%d speed=%d\n",
                    position.HasValue() ? static_cast<int>(position.Value()) : -1,
                    latch.HasValue() ? static_cast<int>(latch.Value()) : -1,
                    speed.HasValue() ? static_cast<int>(speed.Value()) : -1);
        if (position.HasValue()) {
            pending_target = position.Value();
            chip::DeviceLayer::SystemLayer().StartTimer(chip::System::Clock::Seconds32(3), finish_move,
                                                        nullptr);
        }
        return Status::Success;
    }
    Status HandleCalibrateCommand() override { return Status::UnsupportedCommand; }
    bool   IsReadyToMove() override { return true; }
    chip::ElapsedS GetCalibrationCountdownTime() override { return 0; }
    chip::ElapsedS GetMovingCountdownTime() override { return 3; }
    chip::ElapsedS GetWaitingForMotionCountdownTime() override { return 0; }
};
SpikeClosureDelegate closure_delegate;

void app_event_cb(const ChipDeviceEvent* event, intptr_t) {
    namespace DeviceEventType = chip::DeviceLayer::DeviceEventType;
    switch (event->Type) {
    case DeviceEventType::kCommissioningSessionStarted: std::printf("SPIKE_EVENT commissioning_started\n"); break;
    case DeviceEventType::kCommissioningComplete: std::printf("SPIKE_EVENT commissioning_complete\n"); break;
    case DeviceEventType::kFailSafeTimerExpired: std::printf("SPIKE_EVENT failsafe_expired\n"); break;
    case DeviceEventType::kCommissioningWindowOpened: std::printf("SPIKE_EVENT window_opened\n"); break;
    case DeviceEventType::kCommissioningWindowClosed: std::printf("SPIKE_EVENT window_closed\n"); break;
    case DeviceEventType::kInterfaceIpAddressChanged: std::printf("SPIKE_EVENT ip_changed\n"); break;
    case DeviceEventType::kFabricRemoved: std::printf("SPIKE_EVENT fabric_removed\n"); break;
    default: break;
    }
}

esp_err_t identification_cb(identification::callback_type_t type, uint16_t endpoint, uint8_t effect,
                            uint8_t variant, void*) {
    std::printf("SPIKE_IDENTIFY endpoint=%u type=%u effect=%u variant=%u\n", endpoint, type, effect, variant);
    return ESP_OK;
}

esp_err_t attribute_update_cb(attribute::callback_type_t, uint16_t, uint32_t, uint32_t, esp_matter_attr_val_t*,
                              void*) {
    return ESP_OK;
}

void health_task(void*) {
    for (;;) {
        std::printf("SPIKE_HEALTH uptime_ms=%llu heap=%u min=%u largest=%u\n",
                    static_cast<unsigned long long>(esp_timer_get_time() / 1000),
                    static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                    static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                    static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}
} // namespace

extern "C" void app_main() {
    ESP_ERROR_CHECK(nvs_flash_init());

    node::config_t node_config;
    node_t*        node = node::create(&node_config, attribute_update_cb, identification_cb);
    if (node == nullptr) {
        ESP_LOGE(TAG, "node creation failed");
        return;
    }

    endpoint::closure::config_t closure_config;
    closure_config.closure_control.delegate      = &closure_delegate;
    closure_config.closure_control.feature_flags = cluster::closure_control::feature::positioning::get_id();
    endpoint_t* closure = endpoint::closure::create(node, &closure_config, ENDPOINT_FLAG_NONE, nullptr);
    if (closure == nullptr) {
        ESP_LOGE(TAG, "closure endpoint creation failed");
        return;
    }
    closure_endpoint = endpoint::get_id(closure);
    // esp-matter v1.6 does not forward config.delegate to the code-driven cluster.
    ClosureControl::MatterClosureControlSetDelegate(closure_endpoint, closure_delegate);
    cluster::descriptor::feature::tag_list::add(cluster::get(closure, Descriptor::Id));

#if SPIKE_WITH_WINDOW_COVERING
    endpoint::window_covering_device::config_t covering_config;
    endpoint::window_covering_device::create(node, &covering_config, ENDPOINT_FLAG_NONE, nullptr);
#endif

    if (esp_matter::start(app_event_cb) != ESP_OK) {
        ESP_LOGE(TAG, "Matter start failed");
        return;
    }
    endpoint::set_semantic_tags(closure, kGarageTags, sizeof(kGarageTags) / sizeof(kGarageTags[0]));

    const CHIP_ERROR scheduled = chip::DeviceLayer::PlatformMgr().ScheduleWork([](intptr_t) {
        report_position(CurrentPositionEnum::kFullyClosed);
        PrintOnboardingCodes(chip::RendezvousInformationFlags(chip::RendezvousInformationFlag::kBLE));
    });
    if (scheduled != CHIP_NO_ERROR) ESP_LOGE(TAG, "initial state was not scheduled");
    std::printf("SPIKE_READY closure_endpoint=%u window_covering=%d\n", closure_endpoint,
                SPIKE_WITH_WINDOW_COVERING);
    xTaskCreate(health_task, "spike_health", 3072, nullptr, 1, nullptr);
}
