#include <cstdint>
#include <oz/Cptr.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/SyscallNumbers.hpp>
#include "core/sched/CpuLocal.hpp"
#include "core/sched/Thread.hpp"
#include "core/syscall/SyscallHandlers.hpp"

namespace oz {

extern "C" [[noreturn]] void handleSyscallTrap(TrapFrame* tf) {
    on_kernel_entry_from_user();
    Thread* cur = get_cpu_local().current_thread;
    std::uint64_t raw_rax = tf->rax;
    auto num = static_cast<Syscall>(raw_rax & oz::SYSCALL_NUM_MASK);
    IpcSendCapMode cap_mode = oz::get_ipc_cap_mode(raw_rax);

    DispatchDecision dec{};
    if (oz::has_reserved_ctrl_bits(raw_rax) || cap_mode == IpcSendCapMode::RESERVED ||
        (num == Syscall::Recv && cap_mode != IpcSendCapMode::NONE) ||
        (num == Syscall::Reply && tf->r13 != 0)) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
        dec = {cur};
    } else if (cap_mode != IpcSendCapMode::NONE && tf->r12 == oz::CPTR_NULL &&
               (num == Syscall::Call || num == Syscall::ReplyRecv || num == Syscall::Reply)) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
        dec = {cur};
    } else {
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
                dec = {cur};
                break;
        }
    }

    ASSERT_NO_LOCKS_HELD();
    if (dec.next) {
        dispatch_to_user(dec.next);
    }
    enter_idle_loop();
}

} // namespace oz
