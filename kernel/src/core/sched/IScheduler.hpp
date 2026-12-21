#pragma once
#include <concepts>
#include "core/sched/CpuLocal.hpp"
#include "core/sched/Thread.hpp"

namespace oz {

template <typename Scheduler>
concept scheduler = requires(Scheduler sched) {
    { sched.tick() } -> std::same_as<DispatchDecision>;
    { sched.getCurrentThread() } -> std::same_as<Thread*>;
};

} // namespace oz
