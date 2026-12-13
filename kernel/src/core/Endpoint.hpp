#pragma once

#include "core/Capability.hpp"
#include <oz/IPCProtocol.hpp>
#include <cstdint>

namespace oz {

// Forward declaration
class Thread;
class Notification;
class IRQHandler;

class Endpoint : public ObjectHeader {
private:
    // 受信待機スレッド (通常は単一のサーバだが、複数ワーカーのキューイングも可)
    Thread* recv_waiter_head{nullptr};
    Thread* recv_waiter_tail{nullptr};

    // 送信 (Call) 待機スレッド (多数のクライアントが並ぶ FIFO キュー)
    Thread* send_waiter_head{nullptr};
    Thread* send_waiter_tail{nullptr};

    // イベント多重化用バインド通知 (CDT 参加内部 CSlot)
    IRQHandler*   owner_irq_handler_{nullptr};

    // キャパビリティ参照カウント (サーバ側 RecvEndpoint とクライアント側 SendEndpoint)
    std::uint32_t recv_cap_count_{0};
    std::uint32_t send_cap_count_{0};

    // グローバル管理 intrusive list
    Endpoint* reg_prev_{nullptr};
    Endpoint* reg_next_{nullptr};

    alignas(64) Capability bound_notif_cslot{};

public:
    Endpoint();
    ~Endpoint();

    void release() {
        if (release_ref()) {
            release_dead_object(this);
        }
    }

    friend void unbind_notification_from_all_endpoints(Notification* notif);

    // キャパビリティライフサイクル通知
    void on_recv_cap_created() { recv_cap_count_++; }
    void on_send_cap_created() { send_cap_count_++; }
    void on_recv_cap_destroyed();
    void on_send_cap_destroyed();
    bool is_server_alive() const { return recv_cap_count_ > 0; }
    std::uint32_t recv_cap_count() const { return recv_cap_count_; }
    std::uint32_t send_cap_count() const { return send_cap_count_; }

    // Recv Waiter 管理
    void add_recv_waiter(Thread* thread);
    void push_front_recv_waiter(Thread* thread);
    Thread* pop_recv_waiter();
    Thread* peek_recv_waiter() const { return recv_waiter_head; }
    bool remove_recv_waiter(Thread* thread);
    bool has_recv_waiters() const { return recv_waiter_head != nullptr; }

    // Send Waiter 管理
    void add_send_waiter(Thread* thread);
    Thread* pop_send_waiter();
    Thread* peek_send_waiter() const { return send_waiter_head; }
    bool remove_send_waiter(Thread* thread);
    bool has_send_waiters() const { return send_waiter_head != nullptr; }

    // Notification バインド管理
    void bind_notification(Capability* notif_slot, std::uint64_t badge, CNode* parent_cnode = nullptr);
    void unbind_notification();
    Notification* get_bound_notification() const {
        auto cap = TypedCap<NotificationData>::from(&bound_notif_cslot);
        return cap ? cap->notification : nullptr;
    }
    std::uint64_t get_bound_badge() const {
        auto cap = TypedCap<NotificationData>::from(&bound_notif_cslot);
        return cap ? cap->badge : 0;
    }

    // IRQHandler association (embedded irq_endpoint)
    void set_owner_irq_handler(IRQHandler* handler) { owner_irq_handler_ = handler; }
    IRQHandler* owner_irq_handler() const { return owner_irq_handler_; }
};

void unbind_notification_from_all_endpoints(Notification* notif);

static_assert(alignof(Endpoint) >= 8, "Endpoint must be at least 8-byte aligned");
static_assert(!__is_polymorphic(Endpoint), "Endpoint must be non-polymorphic");

} // namespace oz
