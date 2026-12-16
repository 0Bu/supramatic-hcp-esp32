// SPDX-License-Identifier: MIT
// Exercise the production ClosureControl / ClosureDimension delegates and reporters against a
// bounded CHIP cluster fixture that mirrors the pinned SDK's post-delegate attribute writes.
#include "logic/garage_commands.hpp"
#include "logic/matter_closure_mapping.hpp"
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

using CHIP_ERROR                   = int;
constexpr CHIP_ERROR CHIP_NO_ERROR = 0;

namespace chip {
using ElapsedS      = uint32_t;
using Percent100ths = uint16_t;

template <typename T> class Optional {
public:
    Optional() = default;
    explicit Optional(const T& v) : has_(true), value_(v) {}
    bool     HasValue() const { return has_; }
    const T& Value() const { return value_; }
    T&       Value() { return value_; }
    void     SetValue(const T& v) {
        has_   = true;
        value_ = v;
    }
    bool operator==(const Optional& other) const {
        return has_ == other.has_ && (!has_ || value_ == other.value_);
    }

private:
    bool has_{};
    T    value_{};
};

template <typename T> Optional<T> MakeOptional(const T& v) { return Optional<T>(v); }

namespace Protocols::InteractionModel {
enum class Status : uint8_t {
    Success,
    Failure,
    InvalidCommand,
    ConstraintError,
    InvalidInState,
    UnsupportedCommand,
};
} // namespace Protocols::InteractionModel

namespace app {
namespace DataModel {
template <typename T> class Nullable {
public:
    Nullable() = default;
    explicit Nullable(const T& v) : null_(false), value_(v) {}
    bool     IsNull() const { return null_; }
    const T& Value() const { return value_; }
    void     SetNull() {
        null_  = true;
        value_ = {};
    }
    void SetNonNull(const T& v) {
        null_  = false;
        value_ = v;
    }
    bool operator==(const Nullable& other) const {
        return null_ == other.null_ && (null_ || value_ == other.value_);
    }

private:
    bool null_{true};
    T    value_{};
};

template <typename T> Nullable<T> MakeNullable(const T& v) { return Nullable<T>(v); }
} // namespace DataModel

namespace Clusters {
namespace Globals {
enum class ThreeLevelAutoEnum : uint8_t { kAuto = 0 };
} // namespace Globals

namespace ClosureControl {
enum class MainStateEnum : uint8_t {
    kStopped          = 0,
    kMoving           = 1,
    kWaitingForMotion = 2,
    kError            = 3,
};
enum class CurrentPositionEnum : uint8_t {
    kFullyClosed     = 0,
    kFullyOpened     = 1,
    kPartiallyOpened = 2,
};
enum class TargetPositionEnum : uint8_t {
    kMoveToFullyClosed = 0,
    kMoveToFullyOpen   = 1,
};
struct GenericOverallCurrentState {
    Optional<DataModel::Nullable<CurrentPositionEnum>> position;
    DataModel::Nullable<bool>                          secureState;
};
struct GenericOverallTargetState {
    Optional<DataModel::Nullable<TargetPositionEnum>> position;
};

class ClosureControlClusterDelegate {
public:
    virtual ~ClosureControlClusterDelegate()                        = default;
    virtual Protocols::InteractionModel::Status HandleStopCommand() = 0;
    virtual Protocols::InteractionModel::Status
    HandleMoveToCommand(const Optional<TargetPositionEnum>& position, const Optional<bool>& latch,
                        const Optional<Globals::ThreeLevelAutoEnum>& speed)        = 0;
    virtual Protocols::InteractionModel::Status HandleCalibrateCommand()           = 0;
    virtual bool                                IsReadyToMove()                    = 0;
    virtual ElapsedS                            GetCalibrationCountdownTime()      = 0;
    virtual ElapsedS                            GetMovingCountdownTime()           = 0;
    virtual ElapsedS                            GetWaitingForMotionCountdownTime() = 0;
};

class ClosureControlCluster {
public:
    DataModel::Nullable<GenericOverallCurrentState> overall_current;
    DataModel::Nullable<GenericOverallTargetState>  overall_target;
    MainStateEnum                                   main_state{MainStateEnum::kStopped};
    unsigned                                        main_state_writes{};
    unsigned                                        target_writes{};

