#include "core/ipc/Notification.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/sched/Thread.hpp"

namespace oz {

void DeferredSignalList::flush() noexcept {
    ASSERT_NO_LOCKS_HELD();
    constexpr std::size_t MAX_FLUSH_ITERS = 128;
    Entry entry{};
    for (std::size_t i = 0; i < MAX_FLUSH_ITERS && pop_front(entry); ++i) {
        if (entry.notif && entry.mask.non_zero()) {
            entry.notif->signal(entry.mask.lo, entry.mask.hi, nullptr, this);
        }
        entry.notif.reset();
        entry.mask = {};
    }
    ASSERT_NO_LOCKS_HELD();
}

Notification::Notification()
    : ObjectHeader(KernelObjectKind::Notification) {}

Notification::~Notification() {
    parent_cslot.reset();
    if (has_waiters()) {
        kernel_panic("Notification::~Notification: destroyed with active waiters");
    }
}

int Notification::bind_parent(CapSlot* parent_slot, NotifMask mask) {
    if (!parent_slot || mask.is_zero()) {
        return static_cast<int>(SYS_ERR_INVALID);
    }

    DetachedCapSlot old_parent{};
    DeferredSignalList deferred{};
    int err = 0;
    {
        SpinlockGuard g_src(parent_slot->slot_lock(), "notif_bind_parent_slot");
        if (parent_slot->is_null()) {
            return static_cast<int>(SYS_ERR_INVALID);
        }
        if (parent_slot->type() != CapType::SendNotification) {
            return static_cast<int>(SYS_ERR_INVALID_TYPE);
        }
        auto parent_ref = CapSlotRefOf<SendNotificationData>::try_from(parent_slot);
        Notification* parent = parent_ref ? (*parent_ref)->notification.get() : nullptr;
        if (!parent) {
            return static_cast<int>(SYS_ERR_INVALID);
        }

        SpinlockGuard g(state_lock_);
        if (!parent_cslot.is_null()) {
            SpinlockGuard g_old(cdt_lock_for_slot(parent_cslot.slot()), "notif_unbind_parent_cdt");
            parent_cslot.detach_into(old_parent);
        }
        {
            SpinlockGuard g_cdt(parent->cdt_lock(), "notif_bind_parent_cdt");
            parent_cslot = SendNotificationData::create_bound_notif(*parent_ref, mask);
            if (parent_cslot.is_null()) {
                err = static_cast<int>(SYS_ERR_INVALID);
            }
        }
        if (err == 0 && (value_[0] | value_[1]) != 0 && !waiters_.has_waiters()) {
            (void)deferred.push(ref_from_this(parent), mask);
        }
    }
    old_parent.reset();
    deferred.flush();
    return err;
}

int Notification::unbind_parent() {
    DetachedCapSlot old_parent{};
    {
        SpinlockGuard g(state_lock_);
        if (!parent_cslot.is_null()) {
            SpinlockGuard g_cdt(cdt_lock_for_slot(parent_cslot.slot()), "notif_unbind_parent_cdt");
            parent_cslot.detach_into(old_parent);
        }
    }
    old_parent.reset();
    return 0;
}

void Notification::signal(std::uint64_t lo, std::uint64_t hi,
                          DeferredSchedNotify* deferred_notify,
                          DeferredSignalList* deferred_signals) {
    // Hop-by-hop Rank 3 locking avoids recursive lock on cyclic Notification graphs (A -> B -> A).
    RefPtr<Notification> cur_ref = ref_from_this(this);
    DeferredSignalList local_deferred{};
    DeferredSignalList* out_deferred = deferred_signals ? deferred_signals : &local_deferred;

    for (std::size_t hop = 0; hop <= MAX_NOTIF_PROPAGATION_HOPS; ++hop) {
        if (!cur_ref || (lo | hi) == 0) {
            break;
        }
        RefPtr<Notification> next_ref{};
        RefPtr<Thread> waiter_pin{};
        RefPtr<SchedNode> wake_sched_pin{};
        DetachedCapSlot old_wait_cslot{};
        bool woke_waiter = false;

        {
            SpinlockGuard g_n(cur_ref->state_lock_);
            const bool was_zero = (cur_ref->value_[0] == 0 && cur_ref->value_[1] == 0);
            cur_ref->value_[0] |= lo;
            cur_ref->value_[1] |= hi;

            if (Thread* waiter = cur_ref->pop_waiter_locked()) {
                woke_waiter = true;
                waiter_pin = (waiter->get_ref_count() > 0) ? ref_from_this(waiter) : RefPtr<Thread>{};
                const std::uint64_t d_lo = cur_ref->value_[0];
                const std::uint64_t d_hi = cur_ref->value_[1];
                cur_ref->value_[0] = 0;
                cur_ref->value_[1] = 0;
                {
                    SpinlockGuard g_t(waiter->state_lock());
                    if (!waiter->ipc_wait_cslot.is_null()) {
                        SpinlockGuard g_cdt(cur_ref->cdt_lock(), "notif_wake_waiter_cdt");
                        waiter->ipc_wait_cslot.detach_into(old_wait_cslot);
                    }
                    set_invocation_result_words(waiter, 0, d_lo, d_hi);
                    oz::unblock_thread_raw(waiter);
                }
            } else if (!was_zero) {
                break;
            } else {
                const auto* pcap = cur_ref->parent_cslot.get();
                if (!pcap || !pcap->notification) {
                    break;
                }
                next_ref = pcap->notification;
                lo = pcap->mask[0];
                hi = pcap->mask[1];
            }
        }

        if (woke_waiter) {
            old_wait_cslot.reset();
            if (waiter_pin) {
                SchedNode* active_s = nullptr;
                {
                    SpinlockGuard g_t(waiter_pin->state_lock());
                    active_s = waiter_pin->get_active_sched();
                    if (active_s && active_s->get_ref_count() > 0) {
                        wake_sched_pin = ref_from_this(active_s);
                    }
                }
                if (wake_sched_pin) {
                    SchedNode* notify_target = resolve_notify_sched_node(wake_sched_pin.get());
                    if (deferred_notify != nullptr) {
                        deferred_notify->target = notify_target;
                        deferred_notify->before = SchedNodeDispatchState::Unready;
                    } else if (notify_target != nullptr) {
                        RefPtr<SchedNode> target_pin = (notify_target->get_ref_count() > 0)
                            ? ref_from_this(notify_target)
                            : RefPtr<SchedNode>{};
                        if (target_pin) {
                            bool notify_ready = false;
                            {
                                SpinlockGuard g_s(target_pin->state_lock());
                                if (target_pin->dispatch_state() == SchedNodeDispatchState::Ready) {
                                    target_pin->collect_bound_notif_locked(*out_deferred);
                                    notify_ready = true;
                                }
                            }
                            if (notify_ready) {
                                wake_idle_cpu_for_root_sched(target_pin.get());
                            }
                        }
                    }
                }
            }
            break;
        }
        cur_ref = std::move(next_ref);
    }

    if (deferred_signals == nullptr) {
        local_deferred.flush();
    }
}

NotifMask Notification::poll() {
    return get_and_clear_value();
}

void Notification::add_waiter_locked(Thread* t) {
    if (!t) return;
    t->blocking_notif = this;
    waiters_.push(t);
}

Thread* Notification::pop_waiter_locked() {
    Thread* t = waiters_.pop();
    if (t) {
        t->blocking_notif = nullptr;
    }
    return t;
}

bool Notification::remove_waiter_locked(Thread* t) {
    const bool removed = waiters_.remove(t);
    if (removed) {
        t->blocking_notif = nullptr;
    }
    return removed;
}

void Notification::add_waiter(Thread* t) {
    SpinlockGuard g(state_lock_);
    add_waiter_locked(t);
}

Thread* Notification::pop_waiter() {
    SpinlockGuard g(state_lock_);
    return pop_waiter_locked();
}

bool Notification::remove_waiter(Thread* t) {
    SpinlockGuard g(state_lock_);
    return remove_waiter_locked(t);
}

} // namespace oz
