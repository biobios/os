#pragma once

#include "ErrorCodes.hpp"
#include <cstdint>

namespace oz {

enum class BatonState : std::uint8_t {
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
    FAULT     = 6,
    ORPHANED  = 7
};

constexpr SchedReason SYS_BATON_SWITCH_TIMEOUT = SchedReason::TIMEOUT;
constexpr SchedReason SYS_BATON_SWITCH_INVALID = static_cast<SchedReason>(SYS_ERR_INVALID);

struct SchedResult {
    SchedReason reason{SchedReason::NONE};
    union {
        std::uint64_t consumed_us{0}; // PREEMPTED 時は irq_vector、FAULT 時は fault_vector
        std::uint64_t detail;
        std::uint64_t fault_vector;
        std::uint64_t irq_vector;
    };
};

} // namespace oz
