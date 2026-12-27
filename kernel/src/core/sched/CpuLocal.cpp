#include "core/sched/CpuLocal.hpp"
#include "arch/x86_64/CpuContext.hpp"
#include "arch/x86_64/MmuOps.hpp"
#include "core/Kernel.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/sched/Thread.hpp"
#include "core/mem/PageTableObject.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/Serial.hpp"
#include "memory/Address.hpp"

void dprint(const char*);

namespace oz {

namespace {

void charge_prev_thread(Thread* prev, std::uint64_t& now, bool update_scheduler_domain) {
    if (!prev || prev->last_switched_in == 0) {
        return;
    }
    if (now == 0) {
        now = arch::read_cpu_timestamp();
    }
    std::uint64_t slice = (now >= prev->last_switched_in) ? (now - prev->last_switched_in) : 0;
    if (update_scheduler_domain) {
        Kernel::instance().getScheduler().chargeAndPause(prev, now);
    } else {
        prev->total_cpu_tsc += slice;
        prev->last_switched_in = 0;
    }
    prev->last_consumed_tsc = slice;
}

void save_and_charge_prev_thread(Thread* prev, std::uint64_t& now, bool update_scheduler_domain) {
    if (!prev) {
        return;
    }
    charge_prev_thread(prev, now, update_scheduler_domain);
    arch::save_user_context(prev);
}

void switch_or_flush_address_space(CpuLocal& cpu, std::uint64_t target_cr3) {
    if (target_cr3 != 0 && arch::switch_address_space(target_cr3)) {
        cpu.tlb_flush_pending = false;
    } else {
        flush_tlb_if_pending();
    }
}

} // namespace

CpuLocal g_bsp_cpu_local{};

void poll_remote_ipis() noexcept {
    // Single-core no-op in Issue 0138; connected to soft IPI polling in Issue 0141.
}

#ifdef OZ_LOCKDEP
namespace lockdep {

void on_lock_acquire(LockRank rank,
                     std::uint8_t sub_rank,
                     std::uintptr_t addr,
                     const char* name) noexcept {
    LockdepViolation v = get_cpu_local().lockdep.try_acquire(rank, sub_rank, addr, name);
    if (v != LockdepViolation::None) {
        kernel_panic(violation_message(v));
    }
}

void on_lock_release(std::uintptr_t addr) noexcept {
    LockdepViolation v = get_cpu_local().lockdep.try_release(addr);
    if (v != LockdepViolation::None) {
        kernel_panic(violation_message(v));
    }
}

void assert_no_locks_held() noexcept {
    LockdepViolation v = get_cpu_local().lockdep.check_no_locks_held();
    if (v != LockdepViolation::None) {
        kernel_panic(violation_message(v));
    }
}

} // namespace lockdep
#endif

[[noreturn]] void kernel_panic(const char* msg) {
    oz::hardware::Serial::writeStringUnlocked("[KERNEL PANIC] ");
    oz::hardware::Serial::writeStringUnlocked(msg ? msg : "unknown error");
    oz::hardware::Serial::writeStringUnlocked("\n\r");
    arch::halt_forever();
}

std::uint64_t getDfIstStackTop() {
    return arch::get_bsp_df_ist_stack_top();
}

std::uint64_t getNmiIstStackTop() {
    return arch::get_bsp_nmi_ist_stack_top();
}

std::uint64_t getMcIstStackTop() {
    return arch::get_bsp_mc_ist_stack_top();
}

void initCpuLocal() {
    g_bsp_cpu_local.scratch_user_rsp = 0;
    g_bsp_cpu_local.kernel_stack_top = arch::get_bsp_kernel_stack_top();
    g_bsp_cpu_local.current_trap_frame_end = 0;
    g_bsp_cpu_local.current_thread = nullptr;
    g_bsp_cpu_local.self = &g_bsp_cpu_local;
    g_bsp_cpu_local.kernel_cr3 = kernel_virt_to_phys(getMasterPML4()).raw();
    g_bsp_cpu_local.cpu_id = 0;
    g_bsp_cpu_local.in_idle = false;
    g_bsp_cpu_local.tlb_flush_pending = false;
    g_bsp_cpu_local.sched.reset();
    g_bsp_cpu_local.drain.reset();
#ifdef OZ_LOCKDEP
    g_bsp_cpu_local.lockdep.reset();
#endif

    arch::init_cpu_local_msrs(&g_bsp_cpu_local);
    oz::hardware::Serial::enableLocking();
}

[[noreturn]] void dispatch_to_user(Thread* next) {
    CpuLocal& cpu = get_cpu_local();
    Thread* prev = cpu.current_thread;
    std::uint64_t now = 0;

    if (prev && prev != next) {
        charge_prev_thread(prev, now, /*update_scheduler_domain=*/true);
    }

    while (true) {
        if (!next || next->state != ThreadState::Runnable) {
            kernel_panic("dispatch_to_user: thread/vspace invariant violation");
        }

        UserVirtAddr next_rip{};
        if (!UserVirtAddr::try_from(next->trap_frame.rip, next_rip) ||
            next->trap_frame.cs != USER_CS_SELECTOR ||
            next->trap_frame.ss != USER_DS_SELECTOR) {
            if (next == prev) {
                charge_prev_thread(prev, now, /*update_scheduler_domain=*/true);
            }
            next->trap_frame.trap_num = 13;
            next->trap_frame.error_code = 0;
            next->fault_addr = 0;
            DispatchDecision fb = suspend_current_on_unhandled_fault(next);
            if (!fb.next) {
                enter_idle_loop();
            }
            next = fb.next;
            continue;
        }
        break;
    }

    next->trap_frame.rflags = (next->trap_frame.rflags & USER_RFLAGS_MASK) | USER_RFLAGS_FIXED;

    if (now == 0) {
        now = arch::read_cpu_timestamp();
    }

    if (prev && prev != next) {
        save_and_charge_prev_thread(prev, now, /*update_scheduler_domain=*/true);
    }

    if (prev != next) {
        next->last_switched_in = now;
        arch::restore_user_context(next);
    } else if (next->last_switched_in == 0) {
        next->last_switched_in = now;
    }

    std::uint64_t tf_end = reinterpret_cast<std::uintptr_t>(&next->trap_frame) + sizeof(TrapFrame);
    cpu.current_thread = next;
    cpu.current_trap_frame_end = tf_end;
    cpu.in_idle = false;
    arch::set_current_kernel_stack(tf_end);

    PhysFrame pml4 = next->get_pml4_phys();
    std::uint64_t target_cr3 = pml4 ? pml4.raw() : cpu.kernel_cr3;
    switch_or_flush_address_space(cpu, target_cr3);

    oz::iommu::flush_iotlb_if_pending();
    restore_trap_frame_and_iretq(&next->trap_frame);
}

[[noreturn]] void enter_idle_loop() {
    CpuLocal& cpu = get_cpu_local();
    Thread* prev = cpu.current_thread;
    std::uint64_t now = 0;
    if (prev) {
        save_and_charge_prev_thread(prev, now, /*update_scheduler_domain=*/false);
    }

    cpu.current_thread = nullptr;
    cpu.current_trap_frame_end = 0;
    cpu.in_idle = true;
    arch::set_current_kernel_stack(0);

    switch_or_flush_address_space(cpu, cpu.kernel_cr3);
    oz::iommu::flush_iotlb_if_pending();
    arch::stop_cpu_timer();

    reset_kernel_stack_and_jump(cpu.kernel_stack_top, &idle_loop_body);
}

[[noreturn]] void idle_loop_body() {
    Scheduler& sched = Kernel::instance().getScheduler();
    while (true) {
        arch::disable_interrupts();
        SchedNode* rb = get_cpu_local().sched.base_domain.root_sched;
        if (rb && rb->is_dispatch_ready() && rb->has_remaining_time()) {
            Thread* next = sched.prepareRootSchedNodeResume(rb);
            if (next) {
                dispatch_to_user(next);
            }
        }
        arch::enable_interrupts_and_halt();
    }
}

} // namespace oz
