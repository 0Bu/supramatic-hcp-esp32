// SPDX-License-Identifier: AGPL-3.0-only
// Test the Matter On/Off Light adapter against mocked SDK and HCP fixtures.
#include "logic/light_target.hpp"
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

using esp_err_t      = int;
constexpr int ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_NOT_FINISHED = -3;
using CHIP_ERROR                   = int;
constexpr CHIP_ERROR CHIP_NO_ERROR = 0;
#define CHIP_IM_GLOBAL_STATUS(status) (-2)
int esp_efuse_mac_get_default(uint8_t* mac) {
    const uint8_t id[] = {0x02, 0, 0, 0, 0, 1};
    std::memcpy(mac, id, sizeof(id));
    return ESP_OK;
}
namespace chip {
using EndpointId = uint16_t;
template <class T> struct Optional {};
namespace Access {
enum class AuthMode { kNone, kPase, kCase };
struct SubjectDescriptor {
    AuthMode authMode = AuthMode::kCase;
};
} // namespace Access
namespace Protocols::InteractionModel {
enum class Status { Success, Failure };
}
namespace TLV {
struct TLVReader {
    bool valid{true};
};
} // namespace TLV
namespace app {
struct AttributePathParams {
    uint16_t endpoint;
    uint32_t cluster, attribute;
    AttributePathParams(uint16_t ep, uint32_t cl, uint32_t attr)
        : endpoint(ep), cluster(cl), attribute(attr) {}
};
struct ConcreteCommandPath {
    uint16_t mEndpointId;
    uint32_t mClusterId, mCommandId;
};
struct CommandHandler {
    unsigned                            responses{};
    Protocols::InteractionModel::Status status{};
    void AddStatus(const ConcreteCommandPath&, Protocols::InteractionModel::Status value) {
        ++responses;
        status = value;
    }
};
namespace DataModel {
template <class T> CHIP_ERROR Decode(TLV::TLVReader& reader, T&) {
    return reader.valid ? CHIP_NO_ERROR : CHIP_IM_GLOBAL_STATUS(InvalidCommand);
}
} // namespace DataModel
struct ConcreteReadAttributePath {
    uint16_t mEndpointId;
    uint32_t mAttributeId;
};
struct AttributeValueEncoder {
    bool                             encoded{}, value{};
    Access::SubjectDescriptor        subject;
    const Access::SubjectDescriptor& GetSubjectDescriptor() const { return subject; }
    CHIP_ERROR                       Encode(bool v) {
        encoded = true;
        value   = v;
        return CHIP_NO_ERROR;
    }
};
class AttributeAccessInterface {
public:
    AttributeAccessInterface(Optional<EndpointId>, uint32_t) {}
    virtual ~AttributeAccessInterface()                                               = default;
    virtual CHIP_ERROR Read(const ConcreteReadAttributePath&, AttributeValueEncoder&) = 0;
};
class AttributeAccessInterfaceRegistry {
public:
    static AttributeAccessInterfaceRegistry& Instance() {
        static AttributeAccessInterfaceRegistry registry;
        return registry;
    }
    bool Register(AttributeAccessInterface* access) {
        registered = access;
        return true;
    }
    AttributeAccessInterface* registered{};
};
} // namespace app
} // namespace chip

uint64_t clock_time_ms = 1000;
uint64_t clock_sub_ms_us{};
uint64_t now_ms() { return clock_time_ms; }
int64_t  esp_timer_get_time() { return clock_time_ms * 1000 + clock_sub_ms_us; }

#define ESP_LOGE(tag, ...)                                                                         \
    do {                                                                                           \
    } while (false)
#define ESP_LOGW(tag, ...)                                                                         \
    do {                                                                                           \
    } while (false)

namespace chip::app::Clusters {
namespace OnOff {
constexpr uint32_t Id = 0x0006;
namespace Commands {
namespace Off {
constexpr uint32_t Id = 0;
struct DecodableType {};
} // namespace Off
namespace On {
constexpr uint32_t Id = 1;
struct DecodableType {};
} // namespace On
namespace Toggle {
constexpr uint32_t Id = 2;
struct DecodableType {};
} // namespace Toggle
} // namespace Commands
namespace Attributes::OnOff {
constexpr uint32_t Id = 0x0000;
}
} // namespace OnOff
namespace BridgedDeviceBasicInformation {
constexpr uint32_t Id = 0x0039;
namespace Attributes::Reachable {
constexpr uint32_t Id = 0x0011;
}
} // namespace BridgedDeviceBasicInformation
} // namespace chip::app::Clusters

