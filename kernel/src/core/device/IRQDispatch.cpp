#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/KernelUtils.hpp"

namespace oz {

// SMP classification: static backing array; per-IRQHandler mutable state is protected by Rank 2 object lock (Issue 0140).
IRQHandler g_irq_handlers[256];

IRQHandler::~IRQHandler() {
    unregisterHandler();
    sched_cslot.reset();
    irq_notif_cslot.reset();
    virtual_sched.bound_notif_cslot.reset();
}

bool IRQHandler::setNotification(CapSlot* notif_slot, NotifMask mask) {
    return rebind_cslot<SendNotificationData>(
        irq_notif_cslot, notif_slot, &SendNotificationData::create_bound_notif, mask);
}

bool IRQHandler::setBudgetNotif(CapSlot* notif_slot, NotifMask mask) {
    return rebind_cslot<SendNotificationData>(
        virtual_sched.bound_notif_cslot, notif_slot, &SendNotificationData::create_bound_notif, mask);
}

bool IRQHandler::bindSchedNode(CapSlot* sched_slot) {
    return rebind_cslot<SchedNodeData>(
        sched_cslot, sched_slot, &SchedNodeData::create_bound_irq_sched, this);
}

SchedNode* IRQHandler::unlink_irq_callee() {
    SchedNode* s = virtual_sched.callee_sched;
    if (!s) {
        return nullptr;
    }
    if (!virtual_sched.callee_cslot.is_null() || !s->caller_cslot.is_null()) {
        kernel_panic("IRQHandler::unlink_irq_callee: unexpected bound delegation cslot on V_IRQ -> S");
    }

    SchedNode* unlinked = virtual_sched.detachCalleeFromTree(domain.cartesian_root, domain.running_sched);
    domain.running_sched = &virtual_sched;
    return unlinked;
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

    const bool is_current = (sched->currentDomain() == &owner->domain);
    if (is_current) {
        const std::uint64_t now = oz::x86_64::rdtsc();
        CpuLocal& cpu = get_cpu_local();
        Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                               ? cpu.current_thread
                               : (owner->domain.running_sched ? owner->domain.running_sched->get_effective_thread() : nullptr);
        (void)sched->chargeAndPause(charge_t, now);
        Thread* next = sched->finishAndPopIrqDomain(&owner->domain, target);
        sched->setPendingDestructionDecision({next});
    } else {
        sched->finishPausedIrqDomain(&owner->domain, target);
    }
}

namespace irq {

// SMP classification:
// - dispatch_table: runtime-mutable (register/unregister synchronized via Rank 2 lock in Issue 0140).
// - unblock_fn: post-boot read-only (set once during Kernel::initSyscallAndStubs()).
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
