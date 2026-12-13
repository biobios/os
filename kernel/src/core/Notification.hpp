#pragma once
#include "core/Capability.hpp"
#include <cstdint>

namespace oz {

class Thread;
class CNode;

class Notification : public ObjectHeader {
private:
    std::uint64_t value_{0};
    Thread* waiter_head_{nullptr};
    Thread* waiter_tail_{nullptr};

    // Hierarchical Radix-64 Notification fields
    std::uint32_t depth_{1};

    // Intrusive child list for safe teardown
    Notification* first_child_{nullptr};
    Notification* next_sibling_{nullptr};
    Notification* prev_sibling_{nullptr};

    // Global registry intrusive list
    Notification* reg_prev_{nullptr};
    Notification* reg_next_{nullptr};

    // CDT-participating parent binding slot
    Capability parent_cslot{};

public:
    Notification();
    ~Notification();

    void release() {
        if (release_ref()) {
            release_dead_object(this);
        }
    }

    void signal(std::uint64_t badge);

    std::uint64_t poll();

    bool has_signals() const { return value_ != 0; }
    std::uint64_t get_and_clear_value() {
        std::uint64_t v = value_;
        value_ = 0;
        return v;
    }

    // Waiter queue management
    void add_waiter(Thread* t);
    Thread* pop_waiter();
    bool remove_waiter(Thread* t);
    bool has_waiters() const { return waiter_head_ != nullptr; }

    friend void remove_thread_from_all_notifications(Thread* t);

    // Multi-stage Notification methods
    Notification* get_parent() const {
        auto cap = TypedCap<NotificationData>::from(&parent_cslot);
        return cap ? cap->notification : nullptr;
    }
    std::uint64_t get_parent_badge() const {
        auto cap = TypedCap<NotificationData>::from(&parent_cslot);
        return cap ? cap->badge : 0;
    }
    std::uint32_t get_depth() const { return depth_; }

    int bind_parent(Capability* parent_slot, std::uint64_t badge, CNode* parent_cnode = nullptr);
    int unbind_parent();
    void teardown();
    static void on_parent_cslot_released(Notification* child, Notification* old_parent);

    std::uint32_t get_subtree_height() const;
    void update_depths(std::uint32_t new_depth);

private:
    void add_child_internal(Notification* child);
    void remove_child_internal(Notification* child);
};

void remove_thread_from_all_notifications(Thread* t);

static_assert(alignof(Notification) >= 8, "Notification must be at least 8-byte aligned");
static_assert(!__is_polymorphic(Notification), "Notification must be non-polymorphic");

} // namespace oz