struct esp_matter_attr_val_t {
    union {
        bool     b;
        uint32_t u32;
    } val;
};

inline esp_matter_attr_val_t esp_matter_bool(bool v) {
    esp_matter_attr_val_t val{};
    val.val.b = v;
    return val;
}

inline esp_matter_attr_val_t esp_matter_invalid(void*) {
    esp_matter_attr_val_t val{};
    val.val.u32 = 0;
    return val;
}

namespace esp_matter {
struct node_t {};
struct endpoint_t {
    uint16_t id = 1;
} ep, parent{2};
struct cluster_t {
} cl, reachable_cl;
struct attribute_t {
    bool state = false;
} attr, reachable_attr;

constexpr uint8_t     ENDPOINT_FLAG_NONE = 0, ENDPOINT_FLAG_BRIDGE = 2;
uint16_t              parent_id{};
bool                  bridged_added{};
std::vector<uint32_t> report_clusters;
bool                  report_ok         = true;
bool                  endpoint_ok       = true;
unsigned              endpoint_capacity = 3, endpoint_count = 1; // Root already exists.

namespace data_model::provider {
struct Provider {
    unsigned onoff_refreshes{};
    void     ReportAttributeChanged(const chip::app::AttributePathParams& path) {
        using namespace chip::app::Clusters::OnOff;
        assert(path.endpoint == ep.id && path.cluster == Id &&
                   path.attribute == Attributes::OnOff::Id);
        ++onoff_refreshes;
    }
};
Provider& get_instance() {
    static Provider instance;
    return instance;
}
} // namespace data_model::provider

constexpr uint16_t COMMAND_FLAG_ACCEPTED = 1, COMMAND_FLAG_CUSTOM = 2;
namespace command {
using callback_t = esp_err_t (*)(const chip::app::ConcreteCommandPath&, chip::TLV::TLVReader&,
                                 void*);
struct command_t {
    callback_t callback{};
} commands[3];
command_t* get(cluster_t* c, uint32_t id, uint16_t flags) {
    assert(c == &cl && id < 3 && flags == COMMAND_FLAG_ACCEPTED);
    return &commands[id];
}
uint16_t get_flags(command_t*) { return COMMAND_FLAG_ACCEPTED; }
void     set_user_callback(command_t* cmd, callback_t callback) { cmd->callback = callback; }
} // namespace command

namespace attribute {
enum callback_type_t { PRE_UPDATE, POST_UPDATE, READ };
void (*during_get_val)(){};

esp_err_t get_val(attribute_t* a, esp_matter_attr_val_t* val) {
    if (!a || !val) return ESP_FAIL;
    val->val.b = a->state;
    // The pinned SDK's local get_val goes through AAI with an empty subject.
    auto* access = chip::app::AttributeAccessInterfaceRegistry::Instance().registered;
    if (a == &attr && access) {
        chip::app::AttributeValueEncoder encoder;
        encoder.subject.authMode = chip::Access::AuthMode::kNone;
        if (access->Read({ep.id, chip::app::Clusters::OnOff::Attributes::OnOff::Id}, encoder) !=
            CHIP_NO_ERROR)
            return ESP_FAIL;
        if (encoder.encoded) val->val.b = encoder.value;
    }
    if (during_get_val) during_get_val();
    return ESP_OK;
}

esp_err_t (*pre_update)(callback_type_t, uint16_t, uint32_t, uint32_t, esp_matter_attr_val_t*,
                        void*){};
unsigned updates          = 0;
bool     last_updated_val = false;

esp_err_t update(uint16_t endpoint_id, uint32_t cluster_id, uint32_t attribute_id,
                 esp_matter_attr_val_t* val) {
    assert(endpoint_id == ep.id);
    assert(cluster_id == chip::app::Clusters::OnOff::Id);
    assert(attribute_id == chip::app::Clusters::OnOff::Attributes::OnOff::Id);
    if (pre_update &&
        pre_update(PRE_UPDATE, endpoint_id, cluster_id, attribute_id, val, nullptr) != ESP_OK)
        return ESP_FAIL;
    attr.state       = val->val.b;
    last_updated_val = val->val.b;
    ++updates;
    return ESP_OK;
}
esp_err_t report(uint16_t endpoint_id, uint32_t cluster_id, uint32_t attribute_id,
                 esp_matter_attr_val_t* val) {
    assert(endpoint_id == ep.id);
    if (!report_ok) return ESP_FAIL;
    report_clusters.push_back(cluster_id);
    if (cluster_id == chip::app::Clusters::BridgedDeviceBasicInformation::Id) {
        assert(attribute_id ==
               chip::app::Clusters::BridgedDeviceBasicInformation::Attributes::Reachable::Id);
        reachable_attr.state = val->val.b;
    } else {
        assert(cluster_id == chip::app::Clusters::OnOff::Id && attribute_id == 0);
        attr.state = last_updated_val = val->val.b;
        ++updates;
    }
    return ESP_OK;
}
} // namespace attribute

namespace endpoint {
namespace on_off_light {
struct config_t {
    struct {
        bool on_off;
    } on_off;
};
endpoint_t* create(node_t*, config_t*, uint8_t flags, void*) {
    assert(flags == ENDPOINT_FLAG_BRIDGE);
    if (!endpoint_ok || endpoint_count == endpoint_capacity) return nullptr;
    ++endpoint_count;
    return &ep;
}
} // namespace on_off_light
namespace bridged_node {
struct config_t {
    struct {
        bool reachable;
        char unique_id[33];
    } bridged_device_basic_information;
};
esp_err_t add(endpoint_t* e, config_t* c) {
    assert(e == &ep && !c->bridged_device_basic_information.reachable);
    assert(std::strcmp(c->bridged_device_basic_information.unique_id, "hcp-lamp-020000000001") ==
           0);
    bridged_added = true;
    return ESP_OK;
}
} // namespace bridged_node
namespace aggregator {
struct config_t {};
endpoint_t* create(node_t*, config_t*, uint8_t flags, void*) {
    assert(bridged_added && flags == ENDPOINT_FLAG_NONE);
    if (endpoint_count == endpoint_capacity) return nullptr;
    ++endpoint_count;
    return &parent;
}
} // namespace aggregator
esp_err_t set_parent_endpoint(endpoint_t* e, endpoint_t* p) {
    assert(e == &ep && p == &parent);
    parent_id = p->id;
    return ESP_OK;
}
uint16_t get_id(endpoint_t* e) { return e->id; }
} // namespace endpoint

namespace cluster {
cluster_t* get(endpoint_t* e, uint32_t id) {
    if (e == &ep && id == chip::app::Clusters::OnOff::Id) return &cl;
    if (e == &ep && id == chip::app::Clusters::BridgedDeviceBasicInformation::Id)
        return &reachable_cl;
    return nullptr;
}
} // namespace cluster

namespace attribute {
attribute_t* get(cluster_t* c, uint32_t id) {
    if (c == &cl && id == chip::app::Clusters::OnOff::Attributes::OnOff::Id) return &attr;
    if (c == &reachable_cl &&
        id == chip::app::Clusters::BridgedDeviceBasicInformation::Attributes::Reachable::Id)
        return &reachable_attr;
    return nullptr;
}
} // namespace attribute
} // namespace esp_matter

