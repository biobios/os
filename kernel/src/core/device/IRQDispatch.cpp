#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/sched/CartesianTree.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/KernelUtils.hpp"

namespace oz {

IRQHandler g_irq_handlers[256];

IRQHandler::~IRQHandler() {
    unregisterHandler();
    sched_cslot.reset();
    irq_notif_cslot.reset();
    virtual_sched.bound_notif_cslot.reset();
}

bool IRQHandler::setNotification(CapSlot* notif_slot, NotifMask mask) {
    irq_notif_cslot.reset();
    if (notif_slot != nullptr) {
        auto notif_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_slot);
        if (!notif_ref) {
            return false;
        }
        irq_notif_cslot = SendNotificationData::create_bound_notif(*notif_ref, mask);
    }
    return true;
}

bool IRQHandler::setBudgetNotif(CapSlot* notif_slot, NotifMask mask) {
    virtual_sched.bound_notif_cslot.reset();
    if (notif_slot != nullptr) {
        auto notif_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_slot);
        if (!notif_ref) {
            return false;
        }
        virtual_sched.bound_notif_cslot = SendNotificationData::create_bound_notif(*notif_ref, mask);
    }
    return true;
}

bool IRQHandler::bindSchedNode(CapSlot* sched_slot) {
    sched_cslot.reset();
    if (sched_slot != nullptr) {
        auto sched_ref = CapSlotRefOf<SchedNodeData>::try_from(sched_slot);
        if (!sched_ref) {
            return false;
        }
        sched_cslot = SchedNodeData::create_bound_irq_sched(*sched_ref, this);
    }
    return true;
}

SchedNode* IRQHandler::unlink_irq_callee() {
    SchedNode* s = virtual_sched.callee_sched;
    if (!s) {
        return nullptr;
    }
    if (!virtual_sched.callee_cslot.is_null() || !s->caller_cslot.is_null()) {
        kernel_panic("IRQHandler::unlink_irq_callee: unexpected bound delegation cslot on V_IRQ -> S");
    }

    const bool has_child = (s->callee_sched != nullptr);
    SchedNode* old_tail = domain.running_sched;
    SchedNode* split_sub = (domain.cartesian_root != nullptr)
                               ? cartesianSplitAt(domain.cartesian_root, s, 0)
                               : nullptr;

    virtual_sched.callee_sched = nullptr;
    s->caller_sched = nullptr;
    s->owner_domain = nullptr;

    if (has_child) {
        s->sub_min_sched = split_sub;
        s->tail_sched = old_tail;
        s->state = SchedNodeState::WAIT_START;
    } else {
        s->sub_min_sched = nullptr;
        s->tail_sched = nullptr;
        s->state = SchedNodeState::WAIT_START;
    }

    domain.running_sched = &virtual_sched;
    return s;
}

void IRQHandler::on_sched_cslot_released(IRQHandler* owner, SchedNode* target) {
    if (!owner || !target) {
        return;
    }
    if (!owner->is_domain_active() || owner->virtual_sched.get_callee() != target) {
        return;
    }

    Scheduler* sched = g_scheduler_ptr;
    if (!sched) {
        (void)owner->unlink_irq_callee();
        if (target->dispatch_state() == SchedNodeDispatchState::Ready) {
            target->signal_bound_notif();
        }
        return;
    }

    const bool is_current = (sched->current_domain == &owner->domain);
    if (is_current) {
        const std::uint64_t now = oz::x86_64::rdtsc();
        CpuLocal& cpu = get_cpu_local();
        Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                               ? cpu.current_thread
                               : (owner->domain.running_sched ? owner->domain.running_sched->thread : nullptr);
        (void)sched->chargeAndPause(charge_t, now);
        Thread* next = sched->finishAndPopIrqDomain(&owner->domain, target);
        sched->pending_destruction_decision = {next};
    } else {
        sched->finishPausedIrqDomain(&owner->domain, target);
    }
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
