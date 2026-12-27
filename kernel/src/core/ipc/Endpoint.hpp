#pragma once

#include "core/cap/Capability.hpp"
#include "core/ipc/DeferredSignalList.hpp"
#include "core/ipc/IntrusiveWaiterQueue.hpp"
#include <oz/IPCProtocol.hpp>
#include <cstdint>

namespace oz {

// Forward declaration
class Thread;
class Notification;

class Endpoint : public ObjectHeader {
private:
    mutable Spinlock state_lock_{LockRank::Rank2_ObjectState, "endpoint_state", LockSubRank::Endpoint};

    // 受信待機スレッド (通常は単一のサーバだが、複数ワーカーのキューイングも可)
    IntrusiveWaiterQueue recv_waiters_{};

    // 送信 (Call) 待機スレッド (多数のクライアントが並ぶ FIFO キュー)
    IntrusiveWaiterQueue send_waiters_{};

    // イベント多重化用バインド通知 (CDT 参加内部 CSlot)
    alignas(64) SendNotifSlot bound_notif_cslot{};

public:
    Endpoint();
    ~Endpoint();

    Spinlock& state_lock() const noexcept { return state_lock_; }

    // Recv Waiter 管理 (locked variants assume caller holds state_lock_)
    void add_recv_waiter_locked(Thread* thread);
    Thread* pop_recv_waiter_locked();
    bool remove_recv_waiter_locked(Thread* thread);
    bool has_recv_waiters_locked() const { return recv_waiters_.has_waiters(); }

    void add_recv_waiter(Thread* thread);
    Thread* pop_recv_waiter();
    Thread* peek_recv_waiter() const {
        SpinlockGuard g(state_lock_);
        return recv_waiters_.peek();
    }
    bool remove_recv_waiter(Thread* thread);
    bool has_recv_waiters() const {
        SpinlockGuard g(state_lock_);
        return recv_waiters_.has_waiters();
    }

    // Send Waiter 管理 (locked variants assume caller holds state_lock_)
    void add_send_waiter_locked(Thread* thread);
    Thread* pop_send_waiter_locked();
    bool remove_send_waiter_locked(Thread* thread);
    bool has_send_waiters_locked() const { return send_waiters_.has_waiters(); }

    void add_send_waiter(Thread* thread);
    Thread* pop_send_waiter();
    Thread* peek_send_waiter() const {
        SpinlockGuard g(state_lock_);
        return send_waiters_.peek();
    }
    bool remove_send_waiter(Thread* thread);
    bool has_send_waiters() const {
        SpinlockGuard g(state_lock_);
        return send_waiters_.has_waiters();
    }

    // Notification バインド管理
    [[nodiscard]] bool bind_notification(CapSlot* notif_slot, NotifMask mask);
    void unbind_notification();
    Notification* get_bound_notification() const {
        SpinlockGuard g(state_lock_);
        const auto* cap = bound_notif_cslot.get();
        return cap ? cap->notification.get() : nullptr;
    }
    NotifMask get_bound_mask() const {
        SpinlockGuard g(state_lock_);
        const auto* cap = bound_notif_cslot.get();
        return cap ? NotifMask{cap->mask[0], cap->mask[1]} : NotifMask{};
    }
    void collect_bound_notif_locked(DeferredSignalList& out) const noexcept {
        const auto* cap = bound_notif_cslot.get();
        if (cap && cap->notification) {
            const NotifMask m{cap->mask[0], cap->mask[1]};
            if (m.non_zero()) {
                (void)out.push(cap->notification, m);
            }
        }
    }
    void signal_bound_notif();
};

static_assert(alignof(Endpoint) >= 8, "Endpoint must be at least 8-byte aligned");
static_assert(!__is_polymorphic(Endpoint), "Endpoint must be non-polymorphic");

} // namespace oz
