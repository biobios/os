#pragma once
#include "core/cap/RefPtr.hpp"
#include <cstdint>

namespace oz {

class SchedNode;
class IRQHandler;

struct SchedDomain {
    SchedNode*    root_sched{nullptr};     // base: init root_sched / IRQ: &irq->virtual_sched
    SchedNode*    cartesian_root{nullptr}; // Cartesian tree root (min effective remaining)
    SchedNode*    running_sched{nullptr};  // Active leaf SchedNode in this domain
    SchedDomain*  prev_domain{nullptr};    // Preempted lower domain (CPU-local LIFO stack)
    IRQHandler*   owner_irq{nullptr};      // nullptr: base domain / non-null: IRQ domain
    std::uint64_t fractional_tsc{0};       // Sub-1us TSC remainder (No Time Theft & drift prevention)

    void reset_runtime_state() {
        prev_domain    = nullptr;
        cartesian_root = nullptr;
        running_sched  = nullptr;
        fractional_tsc = 0;
    }

    void push_leaf(SchedNode* caller_s, SchedNode* child);
    RefPtr<SchedNode> pop_leaf(SchedNode* leaf, bool orphan_thread = false);
};

} // namespace oz
