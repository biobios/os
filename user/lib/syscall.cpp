#include "syscall.hpp"
#include "detail/invoke_helpers.hpp"

namespace oz {

SysInvokeResult sys_invoke_ipc(std::uint64_t ctrl_rax, std::uint64_t ep_cptr,
                               std::uint64_t data0, std::uint64_t data1,
                               std::uint64_t data2, std::uint64_t data3,
                               std::uint64_t data4, std::uint64_t data5_or_send_cptr,
                               std::uint64_t recv_cptr) {
    if (ep_cptr != CPTR_ROOT) {
        auto sys_num = static_cast<Syscall>(ctrl_rax & SYSCALL_NUM_MASK);
        if (sys_num != Syscall::Reply) {
            ep_cptr = to_root_cptr(ep_cptr);
        }
    }
    IpcRegs regs{};
    regs.rax = ctrl_rax;
    regs.rdi = ep_cptr;
    regs.rsi = data0;
    regs.rdx = data1;
    regs.r10 = data2;
    regs.r8  = data3;
    regs.r9  = data4;
    regs.r12 = data5_or_send_cptr;
    regs.r13 = recv_cptr;

    sys_raw_ipc(&regs);

    SysInvokeResult res{};
    std::int64_t raw_rax = static_cast<std::int64_t>(regs.rax);
    if (raw_rax < 0) {
        res.code = raw_rax;
        res.has_cap = false;
    } else {
        res.code = 0;
        res.has_cap = (regs.rax & IPC_FLAG_ATTACH_CAP) != 0;
    }
    res.badge = regs.rdi;
    res.rsi   = regs.rsi;
    res.rdx   = regs.rdx;
    res.r10   = regs.r10;
    res.r8    = regs.r8;
    res.r9    = regs.r9;
    res.r12   = regs.r12;
    return res;
}

extern "C" {

std::uint64_t syscall(std::uint64_t number, std::uint64_t arg1, std::uint64_t arg2, std::uint64_t arg3, std::uint64_t arg4, std::uint64_t arg5, std::uint64_t arg6) {
    IpcRegs regs{};
    regs.rax = number;
    regs.rdi = arg1;
    regs.rsi = arg2;
    regs.rdx = arg3;
    regs.r10 = arg4;
    regs.r8  = arg5;
    regs.r9  = arg6;
    regs.r12 = 0;
    regs.r13 = 0;
    sys_raw_ipc(&regs);
    return regs.rax;
}

std::int64_t sys_invoke(std::uint64_t receiver_cptr, std::uint64_t op_and_flags,
                        std::uint64_t arg1, std::uint64_t arg2,
                        std::uint64_t arg3, std::uint64_t arg4,
                        std::uint64_t arg5) {
    return detail::unpack_status(
        detail::invoke_call(receiver_cptr, op_and_flags, arg1, arg2, arg3, arg4, arg5));
}

} // extern "C"

} // namespace oz
