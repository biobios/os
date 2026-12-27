#include "core/ipc/Endpoint.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/sched/Thread.hpp"
#include "core/ipc/Notification.hpp"
#include "core/KernelUtils.hpp"

namespace oz {

Endpoint::Endpoint()
    : ObjectHeader(KernelObjectKind::Endpoint) {}

Endpoint::~Endpoint() {
    unbind_notification();
    if (has_recv_waiters()) {
        kernel_panic("Endpoint::~Endpoint: destroyed with active recv waiters");
    }
    if (has_send_waiters()) {
        kernel_panic("Endpoint::~Endpoint: destroyed with active send waiters");
    }
}

void Endpoint::signal_bound_notif() {
    DeferredSignalList deferred{};
    {
        SpinlockGuard g(state_lock_);
        collect_bound_notif_locked(deferred);
    }
    deferred.flush();
}

bool Endpoint::bind_notification(CapSlot* notif_slot, NotifMask mask) {
    DetachedCapSlot old_notif{};
    DeferredSignalList deferred{};
    bool ok = true;
    {
        ScopedLockSet<ByteSpinlock, 1> g_src(
            LockRank::Rank1_CapSlot, "ep_bind_notif_slot", 0,
            notif_slot ? &notif_slot->slot_lock() : nullptr);
        SpinlockGuard g(state_lock_);
        if (notif_slot && !notif_slot->is_null()) {
            auto src_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_slot);
            if (!src_ref || !(*src_ref)->notification) {
                return false;
            }
            if (!bound_notif_cslot.is_null()) {
                ByteSpinlockGuard g_old(
                    cdt_lock_for_slot(bound_notif_cslot.slot()),
                    LockRank::Rank6_Cdt, "ep_unbind_notif_cdt");
                bound_notif_cslot.detach_into(old_notif);
            }
            {
                ByteSpinlockGuard g_cdt(
                    (*src_ref)->notification->cdt_lock(),
                    LockRank::Rank6_Cdt, "ep_bind_notif_cdt");
                bound_notif_cslot = SendNotificationData::create_bound_notif(*src_ref, mask);
                if (bound_notif_cslot.is_null()) {
                    ok = false;
                }
            }
            if (ok && has_send_waiters_locked()) {
                collect_bound_notif_locked(deferred);
            }
        } else if (!bound_notif_cslot.is_null()) {
            ByteSpinlockGuard g_old(
                cdt_lock_for_slot(bound_notif_cslot.slot()),
                LockRank::Rank6_Cdt, "ep_unbind_notif_cdt");
            bound_notif_cslot.detach_into(old_notif);
        }
    }
    old_notif.reset();
    deferred.flush();
    return ok;
}

void Endpoint::unbind_notification() {
    DetachedCapSlot old_notif{};
    {
        SpinlockGuard g(state_lock_);
        if (!bound_notif_cslot.is_null()) {
            ByteSpinlockGuard g_cdt(cdt_lock_for_slot(bound_notif_cslot.slot()), LockRank::Rank6_Cdt, "ep_unbind_notif_cdt");
            bound_notif_cslot.detach_into(old_notif);
        }
    }
    old_notif.reset();
}

void Endpoint::add_recv_waiter_locked(Thread* thread) {
    if (!thread) return;
    thread->blocking_ep = this;
    recv_waiters_.push(thread);
}

Thread* Endpoint::pop_recv_waiter_locked() {
    Thread* t = recv_waiters_.pop();
    if (t) {
        t->blocking_ep = nullptr;
    }
    return t;
}

bool Endpoint::remove_recv_waiter_locked(Thread* thread) {
    const bool removed = recv_waiters_.remove(thread);
    if (removed) {
        thread->blocking_ep = nullptr;
    }
    return removed;
}

void Endpoint::add_recv_waiter(Thread* thread) {
    SpinlockGuard g(state_lock_);
    add_recv_waiter_locked(thread);
}

Thread* Endpoint::pop_recv_waiter() {
    SpinlockGuard g(state_lock_);
    return pop_recv_waiter_locked();
}

bool Endpoint::remove_recv_waiter(Thread* thread) {
    SpinlockGuard g(state_lock_);
    return remove_recv_waiter_locked(thread);
}

void Endpoint::add_send_waiter_locked(Thread* thread) {
    if (!thread) return;
    thread->blocking_ep = this;
    send_waiters_.push(thread);
}

Thread* Endpoint::pop_send_waiter_locked() {
    Thread* t = send_waiters_.pop();
    if (t) {
        t->blocking_ep = nullptr;
    }
    return t;
}

bool Endpoint::remove_send_waiter_locked(Thread* thread) {
    const bool removed = send_waiters_.remove(thread);
    if (removed) {
        thread->blocking_ep = nullptr;
    }
    return removed;
}

void Endpoint::add_send_waiter(Thread* thread) {
    SpinlockGuard g(state_lock_);
    add_send_waiter_locked(thread);
}

Thread* Endpoint::pop_send_waiter() {
    SpinlockGuard g(state_lock_);
    return pop_send_waiter_locked();
}

bool Endpoint::remove_send_waiter(Thread* thread) {
    SpinlockGuard g(state_lock_);
    return remove_send_waiter_locked(thread);
}

} // namespace oz
