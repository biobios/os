#include "core/syscall/SyscallHandlers.hpp"
#include "core/Kernel.hpp"
#include "core/Thread.hpp"
#include "core/Scheduler.hpp"
#include "core/CpuLocal.hpp"

namespace oz {

extern "C" [[noreturn]] void handleSyscallTrap(TrapFrame* tf) {
    Thread* cur = get_cpu_local().current_thread;
    auto num = static_cast<Syscall>(tf->rax & oz::SYSCALL_NUM_MASK);

    DispatchDecision dec{};
    switch (num) {
        case Syscall::Call:
            dec = sys_call_handler(cur, tf);
            break;

        case Syscall::ReplyRecv:
            dec = sys_reply_recv_handler(cur, tf);
            break;

        case Syscall::Recv:
            dec = sys_recv_handler(cur, tf);
            break;

        case Syscall::Reply:
            dec = sys_reply_handler(cur, tf);
            break;

        default:
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
            dec = {cur, DispatchMode::Normal};
            break;
    }

    if (dec.next) {
        dispatch_to_user(dec.next, dec.mode);
    }
    enter_idle_loop();
}

} // namespace oz
