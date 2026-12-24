#include "core/ipc/Notification.hpp"
#include "core/sched/Thread.hpp"

namespace oz {

Notification::Notification()
    : ObjectHeader(KernelObjectKind::Notification) {}

Notification::~Notification() {
    parent_cslot.reset();
    if (has_waiters()) {
        kernel_panic("Notification::~Notification: destroyed with active waiters");
    }
}

void Notification::cancel_all_waiters() {
    while (Thread* t = pop_waiter()) {
        t->ipc_wait_cslot.reset();
        set_invocation_result_words(t, static_cast<std::uint64_t>(SYS_ERR_CANCELLED), 0, 0);
        oz::unblock_thread(t);
    }
}

void Notification::on_recv_cap_destroyed() {
    if (recv_cap_count_ > 0) {
        --recv_cap_count_;
    }
    if (recv_cap_count_ == 0) {
        value_[0] = 0;
        value_[1] = 0;
        cancel_all_waiters();
    }
}

int Notification::bind_parent(CapSlot* self_slot, CapSlot* parent_slot, NotifMask mask) {
    if (!self_slot || !parent_slot || parent_slot->is_null()) {
        return static_cast<int>(SYS_ERR_INVALID);
    }
    if (parent_slot->type() != CapType::SendNotification) {
        return static_cast<int>(SYS_ERR_INVALID_TYPE);
    }
    const auto* pcap = parent_slot->as<SendNotificationData>();
    Notification* parent = pcap ? pcap->notification.get() : nullptr;
    if (!parent || mask.is_zero()) {
        return static_cast<int>(SYS_ERR_INVALID);
    }

    // Pin owner and parent via stack CapSlots while releasing existing parent_cslot
    auto self_pin = self_slot->derive_unchecked();
    auto parent_pin = parent_slot->derive_unchecked();

    parent_cslot.reset();

    bool ok = false;
    if (self_pin && self_pin->is_valid() && parent_pin) {
        if (auto parent_ref = CapSlotRefOf<SendNotificationData>::try_from(*parent_pin)) {
            parent_cslot = SendNotificationData::create_bound_notif(*parent_ref, mask);
            ok = true;
        }
    }
    int err = 0;
    if (!ok) {
        err = static_cast<int>(SYS_ERR_INVALID);
    } else if (has_signals() && !has_waiters()) {
        parent->signal(mask.lo, mask.hi);
    }

    return err;
}

int Notification::unbind_parent() {
    parent_cslot.reset();
    return 0;
}

void Notification::signal(std::uint64_t lo, std::uint64_t hi, DeferredSchedNotify* deferred_notify) {
    Notification* cur = this;
    for (std::size_t hop = 0; hop <= MAX_NOTIF_PROPAGATION_HOPS; ++hop) {
        if (!cur || cur->recv_cap_count_ == 0 || (lo | hi) == 0) {
            break;
        }
        bool was_zero = (cur->value_[0] == 0 && cur->value_[1] == 0);
        cur->value_[0] |= lo;
        cur->value_[1] |= hi;

        if (Thread* waiter = cur->pop_waiter()) {
            const std::uint64_t d_lo = cur->value_[0];
            const std::uint64_t d_hi = cur->value_[1];
            cur->value_[0] = 0;
            cur->value_[1] = 0;
            waiter->ipc_wait_cslot.reset();
            set_invocation_result_words(waiter, 0, d_lo, d_hi);
            if (deferred_notify != nullptr) {
                SchedNode* target = resolve_notify_sched_node(waiter->get_active_sched());
                deferred_notify->target = target;
                deferred_notify->before = target ? target->dispatch_state() : SchedNodeDispatchState::Unready;
                oz::unblock_thread_raw(waiter);
            } else {
                oz::unblock_thread(waiter);
            }
            break;
        }

        if (!was_zero) {
            break;
        }

        const auto* pcap = cur->parent_cslot.get();
        if (!pcap || !pcap->notification) {
            break;
        }
        cur = pcap->notification.get();
        lo  = pcap->mask[0];
        hi  = pcap->mask[1];
    }
}

NotifMask Notification::poll() {
    return get_and_clear_value();
}

void Notification::add_waiter(Thread* t) {
    if (!t) return;
    t->blocking_notif = this;
    t->next_waiter = nullptr;
    if (waiter_tail_) {
        waiter_tail_->next_waiter = t;
        waiter_tail_ = t;
    } else {
        waiter_head_ = waiter_tail_ = t;
    }
}

Thread* Notification::pop_waiter() {
    if (!waiter_head_) return nullptr;
    Thread* t = waiter_head_;
    waiter_head_ = t->next_waiter;
    if (!waiter_head_) waiter_tail_ = nullptr;
    t->next_waiter = nullptr;
    t->blocking_notif = nullptr;
    return t;
}

bool Notification::remove_waiter(Thread* t) {
    if (!t) return false;
    if (!waiter_head_) return false;
    if (waiter_head_ == t) {
        waiter_head_ = t->next_waiter;
        if (!waiter_head_) waiter_tail_ = nullptr;
        t->next_waiter = nullptr;
        t->blocking_notif = nullptr;
        return true;
    }
    Thread* curr = waiter_head_;
    while (curr->next_waiter && curr->next_waiter != t) {
        curr = curr->next_waiter;
    }
    if (curr->next_waiter == t) {
        curr->next_waiter = t->next_waiter;
        if (waiter_tail_ == t) {
            waiter_tail_ = curr;
        }
        t->next_waiter = nullptr;
        t->blocking_notif = nullptr;
        return true;
    }
    return false;
}

} // namespace oz
