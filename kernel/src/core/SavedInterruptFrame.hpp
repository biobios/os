#pragma once
#include <cstdint>

namespace oz {

class ExecutionContext;
class Thread;

struct SavedInterruptFrame {
    ExecutionContext* interrupted_context{nullptr}; // Interrupted context T (or inner handler H1)
    std::uint32_t lapic_remaining_ticks{0};         // T's remaining LAPIC timer ticks
    std::uint32_t lapic_initial_ticks{0};           // Initial LAPIC ticks configured for handler
    std::uint64_t entry_tsc{0};                     // TSC when IRQ entered
    std::uint8_t irq_vector{0};                     // IRQ vector number
    bool target_replaced{false};                    // True if ~Thread() redirected interrupted_context

    void clear() {
        interrupted_context = nullptr;
        lapic_remaining_ticks = 0;
        lapic_initial_ticks = 0;
        entry_tsc = 0;
        irq_vector = 0;
        target_replaced = false;
    }
};

extern Thread* g_current_irq_thread;

} // namespace oz
