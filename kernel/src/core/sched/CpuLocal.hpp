#pragma once
#include <cstdint>
#include <cstddef>
#include "arch/x86_64/CpuContext.hpp"
#include "arch/x86_64/TrapFrame.hpp"
#include "core/cap/Cdt.hpp"
#include "core/sched/SchedDomain.hpp"
#include "utils/Lockdep.hpp"

namespace oz {

class Thread;

inline constexpr std::size_t KERNEL_STACK_SIZE  = 16384; // 16 KiB single per-CPU kernel stack
inline constexpr std::size_t DF_IST_STACK_SIZE  = 4096;  //  4 KiB #DF IST1 stack
inline constexpr std::size_t NMI_IST_STACK_SIZE = 4096;  //  4 KiB NMI IST2 stack
inline constexpr std::size_t MC_IST_STACK_SIZE  = 4096;  //  4 KiB #MC IST3 stack

struct DispatchDecision {
    Thread* next{nullptr}; // nullptr -> enter_idle_loop()
};

struct PerCpuSchedState {
    SchedDomain      base_domain{};
    SchedDomain*     current_domain{nullptr};
    DispatchDecision pending_destruction_decision{};

    void reset() {
        base_domain = SchedDomain{};
        current_domain = &base_domain;
        pending_destruction_decision = {};
    }
};

struct PerCpuDrainState {
    CdtRoot       revoke_root{};
    ObjectHeader* dead_head{nullptr};
    ObjectHeader* dead_tail{nullptr};
    bool          in_drain{false};

    void reset() {
        revoke_root.set_first_child(nullptr);
        dead_head = nullptr;
        dead_tail = nullptr;
        in_drain  = false;
    }
};

struct alignas(64) CpuLocal {
    std::uint64_t    scratch_user_rsp{0};       // offset  0: syscall_entry temporary scratch
    std::uint64_t    kernel_stack_top{0};       // offset  8: single kernel stack top (16-byte aligned)
    std::uint64_t    current_trap_frame_end{0}; // offset 16: &current_thread->trap_frame + 1
    Thread*          current_thread{nullptr};   // offset 24: currently executing thread (nullptr when idle)
    CpuLocal*        self{nullptr};             // offset 32: self pointer for get_cpu_local()
    std::uint64_t    kernel_cr3{0};             // offset 40: cached physical address of getMasterPML4()
    std::uint32_t    cpu_id{0};                 // offset 48
    bool             in_idle{false};            // offset 52
    bool             tlb_flush_pending{false};  // offset 53
    PerCpuSchedState sched{};                   // per-CPU scheduler execution state
    PerCpuDrainState drain{};                   // per-CPU destruction drain queue & revoke_root
#ifdef OZ_LOCKDEP
    LockdepState     lockdep{};                 // per-CPU lock-order verification stack
#endif
};

static_assert(__builtin_offsetof(CpuLocal, scratch_user_rsp) == 0);
static_assert(__builtin_offsetof(CpuLocal, kernel_stack_top) == 8);
static_assert(__builtin_offsetof(CpuLocal, current_trap_frame_end) == 16);
static_assert(__builtin_offsetof(CpuLocal, current_thread) == 24);
static_assert(__builtin_offsetof(CpuLocal, self) == 32);
static_assert(sizeof(CpuLocal) % 64 == 0);

inline CpuLocal& get_cpu_local() {
    return *oz::arch::read_cpu_local_ptr();
}

extern CpuLocal g_bsp_cpu_local;

void initCpuLocal();
std::uint64_t getDfIstStackTop();
std::uint64_t getNmiIstStackTop();
std::uint64_t getMcIstStackTop();

[[noreturn]] void dispatch_to_user(Thread* next);
[[noreturn]] void enter_idle_loop();
[[noreturn]] void idle_loop_body();
[[noreturn]] void kernel_panic(const char* msg);
DispatchDecision suspend_current_on_unhandled_fault(Thread* cur);

} // namespace oz
