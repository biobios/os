#include "arch/x86_64/CpuContext.hpp"

#include <cstddef>
#include <cstdint>

#include "core/sched/CpuLocal.hpp"
#include "core/sched/Thread.hpp"
#include "hardware/x86_64.hpp"

namespace oz::arch {

namespace {

alignas(16) std::uint8_t s_bsp_kernel_stack[KERNEL_STACK_SIZE];
alignas(16) std::uint8_t s_bsp_df_ist_stack[DF_IST_STACK_SIZE];
alignas(16) std::uint8_t s_bsp_nmi_ist_stack[NMI_IST_STACK_SIZE];
alignas(16) std::uint8_t s_bsp_mc_ist_stack[MC_IST_STACK_SIZE];

struct PerCpuStacks {
    std::uint64_t         kernel_stack_top{0};
    oz::x86_64::IstStacks ist{};
};

PerCpuStacks s_per_cpu_stacks[oz::x86_64::MAX_CPUS]{};

} // namespace

std::uint64_t get_bsp_kernel_stack_top() {
    return reinterpret_cast<std::uintptr_t>(s_bsp_kernel_stack + KERNEL_STACK_SIZE) & ~15ULL;
}

std::uint64_t get_bsp_df_ist_stack_top() {
    return reinterpret_cast<std::uintptr_t>(s_bsp_df_ist_stack + DF_IST_STACK_SIZE) & ~15ULL;
}

std::uint64_t get_bsp_nmi_ist_stack_top() {
    return reinterpret_cast<std::uintptr_t>(s_bsp_nmi_ist_stack + NMI_IST_STACK_SIZE) & ~15ULL;
}

std::uint64_t get_bsp_mc_ist_stack_top() {
    return reinterpret_cast<std::uintptr_t>(s_bsp_mc_ist_stack + MC_IST_STACK_SIZE) & ~15ULL;
}

void register_ap_stacks(std::uint32_t cpu_id, std::uint64_t kernel_stack_top, const oz::x86_64::IstStacks& ist) {
    if (cpu_id == 0 || cpu_id >= oz::x86_64::MAX_CPUS) {
        oz::kernel_panic("register_ap_stacks: invalid cpu_id");
    }
    s_per_cpu_stacks[cpu_id].kernel_stack_top = kernel_stack_top & ~15ULL;
    s_per_cpu_stacks[cpu_id].ist = ist;
}

std::uint64_t get_cpu_kernel_stack_top(std::uint32_t cpu_id) {
    if (cpu_id == 0) {
        return get_bsp_kernel_stack_top();
    }
    if (cpu_id >= oz::x86_64::MAX_CPUS) {
        return 0;
    }
    return s_per_cpu_stacks[cpu_id].kernel_stack_top;
}

oz::x86_64::IstStacks get_cpu_ist_stacks(std::uint32_t cpu_id) {
    if (cpu_id == 0) {
        return {
            .df_stack_top = get_bsp_df_ist_stack_top(),
            .nmi_stack_top = get_bsp_nmi_ist_stack_top(),
            .mc_stack_top = get_bsp_mc_ist_stack_top(),
        };
    }
    if (cpu_id >= oz::x86_64::MAX_CPUS) {
        return {};
    }
    return s_per_cpu_stacks[cpu_id].ist;
}

void init_cpu_local_msrs(CpuLocal* cpu) {
    oz::x86_64::writeMSR(oz::x86_64::MSR_GS_BASE, reinterpret_cast<std::uint64_t>(cpu));
    oz::x86_64::writeMSR(oz::x86_64::MSR_KERNEL_GS_BASE, 0);
    oz::x86_64::writeMSR(oz::x86_64::MSR_FS_BASE, 0);
}

void save_user_context(Thread* prev) {
    if (!prev) {
        return;
    }
    prev->user_fs_base = oz::x86_64::readMSR(oz::x86_64::MSR_FS_BASE);
    prev->user_gs_base = oz::x86_64::readMSR(oz::x86_64::MSR_KERNEL_GS_BASE);
    oz::x86_64::fxsave64(&prev->fpu_state);
}

void restore_user_context(Thread* next) {
    if (!next) {
        return;
    }
    oz::x86_64::writeMSR(oz::x86_64::MSR_FS_BASE, next->user_fs_base);
    oz::x86_64::writeMSR(oz::x86_64::MSR_KERNEL_GS_BASE, next->user_gs_base);
    oz::x86_64::fxrstor64(&next->fpu_state);
}

void set_current_kernel_stack(std::uint64_t rsp0) {
    oz::x86_64::setKernelStackForCpu(get_cpu_local().cpu_id, rsp0);
}

void stop_cpu_timer() {
    oz::x86_64::stopLAPICTimer();
}

std::uint64_t read_cpu_timestamp() {
    return oz::x86_64::rdtsc();
}

void disable_interrupts() {
    __asm__ volatile("cli" ::: "memory");
}

void enable_interrupts_and_halt() {
    __asm__ volatile("sti; hlt" ::: "memory");
}

[[noreturn]] void halt_forever() {
    while (true) {
        __asm__ volatile("cli; hlt");
    }
}

} // namespace oz::arch
