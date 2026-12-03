#pragma once
#include <concepts>
#include <cstdint>
#include "core/Thread.hpp"

namespace oz {

template <typename Scheduler>
concept scheduler = requires(Scheduler sched, void (*entry)(void*), void* arg, Thread* thread) {
    { sched.initMainThread() } -> std::same_as<void>;
    { sched.schedule() } -> std::same_as<void>;
    { sched.tick() } -> std::same_as<void>;
    { sched.getCurrentThread() } -> std::same_as<Thread*>;
};


} // namespace oz
