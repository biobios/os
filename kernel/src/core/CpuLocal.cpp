#include "core/CpuLocal.hpp"
#include "core/Kernel.hpp"
#include "core/Scheduler.hpp"
#include "core/Thread.hpp"
#include "core/PageTableObject.hpp"
#include "hardware/x86_64.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/Serial.hpp"

void dprint(const char*);

namespace oz {

CpuLocal g_bsp_cpu_local{};

alignas(16) static std::uint8_t s_bsp_kernel_stack[KERNEL_STACK_SIZE];
alignas(16) static std::uint8_t s_bsp_df_ist_stack[DF_IST_STACK_SIZE];
alignas(16) static std::uint8_t s_bsp_nmi_ist_stack[NMI_IST_STACK_SIZE];
alignas(16) static std::uint8_t s_bsp_mc_ist_stack[MC_IST_STACK_SIZE];

static constexpr std::uintptr_t USER_SPACE_LIMIT_ADDR = 0x0000800000000000ULL;

[[noreturn]] void kernel_panic(const char* msg) {
    dprint("[KERNEL PANIC] ");
    dprint(msg ? msg : "unknown error");
    dprint("\n\r");
    while (true) {
        __asm__ volatile("cli; hlt");
    }
}

std::uint64_t getDfIstStackTop() {
    return reinterpret_cast<std::uintptr_t>(s_bsp_df_ist_stack + DF_IST_STACK_SIZE) & ~15ULL;
}

std::uint64_t getNmiIstStackTop() {
    return reinterpret_cast<std::uintptr_t>(s_bsp_nmi_ist_stack + NMI_IST_STACK_SIZE) & ~15ULL;
}

std::uint64_t getMcIstStackTop() {
    return reinterpret_cast<std::uintptr_t>(s_bsp_mc_ist_stack + MC_IST_STACK_SIZE) & ~15ULL;
}

void initCpuLocal() {
    g_bsp_cpu_local = CpuLocal{};
    g_bsp_cpu_local.self = &g_bsp_cpu_local;
    g_bsp_cpu_local.kernel_stack_top = reinterpret_cast<std::uintptr_t>(s_bsp_kernel_stack + KERNEL_STACK_SIZE) & ~15ULL;
    g_bsp_cpu_local.kernel_cr3 = reinterpret_cast<std::uintptr_t>(getMasterPML4()) - oz::KERNEL_VIRT_OFFSET;
    g_bsp_cpu_local.cpu_id = 0;

    oz::x86_64::writeMSR(oz::x86_64::MSR_GS_BASE, reinterpret_cast<std::uint64_t>(&g_bsp_cpu_local));
    oz::x86_64::writeMSR(oz::x86_64::MSR_KERNEL_GS_BASE, 0);
    oz::x86_64::writeMSR(oz::x86_64::MSR_FS_BASE, 0);
}

[[noreturn]] void dispatch_to_user(Thread* next) {
    CpuLocal& cpu = get_cpu_local();
    Thread* prev = cpu.current_thread;
    std::uint64_t now = 0;

    auto charge_prev_if_needed = [&]() {
        if (prev && prev->last_switched_in != 0) {
            if (now == 0) now = oz::x86_64::rdtsc();
            std::uint64_t slice = (now >= prev->last_switched_in) ? (now - prev->last_switched_in) : 0;
            Kernel::instance().getScheduler().chargeActiveChain(prev, now);
            prev->last_consumed_tsc = slice;
            prev->last_switched_in = 0;
        }
    };

    if (prev && prev != next) {
        charge_prev_if_needed();
    }

    while (true) {
        if (!next || next->state != ThreadState::Runnable) {
            kernel_panic("dispatch_to_user: thread/vspace invariant violation");
        }

        if (next->trap_frame.rip >= USER_SPACE_LIMIT_ADDR ||
            next->trap_frame.cs != USER_CS_SELECTOR ||
            next->trap_frame.ss != USER_DS_SELECTOR) {
            if (next == prev) {
                charge_prev_if_needed();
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
        now = oz::x86_64::rdtsc();
    }

    if (prev && prev != next) {
        charge_prev_if_needed();
        prev->user_fs_base = oz::x86_64::readMSR(oz::x86_64::MSR_FS_BASE);
        prev->user_gs_base = oz::x86_64::readMSR(oz::x86_64::MSR_KERNEL_GS_BASE);
        oz::x86_64::fxsave64(&prev->fpu_state);
    }

    if (prev != next) {
        next->last_switched_in = now;
        oz::x86_64::writeMSR(oz::x86_64::MSR_FS_BASE, next->user_fs_base);
        oz::x86_64::writeMSR(oz::x86_64::MSR_KERNEL_GS_BASE, next->user_gs_base);
        oz::x86_64::fxrstor64(&next->fpu_state);
    } else if (next->last_switched_in == 0) {
        next->last_switched_in = now;
    }

    std::uint64_t tf_end = reinterpret_cast<std::uintptr_t>(&next->trap_frame) + sizeof(TrapFrame);
    cpu.current_thread = next;
    cpu.current_trap_frame_end = tf_end;
    cpu.in_idle = false;
    oz::x86_64::setKernelStack(tf_end);

    std::uint64_t target_cr3 = (next->pml4_phys.get() != 0)
                                   ? (next->pml4_phys.get() & ~0xFFFULL)
                                   : cpu.kernel_cr3;
    std::uint64_t current_cr3 = oz::x86_64::readCR3() & ~0xFFFULL;
    if (current_cr3 != target_cr3) {
        oz::x86_64::writeCR3(target_cr3);
        g_tlb_flush_pending = false;
    } else {
        flush_tlb_if_pending();
    }

    oz::iommu::flush_iotlb_if_pending();
    restore_trap_frame_and_iretq(&next->trap_frame);
}

[[noreturn]] void enter_idle_loop() {
    CpuLocal& cpu = get_cpu_local();
    Thread* prev = cpu.current_thread;
    if (prev) {
        if (prev->last_switched_in != 0) {
            std::uint64_t now = oz::x86_64::rdtsc();
            std::uint64_t slice = (now >= prev->last_switched_in) ? (now - prev->last_switched_in) : 0;
            prev->total_cpu_tsc += slice;
            prev->last_consumed_tsc = slice;
            prev->last_switched_in = 0;
        }
        prev->user_fs_base = oz::x86_64::readMSR(oz::x86_64::MSR_FS_BASE);
        prev->user_gs_base = oz::x86_64::readMSR(oz::x86_64::MSR_KERNEL_GS_BASE);
        oz::x86_64::fxsave64(&prev->fpu_state);
    }

    cpu.current_thread = nullptr;
    cpu.current_trap_frame_end = 0;
    cpu.in_idle = true;
    oz::x86_64::setKernelStack(0);

    if (cpu.kernel_cr3 != 0 && (oz::x86_64::readCR3() & ~0xFFFULL) != cpu.kernel_cr3) {
        oz::x86_64::writeCR3(cpu.kernel_cr3);
        g_tlb_flush_pending = false;
    } else {
        flush_tlb_if_pending();
    }
    oz::iommu::flush_iotlb_if_pending();
    oz::x86_64::stopLAPICTimer();

    reset_kernel_stack_and_jump(cpu.kernel_stack_top, &idle_loop_body);
}

[[noreturn]] void idle_loop_body() {
    Scheduler& sched = Kernel::instance().getScheduler();
    while (true) {
        __asm__ volatile("cli" ::: "memory");
        Baton* rb = sched.base_domain.root_baton;
        if (rb && rb->is_dispatch_ready() && rb->has_budget()) {
            Thread* next = sched.prepareRootBatonResume(rb, oz::x86_64::rdtsc());
            if (next) {
                dispatch_to_user(next);
            }
        }
        __asm__ volatile("sti; hlt" ::: "memory");
    }
}

} // namespace oz
