#pragma once
#include "core/cap/Capability.hpp"
#include <cstdint>

namespace oz {

class Thread;
struct DeferredSchedNotify;

inline constexpr std::size_t MAX_NOTIF_PROPAGATION_HOPS = 16;

class Notification : public ObjectHeader {
private:
    std::uint64_t value_[2]{0, 0};
    Thread*       waiter_head_{nullptr};
    Thread*       waiter_tail_{nullptr};
    std::uint32_t recv_cap_count_{0};

    // CDT-participating parent binding slot (SendNotification)
    alignas(64) SendNotifSlot parent_cslot{};

public:
    Notification();
    ~Notification();

    // RecvNotification capability lifecycle tracking
    void on_recv_cap_created() { ++recv_cap_count_; }
    void on_recv_cap_destroyed();
    std::uint32_t recv_cap_count() const { return recv_cap_count_; }
    bool has_receivers() const { return recv_cap_count_ > 0; }

    void signal(std::uint64_t lo, std::uint64_t hi = 0, DeferredSchedNotify* deferred_notify = nullptr);
    void signal(NotifMask mask, DeferredSchedNotify* deferred_notify = nullptr) {
        signal(mask.lo, mask.hi, deferred_notify);
    }

    NotifMask poll();

    bool has_signals() const { return (value_[0] | value_[1]) != 0; }
    NotifMask get_and_clear_value() {
        NotifMask v{value_[0], value_[1]};
        value_[0] = 0;
        value_[1] = 0;
        return v;
    }

    // Waiter queue management
    void add_waiter(Thread* t);
    Thread* pop_waiter();
    bool remove_waiter(Thread* t);
    bool has_waiters() const { return waiter_head_ != nullptr; }

    // Hierarchical Radix-128 Notification methods
    Notification* get_parent() const {
        const auto* cap = parent_cslot.get();
        return cap ? cap->notification.get() : nullptr;
    }
    NotifMask get_parent_mask() const {
        const auto* cap = parent_cslot.get();
        return cap ? NotifMask{cap->mask[0], cap->mask[1]} : NotifMask{};
    }

    [[nodiscard]] int bind_parent(CapSlotPtr self_slot, CapSlotPtr parent_slot, NotifMask mask);
    int unbind_parent();

private:
    void cancel_all_waiters();
};

static_assert(alignof(Notification) >= 8, "Notification must be at least 8-byte aligned");
static_assert(!__is_polymorphic(Notification), "Notification must be non-polymorphic");

} // namespace oz