namespace supramatic::diagnostics {
char last[192]{};
int  print(const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int bytes = std::vsnprintf(last, sizeof(last), format, args);
    va_end(args);
    return bytes;
}
} // namespace supramatic::diagnostics

namespace supramatic::matter_setup {
std::atomic<bool> fault{};
bool              light_admit = true, dispatch_admit = true;
unsigned          light_submissions{}, owner_submissions{}, light_cancels{}, wire_pulses{};
GarageObservation observed;
GarageCommands    wire_commands;
LightTarget       light_control;
struct Submission {
    bool     on;
    uint64_t at_us, expires_us;
};
std::vector<Submission> submissions;
GarageObservation       read_hcp_observation() { return observed; }
LightControlStatus      read_light_control_status() { return light_control.status(); }
bool                    submit_light_command(bool on, uint64_t expires_us, uint64_t* revision) {
    const auto now = static_cast<uint64_t>(esp_timer_get_time());
    if (!light_admit || !bus_contact_fresh(observed, now) ||
        !observation_fresh(observed.garage.light_valid, observed.garage.last_light_us, now,
                                              bus_max_age_us))
        return false;
    if (!expires_us) expires_us = now + GarageCommands::light_lifetime_us;
    if (expires_us <= now || expires_us - now > GarageCommands::light_lifetime_us) return false;
    ++light_submissions;
    const auto id = light_control.request(on, now, expires_us, 0);
    if (revision) *revision = id;
    return true;
}
bool toggle_light_command(uint64_t* revision) {
    const auto control = light_control.status();
    return submit_light_command(!(control.pending ? control.target : observed.garage.light_on), 0,
                                revision);
}
void cancel_light_command() {
    ++light_cancels;
    light_control.cancel_pending();
}
#include "light_adapter.inc"
} // namespace supramatic::matter_setup

