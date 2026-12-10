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
};

} // namespace oz
