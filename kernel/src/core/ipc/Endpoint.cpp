#include "core/ipc/Endpoint.hpp"
#include "core/sched/Thread.hpp"
#include "core/ipc/Notification.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/KernelUtils.hpp"
#include "core/cap/CapOperations.hpp"

namespace oz {

Endpoint::Endpoint()
    : ObjectHeader(KernelObjectKind::Endpoint) {}

Endpoint::~Endpoint() {
    unbind_notification();

    while (Thread* t = pop_recv_waiter()) {
        t->blocking_ep = nullptr;
        consume_or_release_recv_placeholder(t);
        complete_ipc_cancel_status(t, static_cast<int>(SYS_ERR_CANCELLED));
        oz::unblock_thread(t);
        cleanup_ipc_send_slot(t);
    }
    while (Thread* t = pop_send_waiter()) {
        t->blocking_ep = nullptr;
        consume_or_release_recv_placeholder(t);
        complete_ipc_cancel_status(t, static_cast<int>(SYS_ERR_CANCELLED));
        oz::unblock_thread(t);
        cleanup_ipc_send_slot(t);
    }

    // 逆引き強制アンバインド
    for_each_registered_thread([this](Thread* t) {
        if (!t) return;
        if (t->blocking_ep == this) t->blocking_ep = nullptr;
    });
}

void Endpoint::on_recv_cap_destroyed() {
    if (recv_cap_count_ > 0) recv_cap_count_--;
    if (recv_cap_count_ == 0) {
        if (owner_irq_handler_) {
            owner_irq_handler_->inflight_handler = nullptr;
            owner_irq_handler_->mask();
        }
        while (Thread* t = pop_send_waiter()) {
            t->blocking_ep = nullptr;
            consume_or_release_recv_placeholder(t);
            complete_ipc_cancel_status(t, static_cast<int>(SYS_ERR_CANCELLED));
            oz::unblock_thread(t);
            cleanup_ipc_send_slot(t);
        }
        while (Thread* rt = pop_recv_waiter()) {
            rt->blocking_ep = nullptr;
            consume_or_release_recv_placeholder(rt);
            complete_ipc_cancel_status(rt, static_cast<int>(SYS_ERR_CANCELLED));
            oz::unblock_thread(rt);
        }
        signal_bound_notif();
    }
}

void Endpoint::on_send_cap_destroyed() {
    if (send_cap_count_ > 0) send_cap_count_--;
    if (send_cap_count_ == 0) {
        signal_bound_notif();
    }
}

void Endpoint::signal_bound_notif() {
    Notification* bn = get_bound_notification();
    NotifMask m = get_bound_mask();
    if (bn && m.non_zero()) {
        bn->signal(m.lo, m.hi);
    }
}

bool Endpoint::bind_notification(Capability* self_slot, Capability* notif_slot, NotifMask mask) {
    if (!notif_slot || notif_slot->is_null()) {
        unbind_notification();
        return true;
    }
    Capability ep_pin;
    Capability notif_pin;
    cap_derive_temp(self_slot, &ep_pin);
    cap_derive_temp(notif_slot, &notif_pin);

    unbind_notification();

    bool ok = !ep_pin.is_null() && !notif_pin.is_null() &&
              cap_bind_slot<BindingSlotKind::EndpointBoundNotif>(&bound_notif_cslot, &notif_pin, this, mask);
    if (ok && has_send_waiters()) {
        signal_bound_notif();
    }
    return ok;
}

void Endpoint::unbind_notification() {
    if (!bound_notif_cslot.is_null()) {
        cdt_remove_and_reparent(&bound_notif_cslot);
    }
}

void Endpoint::add_recv_waiter(Thread* thread) {
    thread->next_waiter = nullptr;
    if (recv_waiter_tail) {
        recv_waiter_tail->next_waiter = thread;
        recv_waiter_tail = thread;
    } else {
        recv_waiter_head = recv_waiter_tail = thread;
    }
}

Thread* Endpoint::pop_recv_waiter() {
    if (!recv_waiter_head) return nullptr;
    Thread* t = recv_waiter_head;
    recv_waiter_head = t->next_waiter;
    if (!recv_waiter_head) recv_waiter_tail = nullptr;
    t->next_waiter = nullptr;
    return t;
}

namespace {

bool remove_waiter_node(Thread*& head, Thread*& tail, Thread* thread) {
    if (!head || !thread) return false;
    if (head == thread) {
        head = thread->next_waiter;
        if (!head) tail = nullptr;
        thread->next_waiter = nullptr;
        return true;
    }
    Thread* curr = head;
    while (curr->next_waiter && curr->next_waiter != thread) {
        curr = curr->next_waiter;
    }
    if (curr->next_waiter == thread) {
        curr->next_waiter = thread->next_waiter;
        if (tail == thread) {
            tail = curr;
        }
        thread->next_waiter = nullptr;
        return true;
    }
    return false;
}

} // namespace

bool Endpoint::remove_recv_waiter(Thread* thread) {
    return remove_waiter_node(recv_waiter_head, recv_waiter_tail, thread);
}

void Endpoint::add_send_waiter(Thread* thread) {
    thread->next_waiter = nullptr;
    if (send_waiter_tail) {
        send_waiter_tail->next_waiter = thread;
        send_waiter_tail = thread;
    } else {
        send_waiter_head = send_waiter_tail = thread;
    }
}

Thread* Endpoint::pop_send_waiter() {
    if (!send_waiter_head) return nullptr;
    Thread* t = send_waiter_head;
    send_waiter_head = t->next_waiter;
    if (!send_waiter_head) send_waiter_tail = nullptr;
    t->next_waiter = nullptr;
    return t;
}

bool Endpoint::remove_send_waiter(Thread* thread) {
    return remove_waiter_node(send_waiter_head, send_waiter_tail, thread);
}

} // namespace oz
