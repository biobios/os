#pragma once

#include "ErrorCodes.hpp"
#include <cstdint>

namespace oz {

enum class SchedNodeState : std::uint8_t {
    IDLE        = 0,
    RUNNING     = 1,
    WAIT_RETURN = 2,
    WAIT_START  = 3
};

enum class SchedReason : std::uint64_t {
    NONE      = 0,
    TIMEOUT   = 1,
    // 2: reserved (eliminated: SchedReason::YIELD)
    BLOCKED   = 3,
    // 4: reserved (eliminated: SchedReason::EXIT)
    PREEMPTED = 5,
    // 6: reserved (eliminated: SchedReason::FAULT)
    ORPHANED  = 7,
    REVOKED   = 8
};

enum class SchedNodeDispatchState : std::uint8_t {
    Active  = 0,
    Ready   = 1,
    Unready = 2
};

namespace SchedNodeGetStateFlags {
inline constexpr std::uint64_t NONE = 0ULL;
inline constexpr std::uint64_t PEEK = (1ULL << 0);
} // namespace SchedNodeGetStateFlags

inline constexpr std::uint64_t pack_sched_node_state_meta(
    SchedNodeState state, SchedNodeDispatchState dispatch_state, bool is_infinite) {
    return static_cast<std::uint64_t>(static_cast<std::uint8_t>(state)) |
           (static_cast<std::uint64_t>(static_cast<std::uint8_t>(dispatch_state)) << 8) |
           (is_infinite ? (1ULL << 16) : 0ULL);
}

inline constexpr SchedNodeState unpack_sched_node_state(std::uint64_t meta) {
    return static_cast<SchedNodeState>(meta & 0xFFULL);
}

inline constexpr SchedNodeDispatchState unpack_sched_node_dispatch_state(std::uint64_t meta) {
    return static_cast<SchedNodeDispatchState>((meta >> 8) & 0xFFULL);
}

inline constexpr bool unpack_sched_node_is_infinite(std::uint64_t meta) {
    return ((meta >> 16) & 0x1ULL) != 0;
}

struct SchedNodeStateInfo {
    SchedNodeState         state{SchedNodeState::IDLE};
    SchedNodeDispatchState dispatch_state{SchedNodeDispatchState::Unready};
    bool                   is_infinite{false};
    SchedReason            last_unwind_reason{SchedReason::NONE};
    std::uint64_t          remaining_us{0};
    std::uint64_t          last_unwind_detail{0};
};

struct SchedResult {
    SchedReason reason{SchedReason::NONE};
    union {
        std::uint64_t consumed_us{0}; // PREEMPTED 時は irq_vector
        std::uint64_t detail;
        std::uint64_t irq_vector;
    };
};

} // namespace oz
