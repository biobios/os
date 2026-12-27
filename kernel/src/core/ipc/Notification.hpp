#pragma once
#include "core/cap/Capability.hpp"
#include "core/ipc/DeferredSignalList.hpp"
#include "core/ipc/IntrusiveWaiterQueue.hpp"
#include <cstdint>

namespace oz {

class Thread;
struct DeferredSchedNotify;

inline constexpr std::size_t MAX_NOTIF_PROPAGATION_HOPS = 16;

class Notification : public ObjectHeader {
private:
    mutable Spinlock<LockClass::Notification> state_lock_{"notif_state"};
    std::uint64_t        value_[2]{0, 0};
    IntrusiveWaiterQueue waiters_{};

    // CDT-participating parent binding slot (SendNotification)
    alignas(64) SendNotifSlot parent_cslot{};

public:
    Notification();
    ~Notification();

    Spinlock<LockClass::Notification>& state_lock() const noexcept { return state_lock_; }

    void signal(std::uint64_t lo, std::uint64_t hi = 0,
                DeferredSchedNotify* deferred_notify = nullptr,
                DeferredSignalList* deferred_signals = nullptr);
    void signal(NotifMask mask,
                DeferredSchedNotify* deferred_notify = nullptr,
                DeferredSignalList* deferred_signals = nullptr) {
        signal(mask.lo, mask.hi, deferred_notify, deferred_signals);
    }

    NotifMask poll();

    bool has_signals_locked() const {
        return (value_[0] | value_[1]) != 0;
    }
    bool has_signals() const {
        SpinlockGuard g(state_lock_);
        return has_signals_locked();
    }
    NotifMask get_and_clear_value_locked() {
        NotifMask v{value_[0], value_[1]};
        value_[0] = 0;
        value_[1] = 0;
        return v;
    }
    NotifMask get_and_clear_value() {
        SpinlockGuard g(state_lock_);
        return get_and_clear_value_locked();
    }

    // Waiter queue management (locked variants assume caller holds state_lock_)
    void add_waiter_locked(Thread* t);
    Thread* pop_waiter_locked();
    bool remove_waiter_locked(Thread* t);
    bool has_waiters_locked() const { return waiters_.has_waiters(); }

    void add_waiter(Thread* t);
    Thread* pop_waiter();
    bool remove_waiter(Thread* t);
    bool has_waiters() const {
        SpinlockGuard g(state_lock_);
        return waiters_.has_waiters();
    }

    // Hierarchical Radix-128 Notification methods
    Notification* get_parent() const {
        SpinlockGuard g(state_lock_);
        const auto* cap = parent_cslot.get();
        return cap ? cap->notification.get() : nullptr;
    }
    NotifMask get_parent_mask() const {
        SpinlockGuard g(state_lock_);
        const auto* cap = parent_cslot.get();
        return cap ? NotifMask{cap->mask[0], cap->mask[1]} : NotifMask{};
    }

    [[nodiscard]] int bind_parent(CapSlot* parent_slot, NotifMask mask);
    int unbind_parent();
};

static_assert(alignof(Notification) >= 8, "Notification must be at least 8-byte aligned");
static_assert(!__is_polymorphic(Notification), "Notification must be non-polymorphic");

} // namespace oz
