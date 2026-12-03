#include "core/syscall/SyscallHandlers.hpp"
#include "core/Kernel.hpp"
#include "core/Thread.hpp"
#include "core/Scheduler.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

extern "C" std::uint64_t handleSyscall(std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
                                       std::uint64_t r10, std::uint64_t r8, std::uint64_t r9,
                                       std::uint64_t syscall_number, SyscallFrame* frame) {
    ScopeTlbFlusher tlb_flusher;
    Thread* cur = get_current_thread();
    if (cur) {
        cur->syscall_frame = frame;
    }

    auto num = static_cast<Syscall>(syscall_number & oz::SYSCALL_NUM_MASK);

    auto do_dispatch = [&]() -> std::uint64_t {
        switch (num) {
            case Syscall::Call:
                return sys_call_handler(rdi, rsi, rdx, r10, r8, r9, syscall_number);

            case Syscall::ReplyRecv:
                return sys_reply_recv_handler(rdi, rsi, rdx, r10, r8, r9, syscall_number);

            case Syscall::Recv:
                return sys_recv_handler(rdi, rsi, rdx, r10, r8, r9, syscall_number);

            case Syscall::Reply:
                return sys_reply_handler(rdi, rsi, rdx, r10, r8, r9, syscall_number);

            default:
                return static_cast<std::uint64_t>(SYS_ERR_INVALID);
        }
    };

    std::uint64_t res = do_dispatch();
    cur = get_current_thread();
    if (cur) {
        handleSelfDestructionIfNeeded(cur);
        cur->syscall_frame = nullptr;
    }
    return res;
}

} // namespace oz
