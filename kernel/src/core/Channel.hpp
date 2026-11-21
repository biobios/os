#pragma once

#include "core/Capability.hpp"
#include <oz/IPCProtocol.hpp>
#include <cstdint>

namespace oz {

// Forward declaration
class Thread;
class Notification;

class ChannelEndpoint : public KernelObject {
private:
    ChannelEndpoint* peer{nullptr};
    ChannelMode mode_{ChannelMode::BLOCKING};

    // Waiter list for threads blocked on recv on THIS endpoint
    Thread* recv_waiter_head{nullptr};
    Thread* recv_waiter_tail{nullptr};

    // Waiter list for threads blocked on send on THIS endpoint
    Thread* send_waiter_head{nullptr};
    Thread* send_waiter_tail{nullptr};

    // Bound notification for event multiplexing
    Notification* bound_notification_{nullptr};
    std::uint64_t bound_badge_{0};

    // Global registry intrusive list
    ChannelEndpoint* reg_prev_{nullptr};
    ChannelEndpoint* reg_next_{nullptr};

public:
    explicit ChannelEndpoint(bool untyped = false);
    
    ~ChannelEndpoint() override;

    friend void unbind_notification_from_all_channels(Notification* notif);

    void set_peer(ChannelEndpoint* p) {
        peer = p;
    }

    ChannelMode get_mode() const { return mode_; }
    void set_mode(ChannelMode m) { mode_ = m; }

    void on_peer_closed();

    bool is_peer_closed() const {
        return peer == nullptr;
    }

    ChannelEndpoint* get_peer() const {
        return peer;
    }

    // Recv waiter management
    void add_recv_waiter(Thread* thread);
    void push_front_recv_waiter(Thread* thread);
    Thread* pop_recv_waiter();
    Thread* peek_recv_waiter() const { return recv_waiter_head; }
    bool remove_recv_waiter(Thread* thread);
    bool has_recv_waiters() const { return recv_waiter_head != nullptr; }

    // Send waiter management
    void add_send_waiter(Thread* thread);
    void push_front_send_waiter(Thread* thread);
    Thread* pop_send_waiter();
    Thread* peek_send_waiter() const { return send_waiter_head; }
    bool remove_send_waiter(Thread* thread);
    bool has_send_waiters() const { return send_waiter_head != nullptr; }

    void bind_notification(Notification* notif, std::uint64_t badge);
    void unbind_notification();
    Notification* get_bound_notification() const { return bound_notification_; }
    std::uint64_t get_bound_badge() const { return bound_badge_; }
};

void unbind_notification_from_all_channels(Notification* notif);

} // namespace oz

