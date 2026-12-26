#pragma once

#include <cstdint>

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
