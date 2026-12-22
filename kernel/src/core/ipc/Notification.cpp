#include "core/ipc/Notification.hpp"
#include "core/sched/Thread.hpp"
#include "core/cap/CapOperations.hpp"

namespace oz {

Notification::Notification()
    : ObjectHeader(KernelObjectKind::Notification) {}

Notification::~Notification() {
    parent_cslot.reset();
    cancel_all_waiters();
}

void Notification::cancel_all_waiters() {
    while (Thread* t = pop_waiter()) {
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

int Notification::bind_parent(CapSlotPtr self_slot, CapSlotPtr parent_slot, NotifMask mask) {
    if (!self_slot || !parent_slot || parent_slot->is_null()) {
        return static_cast<int>(SYS_ERR_INVALID);
    }
    if (parent_slot->type() != CapType::SendNotification) {
        return static_cast<int>(SYS_ERR_INVALID_TYPE);
    }
    auto pcap = TypedCap<SendNotificationData>::from(parent_slot);
    Notification* parent = pcap ? pcap->notification.get() : nullptr;
    if (!parent || mask.is_zero()) {
        return static_cast<int>(SYS_ERR_INVALID);
    }

    // Pin owner and parent via stack CapSlots while releasing existing parent_cslot
    CapSlot self_pin;
    CapSlot parent_pin;
    cap_derive_temp(self_slot, &self_pin);
    cap_derive_temp(parent_slot, &parent_pin);

    parent_cslot.reset();

    int err = 0;
    if (self_pin.is_null() || parent_pin.is_null() ||
        !cap_bind_slot(&parent_cslot, &parent_pin, mask)) {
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
