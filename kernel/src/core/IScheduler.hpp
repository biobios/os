#pragma once
#include <concepts>
#include "core/CpuLocal.hpp"
#include "core/Thread.hpp"

namespace oz {

template <typename Scheduler>
concept scheduler = requires(Scheduler sched) {
    { sched.tick() } -> std::same_as<DispatchDecision>;
    { sched.getCurrentThread() } -> std::same_as<Thread*>;
};

} // namespace oz