using namespace supramatic;
using namespace supramatic::matter_setup;
bool     physical_on{}, simulate_feedback = true;
uint64_t feedback_due_us{}, next_report_us{}, next_poll_us{};
unsigned callback_count{};
int counted_callback(esp_matter::attribute::callback_type_t type, uint16_t ep, uint32_t cluster,
                     uint32_t attr, esp_matter_attr_val_t* value, void* priv) {
    ++callback_count;
    return attribute_cb(type, ep, cluster, attr, value, priv);
}
void fresh_light() {
    observed.responder_ready = observed.garage.bus_seen = observed.garage.light_valid = true;
    observed.published_us = observed.garage.last_bus_us = observed.garage.last_light_us =
        esp_timer_get_time();
    observed.garage.light_on      = physical_on;
    observed.garage.state         = DoorState::Closed;
    observed.garage.state_valid   = true;
    observed.garage.last_state_us = esp_timer_get_time();
    wire_commands.observe(observed.garage, esp_timer_get_time());
}
void advance(unsigned milliseconds) {
    assert(milliseconds % 10 == 0);
    for (unsigned ms = 0; ms < milliseconds; ms += 10) {
        clock_time_ms += 10;
        const auto now = static_cast<uint64_t>(esp_timer_get_time());
        if (feedback_due_us && now >= feedback_due_us) {
            physical_on     = !physical_on;
            feedback_due_us = 0;
        }
        fresh_light();
        const auto action = light_control.poll(observed.garage, now, 0, true);
        if (action.kind == LightTarget::Kind::Cancel) {
            wire_commands.cancel_light();
            ++light_cancels;
        } else if (action.kind == LightTarget::Kind::Send) {
            ++owner_submissions;
            submissions.push_back({action.target, now, action.expires});
            const bool accepted =
                dispatch_admit &&
                wire_commands.submit(action.target ? DoorCommand::LightOn : DoorCommand::LightOff,
                                     observed.garage, now, action.expires);
            if (!accepted) light_control.rejected(action.revision);
        }
        if (now >= next_report_us) {
            report_light(0);
            next_report_us = now + 100000;
        }
        if (now >= next_poll_us) {
            const auto action = wire_commands.take(observed.garage, now);
            if (action.reg2) {
                assert(action.reg2 == 0x0800 && action.reg3 == 0x0200);
                ++wire_pulses;
                if (simulate_feedback) {
                    assert(!feedback_due_us);
                    feedback_due_us = now + 100000;
                }
            }
            next_poll_us = now + 70000;
        }
    }
}
void reset(bool on = false) {
    clock_time_ms += 10000;
    clock_sub_ms_us                       = 0;
    light_control                         = {};
    esp_matter::attribute::during_get_val = nullptr;
    wire_commands                         = {};
    observed                              = {};
    light_submissions = owner_submissions = light_cancels = wire_pulses = callback_count = 0;
    submissions.clear();
    light_admit = dispatch_admit = simulate_feedback = true;
    fault.store(false);
    physical_on = esp_matter::attr.state = on;
    feedback_due_us                      = 0;
    next_report_us                       = esp_timer_get_time() + 100000;
    next_poll_us                         = esp_timer_get_time() + 70000;
    fresh_light();
    light_reachable = esp_matter::reachable_attr.state = false;
    esp_matter::report_ok                              = true;
    report_light(0);
}
esp_err_t request(bool on) {
    auto value = esp_matter_bool(on);
    return esp_matter::attribute::update(light_endpoint_id, chip::app::Clusters::OnOff::Id,
                                         chip::app::Clusters::OnOff::Attributes::OnOff::Id, &value);
}
chip::Protocols::InteractionModel::Status invoke(uint32_t command, bool valid = true) {
    chip::app::ConcreteCommandPath path{light_endpoint_id, chip::app::Clusters::OnOff::Id, command};
    chip::TLV::TLVReader           reader{valid};
    chip::app::CommandHandler      handler;
    const auto                     callback = esp_matter::command::commands[command].callback;
    assert(callback);
    const auto result = callback(path, reader, &handler);
    // The pinned legacy dispatcher skips its default handler for a non-OK return.
    // Standard commands are not CUSTOM, so it adds no second status itself.
    assert(result != ESP_OK && handler.responses == 1);
    return handler.status;
}
bool protocol_light_value() {
    chip::app::AttributeValueEncoder           encoder;
    const chip::app::ConcreteReadAttributePath path{light_endpoint_id, 0};
    assert(light_read_access.Read(path, encoder) == CHIP_NO_ERROR && encoder.encoded);
    return encoder.value;
}
int main() {
    esp_matter::node_t node;
    esp_matter::endpoint_ok = false;
    assert(!create_light(&node));
    esp_matter::endpoint_ok       = true;
    esp_matter::endpoint_capacity = 2;
    assert(!create_light(&node)); // An undersized table must not publish a partial bridge.
    esp_matter::endpoint_capacity = 3;
    esp_matter::endpoint_count    = 1;
    assert(create_light(&node) && light_endpoint_id == 1 && esp_matter::parent_id == 2);
    assert(esp_matter::endpoint_count == 3); // No spare endpoint is needed by the product.
    assert(esp_matter::bridged_added);
    assert(chip::app::AttributeAccessInterfaceRegistry::Instance().registered ==
           &light_read_access);
    chip::app::AttributeValueEncoder           encoder;
    const chip::app::ConcreteReadAttributePath onoff{1, 0};
    assert(light_read_access.Read(onoff, encoder) != CHIP_NO_ERROR);
    esp_matter::attribute::pre_update = counted_callback;

    // Startup must first publish the real state from HCP, even if the SDK
    // cache was restored with another value and client reads still fail.
    reset(true);
    light_reachable = esp_matter::reachable_attr.state = false;
    esp_matter::attr.state                             = false;
    assert(light_read_access.Read(onoff, encoder) != CHIP_NO_ERROR);
    report_light(0);
    assert(light_reachable && esp_matter::attr.state && protocol_light_value());
    assert(!light_submissions);

    reset();
    assert(request(true) == ESP_OK && !owner_submissions);
    const auto first_revision = light_control.status().revision;
    const auto deadline       = esp_timer_get_time() + GarageCommands::light_lifetime_us;
    advance(100);
    assert(esp_matter::attr.state && !physical_on); // Do not undo accepted On during debounce.
    assert(request(true) == ESP_OK && light_control.status().revision == first_revision);
    advance(100);
    assert(owner_submissions == 1 && submissions[0].expires_us == static_cast<uint64_t>(deadline));
    advance(500);
    assert(wire_pulses == 1 && physical_on && esp_matter::attr.state &&
           !light_control.status().pending);

    for (unsigned count : {5U, 6U}) {
        reset();
        for (unsigned i = 0; i < count; ++i) {
            assert(request(i % 2 == 0) == ESP_OK);
            advance(30);
        }
        assert(!owner_submissions);
        advance(1000);
        const bool desired = count % 2 != 0;
        assert(physical_on == desired && esp_matter::attr.state == desired);
        assert(wire_pulses == static_cast<unsigned>(desired) && !light_control.status().pending);
    }

    // A UI request and a later Matter request share the same in-flight state.
    reset();
    assert(submit_light_command(true, 0, nullptr));
    advance(230);
    assert(wire_pulses == 1 && !physical_on);
    assert(request(false) == ESP_OK);
    const auto off_deadline = esp_timer_get_time() + GarageCommands::light_lifetime_us;
    advance(1000);
    assert(wire_pulses == 2 && !physical_on && !esp_matter::attr.state);
    assert(submissions.size() == 2 &&
           submissions[1].expires_us == static_cast<uint64_t>(off_deadline));

    // The opposite source order must work too, including supersession back to On.
    reset();
    assert(request(true) == ESP_OK);
    advance(230);
    assert(submit_light_command(false, 0, nullptr));
    advance(20);
    assert(request(true) == ESP_OK);
    advance(1000);
    assert(wire_pulses == 1 && physical_on && esp_matter::attr.state);

    reset();
    simulate_feedback = false;
    assert(request(true) == ESP_OK);
    for (unsigned i = 0; i < 5; ++i) {
        advance(500);
        assert(request(true) == ESP_OK);
    }
    advance(2000);
    assert(wire_pulses == 1 && !esp_matter::attr.state && !light_control.status().pending);
    advance(4000);
    assert(wire_pulses == 1 && owner_submissions == 1);

    reset();
    dispatch_admit = false;
    assert(request(true) == ESP_OK);
    advance(1000);
    assert(owner_submissions == 1 && wire_pulses == 0 && !esp_matter::attr.state);
    advance(3000);
    assert(owner_submissions == 1);

    reset();
    observed.garage.light_valid = false;
    assert(request(true) == ESP_FAIL && !light_submissions);
    fresh_light();
    observed.published_us = esp_timer_get_time() + 1;
    assert(request(true) == ESP_FAIL);

    // The policy can settle before the owner publishes its next observation.
    reset();
    assert(request(true) == ESP_OK);
    advance(700);
    assert(!light_control.status().pending);
    const auto confirmed_at       = light_control.status().feedback_us;
    observed.garage.light_on      = false;
    observed.garage.last_light_us = confirmed_at - 1;
    report_light(0);
    assert(esp_matter::attr.state); // Never report the old mailbox sample as final.

    // A UI producer interleaving with SDK lookup invalidates the idle report.
    reset();
    esp_matter::attr.state                = true;
    esp_matter::attribute::during_get_val = [] {
        assert(submit_light_command(true, 0, nullptr));
        esp_matter::attribute::during_get_val = nullptr;
    };
    report_light(0);
    assert(esp_matter::attr.state && light_control.status().pending);
    advance(700);
    assert(physical_on && esp_matter::attr.state && !light_control.status().pending);
    reset();
    observed.published_us = esp_timer_get_time() - bus_worker_max_age_us - 1;
    assert(request(true) == ESP_FAIL);
    fresh_light();
    assert(request(true) == ESP_OK);
    observed.garage.light_valid = false;
    const auto invalid_action = light_control.poll(observed.garage, esp_timer_get_time(), 0, true);
    assert(invalid_action.kind == LightTarget::Kind::Cancel);
    advance(1000);
    assert(owner_submissions == 0);

    reset();
    clock_sub_ms_us = 900;
    fresh_light();
    observed.published_us -= 100;
    observed.garage.last_bus_us -= 200;
    observed.garage.last_light_us -= 300;
    assert(request(true) == ESP_OK);
    advance(700);
    assert(physical_on && esp_matter::attr.state);
    const auto callbacks = callback_count, requests = light_submissions;
    fault.store(true);
    physical_on = false;
    fresh_light();
    report_light(0);
    assert(esp_matter::attr.state && !esp_matter::reachable_attr.state &&
           callback_count == callbacks && light_submissions == requests);
    assert(request(true) == ESP_FAIL);
    // An explicit Off must supersede a UI On even when the SDK cache is still Off.
    // The opposite order and Toggle must also enter the owner exactly once.
    using chip::Protocols::InteractionModel::Status;
    for (bool initial : {false, true}) {
        reset(initial);
        assert(submit_light_command(!initial, 0, nullptr));
        advance(230); // The old pulse is on the wire; its feedback has not arrived.
        assert(esp_matter::attr.state == initial && wire_pulses == 1);
        const auto before = light_submissions;
        assert(invoke(initial ? 1 : 0) == Status::Success);
        assert(light_submissions == before + 1 && protocol_light_value() == initial);
        advance(1000);
        assert(physical_on == initial && protocol_light_value() == initial && wire_pulses == 2);
    }
    reset();
    assert(invoke(1) == Status::Success && protocol_light_value());
    assert(invoke(2) == Status::Success && !protocol_light_value());
    assert(invoke(2) == Status::Success && protocol_light_value());
    advance(1000);
    assert(physical_on && wire_pulses == 1 && light_submissions == 3);
    const auto before_malformed = light_submissions;
    assert(invoke(0, false) == Status::Failure && light_submissions == before_malformed);
    observed.garage.light_valid = false;
    assert(invoke(0) == Status::Failure && light_submissions == before_malformed);

    // A failed availability report must not leave a readable stale OnOff cache.
    reset(true);
    esp_matter::report_ok    = false;
    observed.responder_ready = false;
    report_light(0);
    assert(esp_matter::reachable_attr.state && !light_reachable);
    assert(light_read_access.Read(onoff, encoder) != CHIP_NO_ERROR);
    assert(request(false) == ESP_FAIL);
    esp_matter::report_ok = true;
    report_light(0);
    assert(!esp_matter::reachable_attr.state && esp_matter::attr.state);
    const chip::app::ConcreteReadAttributePath cluster_revision{1, 0xfffd};
    assert(light_read_access.Read(cluster_revision, encoder) == CHIP_NO_ERROR);

    // An OnOff subscriber needs a new report on both availability transitions,
    // even when the lamp stays Off and the SDK's boolean never changes.
    reset();
    const auto before_refresh   = esp_matter::data_model::provider::get_instance().onoff_refreshes;
    observed.garage.light_valid = false;
    report_light(0);
    assert(light_read_access.Read(onoff, encoder) != CHIP_NO_ERROR);
    assert(esp_matter::data_model::provider::get_instance().onoff_refreshes == before_refresh + 1);
    fresh_light();
    report_light(0);
    assert(!protocol_light_value());
    report_light(0);
    assert(esp_matter::data_model::provider::get_instance().onoff_refreshes == before_refresh + 2);
    assert(!light_submissions);

    // Staleness changes availability, never synthesizes an Off feedback sample.
    reset(true);
    const auto before_unavailable = light_submissions;
    clock_time_ms += bus_max_age_us / 1000 + 1;
    assert(light_read_access.Read(onoff, encoder) != CHIP_NO_ERROR); // Before the reporting tick.
    report_light(0);
    assert(!esp_matter::reachable_attr.state && esp_matter::attr.state);
    assert(request(false) == ESP_FAIL && light_submissions == before_unavailable);
    fresh_light();
    observed.garage.light_valid = false;
    report_light(0);
    assert(light_read_access.Read(onoff, encoder) != CHIP_NO_ERROR);
    physical_on = false;
    fresh_light();
    esp_matter::report_clusters.clear();
    esp_matter::report_ok = false;
    report_light(0);
    assert(!light_reachable && light_read_access.Read(onoff, encoder) != CHIP_NO_ERROR);
    esp_matter::report_ok = true;
    report_light(0);
    assert(!esp_matter::attr.state && esp_matter::reachable_attr.state && light_reachable);
    assert(light_read_access.Read(onoff, encoder) == CHIP_NO_ERROR);
    assert(esp_matter::report_clusters.size() == 2 &&
           esp_matter::report_clusters[0] == chip::app::Clusters::OnOff::Id &&
           esp_matter::report_clusters[1] ==
               chip::app::Clusters::BridgedDeviceBasicInformation::Id);
    assert(light_submissions == before_unavailable);
    std::puts("Shared light: pending-state preservation, UI/Matter supersession, debounce, "
              "original expiry and feedback-only reports passed");
}
