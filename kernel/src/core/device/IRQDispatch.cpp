#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/KernelUtils.hpp"
#include <atomic>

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
    DetachedCapSlot old_slot{};
    bool ok = true;
    {
        ScopedLockSet<ByteSpinlock, 1> g_src(
            LockRank::Rank1_CapSlot, "irq_set_notif_slot", 0,
            notif_slot ? &notif_slot->slot_lock() : nullptr);
        if (notif_slot && !notif_slot->is_null()) {
            auto src_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_slot);
            if (!src_ref || !(*src_ref)->notification) {
                return false;
            }
            SpinlockGuard g(state_lock_);
            if (!irq_notif_cslot.is_null()) {
                ByteSpinlockGuard g_old(
                    cdt_lock_for_slot(irq_notif_cslot.slot()), LockRank::Rank6_Cdt, "irq_unbind_notif_cdt");
                irq_notif_cslot.detach_into(old_slot);
            }
            ByteSpinlockGuard g_cdt(
                (*src_ref)->notification->cdt_lock(), LockRank::Rank6_Cdt, "irq_bind_notif_cdt");
            irq_notif_cslot = SendNotificationData::create_bound_notif(*src_ref, mask);
            if (irq_notif_cslot.is_null()) {
                ok = false;
            }
        } else {
            SpinlockGuard g(state_lock_);
            if (!irq_notif_cslot.is_null()) {
                ByteSpinlockGuard g_old(
                    cdt_lock_for_slot(irq_notif_cslot.slot()), LockRank::Rank6_Cdt, "irq_unbind_notif_cdt");
                irq_notif_cslot.detach_into(old_slot);
            }
        }
    }
    old_slot.reset();
    return ok;
}

bool IRQHandler::setBudgetNotif(CapSlot* notif_slot, NotifMask mask) {
    DetachedCapSlot old_slot{};
    bool ok = true;
    {
        ScopedLockSet<ByteSpinlock, 1> g_src(
            LockRank::Rank1_CapSlot, "irq_set_bnotif_slot", 0,
            notif_slot ? &notif_slot->slot_lock() : nullptr);
        if (notif_slot && !notif_slot->is_null()) {
            auto src_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_slot);
            if (!src_ref || !(*src_ref)->notification) {
                return false;
            }
            SpinlockGuard g(state_lock_);
            SpinlockGuard g_vs(virtual_sched.state_lock());
            if (!virtual_sched.bound_notif_cslot.is_null()) {
                ByteSpinlockGuard g_old(
                    cdt_lock_for_slot(virtual_sched.bound_notif_cslot.slot()), LockRank::Rank6_Cdt, "irq_unbind_bnotif_cdt");
                virtual_sched.bound_notif_cslot.detach_into(old_slot);
            }
            ByteSpinlockGuard g_cdt(
                (*src_ref)->notification->cdt_lock(), LockRank::Rank6_Cdt, "irq_bind_bnotif_cdt");
            virtual_sched.bound_notif_cslot = SendNotificationData::create_bound_notif(*src_ref, mask);
            if (virtual_sched.bound_notif_cslot.is_null()) {
                ok = false;
            }
        } else {
            SpinlockGuard g(state_lock_);
            SpinlockGuard g_vs(virtual_sched.state_lock());
            if (!virtual_sched.bound_notif_cslot.is_null()) {
                ByteSpinlockGuard g_old(
                    cdt_lock_for_slot(virtual_sched.bound_notif_cslot.slot()), LockRank::Rank6_Cdt, "irq_unbind_bnotif_cdt");
                virtual_sched.bound_notif_cslot.detach_into(old_slot);
            }
        }
    }
    old_slot.reset();
    return ok;
}

bool IRQHandler::bindSchedNode(CapSlot* sched_slot) {
    DetachedCapSlot old_slot{};
    bool ok = true;
    {
        ScopedLockSet<ByteSpinlock, 1> g_src(
            LockRank::Rank1_CapSlot, "irq_bind_sched_slot", 0,
            sched_slot ? &sched_slot->slot_lock() : nullptr);
        if (sched_slot && !sched_slot->is_null()) {
            auto src_ref = CapSlotRefOf<SchedNodeData>::try_from(sched_slot);
            if (!src_ref || !(*src_ref)->sched_node) {
                return false;
            }
            SpinlockGuard g(state_lock_);
            if (!sched_cslot.is_null()) {
                ByteSpinlockGuard g_old(
                    cdt_lock_for_slot(sched_cslot.slot()), LockRank::Rank6_Cdt, "irq_unbind_sched_cdt");
                sched_cslot.detach_into(old_slot);
            }
            ByteSpinlockGuard g_cdt(
                (*src_ref)->sched_node->cdt_lock(), LockRank::Rank6_Cdt, "irq_bind_sched_cdt");
            sched_cslot = SchedNodeData::create_bound_irq_sched(*src_ref, this);
            if (sched_cslot.is_null()) {
                ok = false;
            }
        } else {
            SpinlockGuard g(state_lock_);
            if (!sched_cslot.is_null()) {
                ByteSpinlockGuard g_old(
                    cdt_lock_for_slot(sched_cslot.slot()), LockRank::Rank6_Cdt, "irq_unbind_sched_cdt");
                sched_cslot.detach_into(old_slot);
            }
        }
    }
    old_slot.reset();
    return ok;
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
// - dispatch_table: atomic table (register/unregister synchronized via CAS + Rank 2 lock in Issue 0140).
// - unblock_fn: post-boot read-only (set once during Kernel::initSyscallAndStubs()).
static std::atomic<IRQHandler*> dispatch_table[256] = {};
static void (*unblock_fn)(Thread*) = nullptr;

bool registerHandler(std::uint8_t vector, IRQHandler* handler) {
    if (!isValidUserVector(vector) || handler == nullptr) {
        return false;
    }
    IRQHandler* expected = nullptr;
    return dispatch_table[vector].compare_exchange_strong(
        expected, handler, std::impl::memory_order::acq_rel, std::impl::memory_order::relaxed);
}

bool unregisterHandler(std::uint8_t vector, IRQHandler* handler) {
    IRQHandler* expected = handler;
    return dispatch_table[vector].compare_exchange_strong(
        expected, nullptr, std::impl::memory_order::acq_rel, std::impl::memory_order::relaxed);
}

IRQHandler* getHandler(std::uint8_t vector) {
    return dispatch_table[vector].load(std::impl::memory_order::acquire);
}

void setUnblockFn(void (*fn)(Thread*)) {
    unblock_fn = fn;
}

void (*getUnblockFn())(Thread*) {
    return unblock_fn;
}

} // namespace irq
} // namespace oz