    CHIP_ERROR SetOverallCurrentState(const DataModel::Nullable<GenericOverallCurrentState>& v) {
        overall_current = v;
        return CHIP_NO_ERROR;
    }
    CHIP_ERROR SetOverallTargetState(const DataModel::Nullable<GenericOverallTargetState>& v) {
        overall_target = v;
        ++target_writes;
        return CHIP_NO_ERROR;
    }
    CHIP_ERROR SetMainState(MainStateEnum v) {
        main_state = v;
        ++main_state_writes;
        return CHIP_NO_ERROR;
    }

    // Mirrors connectedhomeip ClosureControlCluster::HandleMoveTo (lines 609-625).
    Protocols::InteractionModel::Status
    HandleMoveTo(ClosureControlClusterDelegate&      delegate,
                 const Optional<TargetPositionEnum>& position, const Optional<bool>& latch,
                 const Optional<Globals::ThreeLevelAutoEnum>& speed) {
        const auto status = delegate.HandleMoveToCommand(position, latch, speed);
        if (status != Protocols::InteractionModel::Status::Success) return status;
        (void)SetMainState(delegate.IsReadyToMove() ? MainStateEnum::kMoving
                                                    : MainStateEnum::kWaitingForMotion);
        DataModel::Nullable<GenericOverallTargetState> target;
        if (position.HasValue()) {
            GenericOverallTargetState val{};
            val.position = MakeOptional(DataModel::MakeNullable(position.Value()));
            target.SetNonNull(val);
        }
        (void)SetOverallTargetState(target);
        return Protocols::InteractionModel::Status::Success;
    }

    // Mirrors connectedhomeip ClosureControlCluster::HandleStop (lines 517-538):
    // when Moving/WaitingForMotion, invokes delegate and immediately sets MainState=kStopped.
    Protocols::InteractionModel::Status HandleStop(ClosureControlClusterDelegate& delegate) {
        if (main_state == MainStateEnum::kMoving ||
            main_state == MainStateEnum::kWaitingForMotion) {
            const auto status = delegate.HandleStopCommand();
            if (status != Protocols::InteractionModel::Status::Success) return status;
            (void)SetMainState(MainStateEnum::kStopped);
        }
        return Protocols::InteractionModel::Status::Success;
    }
};
} // namespace ClosureControl

namespace ClosureDimension {
enum class StepDirectionEnum : uint8_t {
    kDecrease = 0,
    kIncrease = 1,
};
struct GenericDimensionStateStruct {
    Optional<DataModel::Nullable<Percent100ths>> position;
    GenericDimensionStateStruct() = default;
    explicit GenericDimensionStateStruct(Optional<DataModel::Nullable<Percent100ths>> pos)
        : position(pos) {}
};

class ClosureDimensionClusterDelegate {
public:
    virtual ~ClosureDimensionClusterDelegate() = default;
    virtual Protocols::InteractionModel::Status
    HandleSetTarget(const Optional<Percent100ths>& position, const Optional<bool>& latch,
                    const Optional<Globals::ThreeLevelAutoEnum>& speed) = 0;
    virtual Protocols::InteractionModel::Status
    HandleStep(const StepDirectionEnum& direction, const uint16_t& numberOfSteps,
               const Optional<Globals::ThreeLevelAutoEnum>& speed) = 0;
};

class ClosureDimensionCluster {
public:
    DataModel::Nullable<GenericDimensionStateStruct> current_state;
    DataModel::Nullable<GenericDimensionStateStruct> target_state;
    uint16_t step_value{supramatic::matter_closure::dimension_step_value_100ths};
    unsigned target_writes{};

    uint16_t   GetStepValue() const { return step_value; }
    CHIP_ERROR SetCurrentState(const DataModel::Nullable<GenericDimensionStateStruct>& v) {
        current_state = v;
        return CHIP_NO_ERROR;
    }
    CHIP_ERROR SetTargetState(const DataModel::Nullable<GenericDimensionStateStruct>& v) {
        target_state = v;
        ++target_writes;
        return CHIP_NO_ERROR;
    }

