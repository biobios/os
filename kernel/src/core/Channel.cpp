#include "core/Channel.hpp"
#include "core/Thread.hpp"
#include "core/Notification.hpp"
#include "core/IRQHandler.hpp"
#include "core/KernelUtils.hpp"
#include "core/CapOperations.hpp"

namespace oz {

static Endpoint* s_endpoint_list_head = nullptr;

Endpoint::Endpoint(bool untyped)
    : KernelObject(ObjectType::RecvEndpoint, untyped) {
    reg_prev_ = nullptr;
    reg_next_ = s_endpoint_list_head;
    if (s_endpoint_list_head) {
        s_endpoint_list_head->reg_prev_ = this;
    }
    s_endpoint_list_head = this;
}

Endpoint::~Endpoint() {
    if (reg_prev_) {
        reg_prev_->reg_next_ = reg_next_;
    } else if (s_endpoint_list_head == this) {
        s_endpoint_list_head = reg_next_;
    }
    if (reg_next_) {
        reg_next_->reg_prev_ = reg_prev_;
    }
    reg_prev_ = nullptr;
    reg_next_ = nullptr;

    unbind_notification();

    while (Thread* t = pop_recv_waiter()) {
        t->blocking_ep = nullptr;
        consume_or_release_recv_placeholder(t);
        cleanup_ipc_send_slot(t);
        complete_ipc_cancel_status(t, static_cast<int>(SYS_ERR_CANCELLED));
        oz::unblock_thread(t);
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
        if (t->fault_ep == this) t->fault_ep = nullptr;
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
        Notification* bn = get_bound_notification();
        if (bn) {
            bn->signal(get_bound_badge());
        }
    }
}

void Endpoint::on_send_cap_destroyed() {
    if (send_cap_count_ > 0) send_cap_count_--;
    if (send_cap_count_ == 0) {
        Notification* bn = get_bound_notification();
        if (bn) {
            bn->signal(get_bound_badge());
        }
    }
}

void Endpoint::bind_notification(Capability* notif_slot, std::uint64_t badge, CNode* parent_cnode) {
    if (!notif_slot || notif_slot->is_null()) {
        unbind_notification();
        return;
    }
    this->add_ref();
    if (parent_cnode) parent_cnode->add_ref();

    unbind_notification();

    bool alive = (this->get_ref_count() > 1) && !notif_slot->is_null();
    if (alive) {
        cap_bind_slot(&bound_notif_cslot, notif_slot, BindingSlotKind::EndpointBoundNotif, this, badge, true);
        if (has_send_waiters()) {
            if (Notification* bn = get_bound_notification()) {
                bn->signal(get_bound_badge());
            }
        }
    }

    if (parent_cnode) parent_cnode->release();
    this->release();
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

void Endpoint::push_front_recv_waiter(Thread* thread) {
    if (!thread) return;
    thread->next_waiter = recv_waiter_head;
    recv_waiter_head = thread;
    if (!recv_waiter_tail) {
        recv_waiter_tail = thread;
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

void unbind_notification_from_all_channels(Notification* notif) {
    if (!notif) return;
    for (Endpoint* ep = s_endpoint_list_head; ep != nullptr; ep = ep->reg_next_) {
        if (ep->get_bound_notification() == notif) {
            ep->unbind_notification();
        }
    }
}

} // namespace oz
