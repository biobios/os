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
    std::optional<CapSlot> notif_pin;
    if (notif_slot) {
        notif_pin = notif_slot->derive_unchecked();
    }
    irq_notif_cslot.reset();
    bool ok = true;
    if (notif_slot != nullptr) {
        ok = false;
        if (notif_pin) {
            if (auto notif_ref = CapSlotRefOf<SendNotificationData>::try_from(*notif_pin)) {
                irq_notif_cslot = SendNotificationData::create_bound_notif(*notif_ref, mask);
                ok = true;
            }
        }
    }
    return ok;
}

bool IRQHandler::setBudgetNotif(CapSlot* notif_slot, NotifMask mask) {
    std::optional<CapSlot> notif_pin;
    if (notif_slot) {
        notif_pin = notif_slot->derive_unchecked();
    }
    virtual_sched.bound_notif_cslot.reset();
    bool ok = true;
    if (notif_slot != nullptr) {
        ok = false;
        if (notif_pin) {
            if (auto notif_ref = CapSlotRefOf<SendNotificationData>::try_from(*notif_pin)) {
                virtual_sched.bound_notif_cslot = SendNotificationData::create_bound_notif(*notif_ref, mask);
                ok = true;
            }
        }
    }
    return ok;
}

bool IRQHandler::bindSchedNode(CapSlot* sched_slot) {
    std::optional<CapSlot> sched_pin;
    if (sched_slot) {
        sched_pin = sched_slot->derive_unchecked();
    }
    sched_cslot.reset();
    bool ok = true;
    if (sched_slot != nullptr) {
        ok = false;
        if (sched_pin) {
            if (auto sched_ref = CapSlotRefOf<SchedNodeData>::try_from(*sched_pin)) {
                sched_cslot = SchedNodeData::create_bound_irq_sched(*sched_ref, this);
                ok = true;
            }
        }
    }
    return ok;
}

SchedNode* IRQHandler::unlink_irq_callee() {
    SchedNode* s = virtual_sched.callee_sched;
    if (!s) {
        return nullptr;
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

void IRQHandler::unregisterAndReset() {
    unregisterHandler();
    mask();
    per_irq_limit_us = 0;
    cap_ref_count_ = 0;
    irq_notif_cslot.reset();
    // Reset exhaustion notification BEFORE detaching any active domain so destruction never fires it.
    virtual_sched.bound_notif_cslot.reset();
    sched_cslot.reset();

    Scheduler* sched = g_scheduler_ptr;
    if (is_domain_active() && sched) {
        const bool is_current = (sched->current_domain == &domain);
        if (is_current) {
            const std::uint64_t now = oz::x86_64::rdtsc();
            CpuLocal& cpu = get_cpu_local();
            Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                   ? cpu.current_thread
                                   : (domain.running_sched ? domain.running_sched->thread : nullptr);
            (void)sched->chargeAndPause(charge_t, now);
            Thread* next = sched->finishAndPopIrqDomain(&domain, nullptr);
            sched->pending_destruction_decision = {next};
        } else {
            sched->finishPausedIrqDomain(&domain, nullptr);
        }
    }

    virtual_sched.reset_to_wait_start(/*clear_remaining=*/true);
    domain.reset_runtime_state();
    domain.root_sched = &virtual_sched;
    domain.owner_irq = this;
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
