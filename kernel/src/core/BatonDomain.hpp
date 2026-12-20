#pragma once
#include <cstdint>

namespace oz {

class Baton;
class IRQHandler;

struct BatonDomain {
    Baton*        root_baton{nullptr};     // base: init root_baton / IRQ: &irq->virtual_baton
    Baton*        cartesian_root{nullptr}; // Cartesian tree root (min effective remaining)
    Baton*        running_baton{nullptr};  // Active leaf baton in this domain
    BatonDomain*  prev_domain{nullptr};    // Preempted lower domain (CPU-local LIFO stack)
    IRQHandler*   owner_irq{nullptr};      // nullptr: base domain / non-null: IRQ domain
    std::uint64_t fractional_tsc{0};       // Sub-1us TSC remainder (No Time Theft & drift prevention)

    void reset_runtime_state() {
        prev_domain    = nullptr;
        cartesian_root = nullptr;
        running_baton  = nullptr;
        fractional_tsc = 0;
    }

    void push_leaf(Baton* caller_b, Baton* child);
    Baton* pop_leaf(Baton* leaf, bool orphan_thread = false);
};

} // namespace oz
