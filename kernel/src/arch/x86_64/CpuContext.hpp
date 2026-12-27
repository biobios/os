#pragma once

#include <cstdint>
#include "hardware/x86_64.hpp"

namespace oz {

struct CpuLocal;
class Thread;

namespace arch {

inline CpuLocal* read_cpu_local_ptr() {
    CpuLocal* ptr;
    __asm__ volatile("movq %%gs:32, %0" : "=r"(ptr));
    return ptr;
}

std::uint64_t get_bsp_kernel_stack_top();
std::uint64_t get_bsp_df_ist_stack_top();
std::uint64_t get_bsp_nmi_ist_stack_top();
std::uint64_t get_bsp_mc_ist_stack_top();

void register_ap_stacks(std::uint32_t cpu_id, std::uint64_t kernel_stack_top, const oz::x86_64::IstStacks& ist);
std::uint64_t get_cpu_kernel_stack_top(std::uint32_t cpu_id);
oz::x86_64::IstStacks get_cpu_ist_stacks(std::uint32_t cpu_id);

void init_cpu_local_msrs(CpuLocal* cpu);
void save_user_context(Thread* prev);
void restore_user_context(Thread* next);
void set_current_kernel_stack(std::uint64_t rsp0);
void stop_cpu_timer();
std::uint64_t read_cpu_timestamp();
void disable_interrupts();
void enable_interrupts_and_halt();
[[noreturn]] void halt_forever();

} // namespace arch
} // namespace oz
