#include "core/syscall/SyscallHandlers.hpp"
#include "core/Kernel.hpp"
#include "core/Thread.hpp"
#include "core/Scheduler.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type-c-linkage"
extern "C" SyscallResult handleSyscall(std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
                                       std::uint64_t r10, std::uint64_t r8, std::uint64_t r9,
                                       std::uint64_t syscall_number, SyscallFrame* frame) {
#pragma GCC diagnostic pop

    ScopeTlbFlusher tlb_flusher;
    Thread* cur = get_current_thread();
    if (cur) {
        cur->syscall_frame = frame;
    }

    auto num = static_cast<Syscall>(syscall_number & 0xFFFFULL);
    SyscallArgs args{rdi, rsi, rdx, r10, r8, r9, num};

    auto do_dispatch = [&]() -> SyscallResult {
        switch (args.number) {
            case Syscall::Invoke:
                return handleSyscallInvoke(rdi, rsi, rdx, r10, r8, r9, syscall_number);

            case Syscall::Yield:
                return sys_yield_handler(args);

            case Syscall::Exit:
                return sys_exit_handler(args);

            default:
                return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);
        }
    };

    SyscallResult res = do_dispatch();
    if (cur) {
        cur->syscall_frame = nullptr;
    }
    return res;
}

} // namespace oz
