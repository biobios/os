#pragma once
#include "core/cap/Capability.hpp"
#include <cstdint>

namespace oz {

class Thread;

inline constexpr std::size_t MAX_NOTIF_PROPAGATION_HOPS = 16;

class Notification : public ObjectHeader {
private:
    std::uint64_t value_[2]{0, 0};
    Thread*       waiter_head_{nullptr};
    Thread*       waiter_tail_{nullptr};
    std::uint32_t recv_cap_count_{0};

    // CDT-participating parent binding slot (SendNotification)
    alignas(64) Capability parent_cslot{};

public:
    Notification();
    ~Notification();

    // RecvNotification capability lifecycle tracking
    void on_recv_cap_created() { ++recv_cap_count_; }
    void on_recv_cap_destroyed();
    std::uint32_t recv_cap_count() const { return recv_cap_count_; }
    bool has_receivers() const { return recv_cap_count_ > 0; }

    void signal(std::uint64_t lo, std::uint64_t hi = 0);
    void signal(NotifMask mask) { signal(mask.lo, mask.hi); }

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
        auto cap = TypedCap<SendNotificationData>::from(&parent_cslot);
        return cap ? cap->notification : nullptr;
    }
    NotifMask get_parent_mask() const {
        auto cap = TypedCap<SendNotificationData>::from(&parent_cslot);
        return cap ? NotifMask{cap->mask[0], cap->mask[1]} : NotifMask{};
    }

    [[nodiscard]] int bind_parent(Capability* self_slot, Capability* parent_slot, NotifMask mask);
    int unbind_parent();

private:
    void cancel_all_waiters();
};

static_assert(alignof(Notification) >= 8, "Notification must be at least 8-byte aligned");
static_assert(!__is_polymorphic(Notification), "Notification must be non-polymorphic");

} // namespace oz
