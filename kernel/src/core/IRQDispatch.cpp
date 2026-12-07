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

void IRQHandler::setNotification(Capability* notif_slot, std::uint64_t badge, CNode* parent_cnode) {
    if (parent_cnode) parent_cnode->add_ref();
    if (!notif_cslot.is_null()) {
        cdt_remove_and_reparent(&notif_cslot);
    }
    if (notif_slot && !notif_slot->is_null()) {
        cap_bind_slot(&notif_cslot, notif_slot, BindingSlotKind::IrqNotif, this, badge, true);
    }
    if (parent_cnode) parent_cnode->release();
}

void IRQHandler::unregisterAndReset() {
    unregisterHandler();
    if (!notif_cslot.is_null()) {
        cdt_remove_and_reparent(&notif_cslot);
    }
    is_masked = true;
    pending = false;
    cap_ref_count_ = 0;

    bool in_irq_stack = (g_current_irq_baton == &virtual_baton);
    if (!in_irq_stack) {
        for (Baton* hb = g_current_irq_baton; hb != nullptr; hb = hb->prev_nested_irq_baton) {
            if (hb == &virtual_baton) {
                in_irq_stack = true;
                break;
            }
        }
    }

    if (virtual_baton.state == BatonState::RUNNING || virtual_root.call_next != nullptr || in_irq_stack) {
        Scheduler* sched = g_scheduler_ptr;
        if (g_current_irq_baton == &virtual_baton && sched) {
            sched->pending_destruction_decision = sched->demoteIrqOnBlockOrExit(&virtual_baton, true);
        } else {
            for (Baton* hb = g_current_irq_baton; hb != nullptr; hb = hb->prev_nested_irq_baton) {
                if (hb != &virtual_baton && hb->prev_nested_irq_baton == &virtual_baton) {
                    hb->saved_frame.interrupted_context = virtual_baton.saved_frame.interrupted_context;
                    hb->saved_frame.lapic_remaining_ticks = virtual_baton.saved_frame.lapic_remaining_ticks;
                    hb->saved_frame.entry_tsc = virtual_baton.saved_frame.entry_tsc;
                    hb->saved_frame.target_replaced = virtual_baton.saved_frame.target_replaced;
                    break;
                }
            }
            if (sched) {
                sched->unlinkIrqBatonFromStack(&virtual_baton);
            } else {
                virtual_baton.prev_nested_irq_baton = nullptr;
            }
            virtual_baton.saved_frame.clear();
            if (virtual_root.call_next != nullptr) {
                cut_call_chain_after(&virtual_root, nullptr, nullptr);
            }
        }
    }

    inflight_handler = nullptr;
    virtual_baton.remaining = 0;
    virtual_baton.quantum = 0;
    virtual_baton.lazy_delta = 0;
    virtual_baton.thread = nullptr;
    virtual_baton.state = BatonState::IDLE;
    virtual_root.call_next = nullptr;
    virtual_root.call_root = nullptr;
    cdt_revoke_children(&ep_cap_root);
}

namespace irq {

static IRQHandler* dispatch_table[256] = {};
static void (*unblock_fn)(Thread*) = nullptr;

void registerHandler(std::uint8_t vector, IRQHandler* handler) {
    if (dispatch_table[vector] == nullptr) {
        dispatch_table[vector] = handler;
    }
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
