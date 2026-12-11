#pragma once
// Bounded observations, not command intent. Missing or expired feedback never
// becomes Closed, zero position, or an inferred obstruction.
// HCP2 broadcast state, position, lamp, and fault register layouts follow the
// documented HCP2 wire protocol; see docs/REUSE.md.
#include "bus_diagnostics.hpp"
#include <cstdint>
#include <type_traits>

namespace supramatic {

enum class DoorState : uint8_t {
    Unknown,
    Open,
    Closed,
    Opening,
    Closing,
    Stopped,
    HalfOpen,
    Vent,
    MovingToHalf,
    MovingToVent,
};

struct GarageSnapshot {
    static constexpr unsigned raw_register_capacity = 9;

    bool      bus_seen             = false;
    bool      enumeration_seen     = false;
    bool      state_valid          = false;
    bool      position_valid       = false;
    bool      light_valid          = false;
    bool      light_on             = false;
    bool      actuator_error_valid = false;
    bool      actuator_error       = false;
    bool      obstruction_valid    = false; // no verified HCP source yet
    bool      obstruction_detected = false;
    DoorState state                = DoorState::Unknown;
    uint8_t   position_200         = 0; // meaningful only when position_valid, 0=closed, 200=open
    uint16_t  raw_state            = 0xFFFF;
    // Keep the first nine words separately from the reported broadcast quantity.
    // Older resident kernels capped that quantity at the size of the retained prefix.
    uint16_t raw_registers[raw_register_capacity]{};
    uint8_t  raw_register_count{};
    bool     raw_feedback_valid{};
    uint64_t last_broadcast_us{};
    uint64_t last_bus_us         = 0;
    uint64_t last_feedback_us    = 0; // any decoded broadcast field, including lamp/error
    uint64_t last_state_us       = 0;
    uint64_t last_position_us    = 0;
    uint64_t last_light_us       = 0;
    uint64_t last_error_us       = 0;
    uint64_t last_obstruction_us = 0;
};

// HP-only target status; not part of the retained GarageSnapshot/ULP layout.
struct DoorControlStatus {
    bool     pending{}, open{};
    uint32_t revision{};
    uint64_t expires_us{};
    bool     has_position{};
    uint8_t  target_200{}; // 0..200 when has_position (0=closed, 200=open)
};

enum class DoorCommand : uint8_t;
enum class DoorReceiptState : uint8_t {
    Unknown,
    Planning,
    Staged,
    DirectionObserved,
    TargetObserved,
    Expired,
    Rejected,
};
// HP-only observation of the newest command the owner has seen.
struct DoorCommandReceipt {
    uint32_t         revision{};
    DoorCommand      command{};
    DoorReceiptState state{};
};
// Published by the sole bus owner through a one-element static mailbox.
struct GarageObservation {
    GarageSnapshot     garage{};
    bool               responder_ready = false;
    uint64_t           published_us    = 0; // worker heartbeat, not fresh motor feedback
    hcp::Counters      counters{};
    BusDiagnostics     transport{};
    uint32_t           stack_free_bytes{};
    uint32_t           door_fault_sequence{}; // HP observation of fault edges and broadcast gaps.
    DoorControlStatus  door_control{};
    DoorCommandReceipt door_receipt{};
};

static_assert(std::is_trivially_copyable<GarageSnapshot>::value,
              "The runtime publishes a bounded snapshot without owning heap storage");
static_assert(std::is_trivially_copyable<GarageObservation>::value,
              "GarageObservation must remain trivially copyable");

// Share this repeated 64-bit check in the small LP image, outside bit sampling.
#ifdef SUPRAMATIC_ULP_CORE
__attribute__((noinline))
#endif
inline bool
observation_fresh(bool valid, uint64_t observed_us, uint64_t now_us,
                  uint64_t maximum_age_us) noexcept {
    return valid && now_us >= observed_us && now_us - observed_us <= maximum_age_us;
}

inline constexpr uint64_t bus_max_age_us        = 2'000'000;
inline constexpr uint64_t bus_worker_max_age_us = 500'000;
inline bool bus_contact_fresh(const GarageObservation& observation, uint64_t now_us) noexcept {
    return observation.responder_ready &&
           observation_fresh(true, observation.published_us, now_us, bus_worker_max_age_us) &&
           observation_fresh(observation.garage.bus_seen, observation.garage.last_bus_us, now_us,
                             bus_max_age_us);
}

inline bool state_fresh(const GarageSnapshot& snapshot, uint64_t now_us,
                        uint64_t maximum_age_us) noexcept {
    return observation_fresh(snapshot.state_valid, snapshot.last_state_us, now_us, maximum_age_us);
}

inline bool position_fresh(const GarageSnapshot& snapshot, uint64_t now_us,
                           uint64_t maximum_age_us) noexcept {
    return observation_fresh(snapshot.position_valid, snapshot.last_position_us, now_us,
                             maximum_age_us);
}

inline DoorState decode_door_state(uint16_t value) noexcept {
    switch (static_cast<uint8_t>(value >> 8U)) {
    case 0x00:
        return static_cast<uint8_t>(value) == 0x61 ? DoorState::Vent : DoorState::Stopped;
    case 0x01:
        return DoorState::Opening;
    case 0x02:
        return DoorState::Closing;
    case 0x05:
        return DoorState::MovingToHalf;
    case 0x09:
        return DoorState::MovingToVent;
    case 0x0A:
        return DoorState::Vent;
    case 0x20:
        return DoorState::Open;
    case 0x40:
        return DoorState::Closed;
    case 0x80:
        return DoorState::HalfOpen;
    default:
        return DoorState::Unknown;
    }
}

} // namespace supramatic
