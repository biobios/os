#pragma once

#include "ErrorCodes.hpp"
#include <cstdint>

namespace oz {

enum class SchedNodeState : std::uint8_t {
    WAIT_START  = 0,
    RUNNING     = 1,
    WAIT_RETURN = 2
};

enum class SchedNodeDispatchState : std::uint8_t {
    Active  = 0,
    Ready   = 1,
    Unready = 2
};

inline constexpr std::uint64_t pack_sched_node_state_meta(
    SchedNodeState state, SchedNodeDispatchState dispatch_state,
    bool is_infinite, bool has_callee, bool has_tcb) {
    return static_cast<std::uint64_t>(static_cast<std::uint8_t>(state)) |
           (static_cast<std::uint64_t>(static_cast<std::uint8_t>(dispatch_state)) << 8) |
           (is_infinite ? (1ULL << 16) : 0ULL) |
           (has_callee ? (1ULL << 17) : 0ULL) |
           (has_tcb ? (1ULL << 18) : 0ULL);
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

inline constexpr bool unpack_sched_node_has_callee(std::uint64_t meta) {
    return ((meta >> 17) & 0x1ULL) != 0;
}

inline constexpr bool unpack_sched_node_has_tcb(std::uint64_t meta) {
    return ((meta >> 18) & 0x1ULL) != 0;
}

struct SchedNodeStateInfo {
    SchedNodeState         state{SchedNodeState::WAIT_START};
    SchedNodeDispatchState dispatch_state{SchedNodeDispatchState::Unready};
    bool                   is_infinite{false};
    bool                   has_callee{false};
    bool                   has_tcb{false};
    std::uint64_t          remaining_us{0};
};

} // namespace oz