    // Mirrors connectedhomeip ClosureDimensionCluster::HandleSetTarget (lines 528-532).
    Protocols::InteractionModel::Status
    HandleSetTarget(ClosureDimensionClusterDelegate& delegate,
                    const Optional<Percent100ths>& position, const Optional<bool>& latch,
                    const Optional<Globals::ThreeLevelAutoEnum>& speed) {
        const auto status = delegate.HandleSetTarget(position, latch, speed);
        if (status != Protocols::InteractionModel::Status::Success) return status;
        DataModel::Nullable<GenericDimensionStateStruct> next;
        if (position.HasValue()) {
            next.SetNonNull(GenericDimensionStateStruct(
                MakeOptional(DataModel::MakeNullable(position.Value()))));
        }
        (void)SetTargetState(next);
        return Protocols::InteractionModel::Status::Success;
    }

    // Mirrors connectedhomeip ClosureDimensionCluster::HandleStepCommand (lines 629-634).
    Protocols::InteractionModel::Status
    HandleStep(ClosureDimensionClusterDelegate& delegate, StepDirectionEnum direction,
               uint16_t numberOfSteps, const Optional<Globals::ThreeLevelAutoEnum>& speed) {
        const auto status = delegate.HandleStep(direction, numberOfSteps, speed);
        if (status != Protocols::InteractionModel::Status::Success) return status;
        const uint32_t cur = current_state.IsNull() || !current_state.Value().position.HasValue() ||
                                     current_state.Value().position.Value().IsNull()
                                 ? 0U
                                 : current_state.Value().position.Value().Value();
        const uint32_t delta = static_cast<uint32_t>(numberOfSteps) * step_value;
        const uint16_t next_pos =
            direction == StepDirectionEnum::kIncrease
                ? static_cast<uint16_t>(cur + delta > 10000U ? 10000U : cur + delta)
                : static_cast<uint16_t>(cur > delta ? cur - delta : 0U);
        DataModel::Nullable<GenericDimensionStateStruct> next;
        next.SetNonNull(
            GenericDimensionStateStruct(MakeOptional(DataModel::MakeNullable(next_pos))));
        (void)SetTargetState(next);
        return Protocols::InteractionModel::Status::Success;
    }
};
} // namespace ClosureDimension
} // namespace Clusters
} // namespace app
} // namespace chip

namespace esp_matter {
struct endpoint_t {};
} // namespace esp_matter

namespace {
int64_t                                                        clock_us = 10'000'000;
supramatic::GarageObservation                                  current_obs{};
bool                                                           ota_is_busy{};
bool                                                           accept_commands = true;
uint32_t                                                       next_revision{};
unsigned                                                       submitted_stops{};
unsigned                                                       submitted_targets{};
unsigned                                                       submitted_positions{};
uint8_t                                                        last_position_target{};
chip::app::Clusters::ClosureControl::ClosureControlCluster     fake_closure_cluster;
chip::app::Clusters::ClosureDimension::ClosureDimensionCluster fake_dimension_cluster;
esp_matter::endpoint_t                                         fake_closure_ep, fake_panel_ep;
} // namespace

int64_t esp_timer_get_time() { return clock_us; }

namespace supramatic {
namespace diagnostics {
void print(const char*, ...) {}
} // namespace diagnostics
namespace ota {
bool busy() { return ota_is_busy; }
} // namespace ota

GarageObservation read_hcp_observation() { return current_obs; }
bool              submit_door_command(DoorCommand command, uint32_t* rev) {
    if (!accept_commands) return false;
    if (command == DoorCommand::Stop) ++submitted_stops;
    if (rev) *rev = ++next_revision;
    return true;
}
bool submit_door_target(bool, uint32_t* rev) {
    if (!accept_commands) return false;
    ++submitted_targets;
    if (rev) *rev = ++next_revision;
    return true;
}
bool submit_door_position(uint8_t target_200, uint32_t* rev) {
    if (!accept_commands) return false;
    ++submitted_positions;
    last_position_target = target_200;
    if (rev) *rev = ++next_revision;
    return true;
}

namespace matter_setup {
std::atomic<bool>              fault{};
uint16_t                       closure_endpoint_id       = 2;
esp_matter::endpoint_t*        closure_endpoint          = &fake_closure_ep;
uint16_t                       closure_panel_endpoint_id = 3;
esp_matter::endpoint_t*        closure_panel_endpoint    = &fake_panel_ep;
matter_closure::ClosureState   last_closure_state{};
matter_closure::DimensionState last_dimension_state{};
bool                           closure_state_published{};
bool                           dimension_state_published{};

chip::app::Clusters::ClosureControl::ClosureControlCluster* closure_cluster() {
    return &fake_closure_cluster;
}
chip::app::Clusters::ClosureDimension::ClosureDimensionCluster* closure_dimension_cluster() {
    return &fake_dimension_cluster;
}

#include "closure_reconcile.inc"
} // namespace matter_setup
} // namespace supramatic

