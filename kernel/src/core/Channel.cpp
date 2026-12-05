#include "core/Channel.hpp"
#include "core/Thread.hpp"
#include "core/Notification.hpp"
#include "core/IRQHandler.hpp"
#include "core/KernelUtils.hpp"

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
        if (t->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
            set_ipc_status_only(t, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
        } else {
            t->pending_fault_vector = 14;
        }
        oz::unblock_thread(t);
    }
    while (Thread* t = pop_send_waiter()) {
        t->blocking_ep = nullptr;
        if (t->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
            set_ipc_status_only(t, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
        } else {
            t->pending_fault_vector = 14;
        }
        oz::unblock_thread(t);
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
            if (t->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
                set_ipc_status_only(t, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
            } else {
                t->pending_fault_vector = 14;
            }
            oz::unblock_thread(t);
        }
        while (Thread* rt = pop_recv_waiter()) {
            rt->blocking_ep = nullptr;
            if (rt->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
                set_ipc_status_only(rt, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
            }
            oz::unblock_thread(rt);
        }
        if (bound_notification_) {
            bound_notification_->signal(bound_badge_);
        }
    }
}

void Endpoint::on_send_cap_destroyed() {
    if (send_cap_count_ > 0) send_cap_count_--;
    if (send_cap_count_ == 0) {
        if (bound_notification_) {
            bound_notification_->signal(bound_badge_);
        }
    }
}

void Endpoint::bind_notification(Notification* notif, std::uint64_t badge) {
    unbind_notification();
    if (notif) {
        bound_notification_ = notif;
        bound_badge_ = badge;

        // If has send waiters waiting, signal immediately!
        if (has_send_waiters()) {
            bound_notification_->signal(bound_badge_);
        }
    }
}

void Endpoint::unbind_notification() {
    bound_notification_ = nullptr;
    bound_badge_ = 0;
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
        if (ep->bound_notification_ == notif) {
            ep->unbind_notification();
        }
    }
}

} // namespace oz
