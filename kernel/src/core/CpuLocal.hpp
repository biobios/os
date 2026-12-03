#pragma once
#include <cstdint>
#include <cstddef>
#include "arch/x86_64/TrapFrame.hpp"

namespace oz {

class Thread;

inline constexpr std::size_t KERNEL_STACK_SIZE = 16384; // 16 KiB single per-CPU kernel stack
inline constexpr std::size_t DF_IST_STACK_SIZE = 4096;  //  4 KiB #DF IST1 stack

struct alignas(64) CpuLocal {
    std::uint64_t scratch_user_rsp{0};       // offset  0: syscall_entry temporary scratch
    std::uint64_t kernel_stack_top{0};       // offset  8: single kernel stack top (16-byte aligned)
    std::uint64_t current_trap_frame_end{0}; // offset 16: &current_thread->trap_frame + 1
    Thread*       current_thread{nullptr};   // offset 24: currently executing thread (nullptr when idle)
    CpuLocal*     self{nullptr};             // offset 32: self pointer for get_cpu_local()
    std::uint64_t kernel_cr3{0};             // offset 40: cached physical address of getMasterPML4()
    std::uint32_t cpu_id{0};                 // offset 48
    bool          in_idle{false};            // offset 52
};

static_assert(__builtin_offsetof(CpuLocal, scratch_user_rsp) == 0);
static_assert(__builtin_offsetof(CpuLocal, kernel_stack_top) == 8);
static_assert(__builtin_offsetof(CpuLocal, current_trap_frame_end) == 16);
static_assert(__builtin_offsetof(CpuLocal, current_thread) == 24);
static_assert(__builtin_offsetof(CpuLocal, self) == 32);

inline CpuLocal& get_cpu_local() {
    CpuLocal* ptr;
    __asm__ volatile("movq %%gs:32, %0" : "=r"(ptr));
    return *ptr;
}

extern CpuLocal g_bsp_cpu_local;

void initCpuLocal();
std::uint64_t getDfIstStackTop();

enum class DispatchMode : std::uint8_t {
    Normal,     // Account prev and set next->last_switched_in = now
    IrqPreempt, // Preserve prev->last_switched_in (save FS/GS only); next->last_switched_in = now
    IrqResume   // Account prev (handler) only; preserve next's No-Time-Theft shifted last_switched_in
};

struct DispatchDecision {
    Thread*      next{nullptr};                    // nullptr -> enter_idle_loop()
    DispatchMode mode{DispatchMode::Normal};
};

[[noreturn]] void dispatch_to_user(Thread* next, DispatchMode mode = DispatchMode::Normal);
[[noreturn]] void enter_idle_loop();
[[noreturn]] void idle_loop_body();
[[noreturn]] void kernel_panic(const char* msg);
DispatchDecision terminate_current_on_unhandled_fault(Thread* cur, std::uint64_t vec);

} // namespace oz