namespace {
void set_obs(supramatic::DoorState state, uint8_t pos_200) {
    current_obs                             = {};
    current_obs.responder_ready             = true;
    current_obs.published_us                = static_cast<uint64_t>(clock_us);
    current_obs.garage.bus_seen             = true;
    current_obs.garage.state_valid          = true;
    current_obs.garage.state                = state;
    current_obs.garage.position_valid       = true;
    current_obs.garage.position_200         = pos_200;
    current_obs.garage.actuator_error_valid = true;
    current_obs.garage.last_bus_us          = current_obs.garage.last_state_us =
        current_obs.garage.last_position_us = current_obs.garage.last_error_us =
            static_cast<uint64_t>(clock_us);
}
} // namespace

int main() {
    using namespace supramatic;
    using namespace supramatic::matter_setup;
    using namespace chip::app::Clusters::ClosureControl;
    using namespace chip::app::Clusters::ClosureDimension;
    using chip::Protocols::InteractionModel::Status;

    // 1. Already-open door: MoveTo(FullyOpen) accepted and settled in one HCP iteration
    // (door_control.pending remains false). CHIP sets MainState=kMoving and
    // OverallTargetState=Open. The next report_closure pass MUST reconcile both back to kStopped /
    // Null despite identical HCP-derived state.
    set_obs(DoorState::Open, 200);
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kStopped);
    assert(fake_closure_cluster.overall_target.IsNull());
    assert(fake_dimension_cluster.target_state.IsNull());

    const auto status_open = fake_closure_cluster.HandleMoveTo(
        closure_delegate, chip::MakeOptional(TargetPositionEnum::kMoveToFullyOpen), {}, {});
    assert(status_open == Status::Success);
    assert(fake_closure_cluster.main_state == MainStateEnum::kMoving);
    assert(!fake_closure_cluster.overall_target.IsNull());

    // HCP settled immediately so observation is unchanged; report_closure must still reconcile.
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kStopped);
    assert(fake_closure_cluster.overall_target.IsNull());
    assert(fake_dimension_cluster.target_state.IsNull());

    // 2. Already-closed door: MoveTo(FullyClosed) no-op reconciles identically.
    set_obs(DoorState::Closed, 0);
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kStopped);
    assert(fake_closure_cluster.HandleMoveTo(
               closure_delegate, chip::MakeOptional(TargetPositionEnum::kMoveToFullyClosed), {},
               {}) == Status::Success);
    assert(fake_closure_cluster.main_state == MainStateEnum::kMoving);
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kStopped);
    assert(fake_closure_cluster.overall_target.IsNull());

    // 3. Intermediate position already at 50% (pos_200=100 -> 5000 hundredths):
    // SetTarget(5000) and SetTarget(5100) (within deadband) accepted by HCP and settled
    // immediately. CHIP writes TargetState; report_closure must clear it back to Null.
    set_obs(DoorState::Stopped, 100);
    report_closure(0);
    assert(fake_dimension_cluster.target_state.IsNull());
    assert(fake_dimension_cluster.current_state.Value().position.Value().Value() == 5000);
    for (uint16_t target_100ths : {uint16_t{5000}, uint16_t{5100}}) {
        assert(fake_dimension_cluster.HandleSetTarget(closure_dimension_delegate,
                                                      chip::MakeOptional(target_100ths), {},
                                                      {}) == Status::Success);
        assert(!fake_dimension_cluster.target_state.IsNull());
        assert(fake_dimension_cluster.target_state.Value().position.Value().Value() ==
               target_100ths);
        report_closure(0);
        assert(fake_dimension_cluster.target_state.IsNull());
    }

    // 4. Step clamped to current endpoint (0% -> kDecrease): CHIP writes TargetState=0;
    // report_closure reconciles TargetState back to Null.
    set_obs(DoorState::Open, 200);
    report_closure(0);
    assert(fake_dimension_cluster.HandleStep(
               closure_dimension_delegate, StepDirectionEnum::kDecrease, 1, {}) == Status::Success);
    assert(!fake_dimension_cluster.target_state.IsNull());
    report_closure(0);
    assert(fake_dimension_cluster.target_state.IsNull());

    // 5. Stop command while Moving: CHIP immediately writes MainState=kStopped after delegate
    // returns Success, even while HCP still reports Opening. report_closure must reconcile
    // MainState back to kMoving until HCP actually stops, then clear Target and report kStopped.
    set_obs(DoorState::Opening, 100);
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kMoving);
    assert(!fake_closure_cluster.overall_target.IsNull());
    assert(fake_closure_cluster.HandleStop(closure_delegate) == Status::Success);
    assert(fake_closure_cluster.main_state == MainStateEnum::kStopped);
    // HCP observation is still Opening (unchanged from cache): report_closure reconciles kMoving.
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kMoving);
    // Once HCP reports Stopped, report_closure transitions to kStopped and clears target.
    set_obs(DoorState::Stopped, 110);
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kStopped);
    assert(fake_closure_cluster.overall_target.IsNull());

    // 6. Rejected commands do not force spurious rewrites when observation is unchanged.
    set_obs(DoorState::Open, 200);
    report_closure(0);
    const auto main_writes_before = fake_closure_cluster.main_state_writes;
    const auto dim_writes_before  = fake_dimension_cluster.target_writes;
    accept_commands               = false;
    assert(fake_closure_cluster.HandleMoveTo(
               closure_delegate, chip::MakeOptional(TargetPositionEnum::kMoveToFullyOpen), {},
               {}) == Status::InvalidInState);
    assert(fake_dimension_cluster.HandleSetTarget(closure_dimension_delegate,
                                                  chip::MakeOptional(uint16_t{5000}), {},
                                                  {}) == Status::InvalidInState);
    report_closure(0);
    assert(fake_closure_cluster.main_state_writes == main_writes_before);
    assert(fake_dimension_cluster.target_writes == dim_writes_before);

    // 7. Drive-initiated fault return (actuator_error=true while Opening/Closing): report_closure
    // publishes MainState::kMoving so CHIP's HandleStop invokes HandleStopCommand and submits a
    // real Stop command instead of silently succeeding with 0 queued commands, while MoveTo /
    // SetTarget / Step are rejected with InvalidInState so a safety reversal cannot be overridden.
    // Once stopped with the error bit still set, MainState transitions to kError.
    accept_commands = true;
    set_obs(DoorState::Closing, 120);
    current_obs.garage.actuator_error = true;
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kMoving);
    const auto targets_before   = submitted_targets;
    const auto positions_before = submitted_positions;
    assert(fake_closure_cluster.HandleMoveTo(
               closure_delegate, chip::MakeOptional(TargetPositionEnum::kMoveToFullyClosed), {},
               {}) == Status::InvalidInState);
    assert(fake_closure_cluster.HandleMoveTo(
               closure_delegate, chip::MakeOptional(TargetPositionEnum::kMoveToFullyOpen), {},
               {}) == Status::InvalidInState);
    assert(fake_dimension_cluster.HandleSetTarget(closure_dimension_delegate,
                                                  chip::MakeOptional(uint16_t{10000}), {},
                                                  {}) == Status::InvalidInState);
    assert(fake_dimension_cluster.HandleStep(closure_dimension_delegate,
                                             StepDirectionEnum::kIncrease, 1,
                                             {}) == Status::InvalidInState);
    assert(submitted_targets == targets_before && submitted_positions == positions_before);
    const auto stops_before = submitted_stops;
    assert(fake_closure_cluster.HandleStop(closure_delegate) == Status::Success);
    assert(submitted_stops == stops_before + 1);
    // Still moving until drive acknowledges stop -> reconciles back to kMoving.
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kMoving);
    // Once drive reports Stopped with fault still set -> reports kError.
    set_obs(DoorState::Stopped, 108);
    current_obs.garage.actuator_error = true;
    report_closure(0);
    assert(fake_closure_cluster.main_state == MainStateEnum::kError);

    // 8. Single advertised Step(1) from 50% (pos_200=100) targets 90 (Increase) or 110 (Decrease),
    // outside DoorTarget's +/-6 deadband.
    set_obs(DoorState::Stopped, 100);
    report_closure(0);
    assert(fake_dimension_cluster.HandleStep(
               closure_dimension_delegate, StepDirectionEnum::kIncrease, 1, {}) == Status::Success);
    assert(last_position_target == 90);
    assert(fake_dimension_cluster.HandleStep(
               closure_dimension_delegate, StepDirectionEnum::kDecrease, 1, {}) == Status::Success);
    assert(last_position_target == 110);

    // 9. WorkerStale grace holds ClosureControl and ClosureDimension across 500..1000 ms while
    // physical feedback remains <= 2 s and responder_ready is true.
    set_obs(DoorState::Closed, 0);
    report_closure(0);
    assert(!fake_closure_cluster.overall_current.IsNull() &&
           !fake_dimension_cluster.current_state.IsNull() && closure_delegate.IsReadyToMove());

    const int64_t grace_start_us = clock_us;
    clock_us = grace_start_us + static_cast<int64_t>(bus_worker_max_age_us + 200'000);
    report_closure(0);
    assert(!fake_closure_cluster.overall_current.IsNull() &&
           !fake_dimension_cluster.current_state.IsNull());

    clock_us =
        grace_start_us + static_cast<int64_t>(bus_worker_max_age_us + consumer_worker_grace_us);
    report_closure(0);
    assert(!fake_closure_cluster.overall_current.IsNull() &&
           !fake_dimension_cluster.current_state.IsNull());

    clock_us += 100'000;
    set_obs(DoorState::Closed, 0);
    report_closure(0);
    assert(!fake_closure_cluster.overall_current.IsNull() &&
           !fake_dimension_cluster.current_state.IsNull());

    // Past 1000 ms WorkerStale ceiling, both endpoints drop to null/unavailable.
    clock_us += static_cast<int64_t>(bus_worker_max_age_us + consumer_worker_grace_us + 1);
    report_closure(0);
    assert(fake_closure_cluster.overall_current.IsNull() &&
           fake_dimension_cluster.current_state.IsNull());

    // !responder_ready cancels WorkerStale grace immediately.
    clock_us += 200'000;
    set_obs(DoorState::Closed, 0);
    report_closure(0);
    assert(!fake_closure_cluster.overall_current.IsNull() &&
           !fake_dimension_cluster.current_state.IsNull());
    clock_us += static_cast<int64_t>(bus_worker_max_age_us + 1);
    current_obs.responder_ready = false;
    report_closure(0);
    assert(fake_closure_cluster.overall_current.IsNull() &&
           fake_dimension_cluster.current_state.IsNull());

    // Physical position/state feedback > bus_max_age_us (2 s) cancels WorkerStale grace.
    clock_us += 200'000;
    set_obs(DoorState::Stopped, 100);
    current_obs.garage.last_state_us    = static_cast<uint64_t>(clock_us - 1'800'000);
    current_obs.garage.last_position_us = static_cast<uint64_t>(clock_us - 1'800'000);
    report_closure(0);
    assert(!fake_closure_cluster.overall_current.IsNull() &&
           !fake_dimension_cluster.current_state.IsNull());
    clock_us += static_cast<int64_t>(bus_worker_max_age_us + 1);
    report_closure(0);
    assert(fake_closure_cluster.overall_current.IsNull() &&
           fake_dimension_cluster.current_state.IsNull());

    std::puts("Matter closure reconciliation: ClosureControl and ClosureDimension no-op commands "
              "passed");
    return 0;
}
