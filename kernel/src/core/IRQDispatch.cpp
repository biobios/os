#include "core/IRQDispatch.hpp"
#include "core/IRQHandler.hpp"
#include "core/Scheduler.hpp"
#include "core/KernelUtils.hpp"
#include "core/CapOperations.hpp"

namespace oz {

IRQHandler g_irq_handlers[256];

IRQHandler::~IRQHandler() {
    unregisterHandler();
    inflight_handler = nullptr;
    if (!notif_cslot.is_null()) {
        cdt_remove_and_reparent(&notif_cslot);
    }
}

bool IRQHandler::setNotification(Capability* notif_slot, std::uint64_t badge, CNode* parent_cnode) {
    if (parent_cnode) parent_cnode->add_ref();
    if (!notif_cslot.is_null()) {
        cdt_remove_and_reparent(&notif_cslot);
    }
    bool ok = true;
    if (notif_slot != nullptr) {
        ok = !notif_slot->is_null() &&
             cap_bind_slot(&notif_cslot, notif_slot, BindingSlotKind::IrqNotif, this, badge, true);
    }
    if (parent_cnode) parent_cnode->release();
    return ok;
}

void IRQHandler::unregisterAndReset() {
    unregisterHandler();
    if (!notif_cslot.is_null()) {
        cdt_remove_and_reparent(&notif_cslot);
    }
    mask();
    pending = false;
    cap_ref_count_ = 0;

    Scheduler* sched = g_scheduler_ptr;
    if (is_domain_active() && sched) {
        if (sched->current_domain == &domain) {
            std::uint64_t now = oz::x86_64::rdtsc();
            CpuLocal& cpu = get_cpu_local();
            Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                   ? cpu.current_thread
                                   : virtual_baton.thread;
            sched->chargeActiveChain(charge_t, now);
            if (charge_t) {
                charge_t->last_switched_in = 0;
            }
            if (virtual_baton.callee_baton != nullptr) {
                sched->detachIrqRootSubchain(&domain, SchedReason::ORPHANED, 0);
            } else {
                cartesianPopLeaf(domain.cartesian_root, &virtual_baton);
                virtual_baton.owner_domain = nullptr;
                virtual_baton.caller_baton = nullptr;
                virtual_baton.callee_baton = nullptr;
                virtual_baton.thread = nullptr;
                virtual_baton.state = BatonState::IDLE;
                domain.running_baton = nullptr;
            }
            Thread* next = sched->finishAndPopIrqDomain(&domain, false, now);
            sched->pending_destruction_decision = {next};
        } else {
            if (virtual_baton.callee_baton != nullptr) {
                sched->detachIrqRootSubchain(&domain, SchedReason::ORPHANED, 0);
            } else {
                cartesianPopLeaf(domain.cartesian_root, &virtual_baton);
                virtual_baton.owner_domain = nullptr;
                virtual_baton.caller_baton = nullptr;
                virtual_baton.callee_baton = nullptr;
                virtual_baton.thread = nullptr;
                virtual_baton.state = BatonState::IDLE;
                domain.running_baton = nullptr;
            }
            if (virtual_root.call_next != nullptr) {
                cut_call_chain_after(&virtual_root, nullptr, nullptr);
            }
            sched->unlinkPausedDomain(&domain);
        }
    } else if (virtual_root.call_next != nullptr) {
        cut_call_chain_after(&virtual_root, nullptr, nullptr);
    }

    inflight_handler = nullptr;
    virtual_baton.remaining = 0;
    virtual_baton.quantum = 0;
    virtual_baton.resetCartesian();
    virtual_baton.owner_domain = nullptr;
    virtual_baton.caller_baton = nullptr;
    virtual_baton.callee_baton = nullptr;
    virtual_baton.tail_baton = nullptr;
    virtual_baton.sub_min_baton = nullptr;
    virtual_baton.thread = nullptr;
    virtual_baton.state = BatonState::IDLE;
    domain.prev_domain = nullptr;
    domain.cartesian_root = nullptr;
    domain.running_baton = nullptr;
    domain.fractional_tsc = 0;
    domain.root_baton = &virtual_baton;
    domain.owner_irq = this;
    virtual_root.call_next = nullptr;
    virtual_root.call_root = nullptr;
    cdt_revoke_children(&ep_cap_root);
}

namespace irq {

static IRQHandler* dispatch_table[256] = {};
static void (*unblock_fn)(Thread*) = nullptr;

bool registerHandler(std::uint8_t vector, IRQHandler* handler) {
    if (!isValidUserVector(vector) || handler == nullptr || dispatch_table[vector] != nullptr) {
        return false;
    }
    dispatch_table[vector] = handler;
    return true;
}

bool unregisterHandler(std::uint8_t vector, IRQHandler* handler) {
    if (dispatch_table[vector] == handler) {
        dispatch_table[vector] = nullptr;
        return true;
    }
    return false;
}

IRQHandler* getHandler(std::uint8_t vector) {
    return dispatch_table[vector];
}

void setUnblockFn(void (*fn)(Thread*)) {
    unblock_fn = fn;
}

void (*getUnblockFn())(Thread*) {
    return unblock_fn;
}

} // namespace irq
} // namespace oz
