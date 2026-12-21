#pragma once

#include "core/Kernel.hpp"
#include "core/sched/Thread.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/ipc/Notification.hpp"

namespace oz {

void unblock_thread_raw(Thread* t);
void unblock_thread(Thread* t);
Thread* get_current_context();

inline Thread* get_current_thread() {
    return Kernel::instance().getScheduler().getCurrentThread();
}

} // namespace oz
