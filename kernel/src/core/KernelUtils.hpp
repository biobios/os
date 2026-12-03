#pragma once

#include "core/Kernel.hpp"
#include "core/Thread.hpp"
#include "core/Baton.hpp"
#include "core/Notification.hpp"

namespace oz {

void unblock_thread_raw(Thread* t);
void unblock_thread(Thread* t);
ExecutionContext* get_current_context();

inline Thread* get_current_thread() {
    return Kernel::instance().getScheduler().getCurrentThread();
}

inline void block_current_thread() {
    Kernel::instance().getScheduler().schedule();
}

inline void exit_current_thread() {
    Kernel::instance().getScheduler().exitThread();
}

} // namespace oz
