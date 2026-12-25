#include "core/ipc/Endpoint.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/sched/Thread.hpp"
#include "core/ipc/Notification.hpp"
#include "core/KernelUtils.hpp"

namespace oz {

Endpoint::Endpoint()
    : ObjectHeader(KernelObjectKind::Endpoint) {}

Endpoint::~Endpoint() {
    unbind_notification();
    if (has_recv_waiters()) {
        kernel_panic("Endpoint::~Endpoint: destroyed with active recv waiters");
    }
    if (has_send_waiters()) {
        kernel_panic("Endpoint::~Endpoint: destroyed with active send waiters");
    }
}

void Endpoint::signal_bound_notif() {
    Notification* bn = get_bound_notification();
    NotifMask m = get_bound_mask();
    if (bn && m.non_zero()) {
        bn->signal(m.lo, m.hi);
    }
}

bool Endpoint::bind_notification(CapSlot* notif_slot, NotifMask mask) {
    if (!rebind_cslot<SendNotificationData>(
            bound_notif_cslot, notif_slot, &SendNotificationData::create_bound_notif, mask)) {
        return false;
    }
    if (!bound_notif_cslot.is_null() && has_send_waiters()) {
        signal_bound_notif();
    }
    return true;
}

void Endpoint::unbind_notification() {
    bound_notif_cslot.reset();
}

void Endpoint::add_recv_waiter(Thread* thread) {
    if (!thread) return;
    thread->blocking_ep = this;
    recv_waiters_.push(thread);
}

Thread* Endpoint::pop_recv_waiter() {
    Thread* t = recv_waiters_.pop();
    if (t) {
        t->blocking_ep = nullptr;
    }
    return t;
}

bool Endpoint::remove_recv_waiter(Thread* thread) {
    const bool removed = recv_waiters_.remove(thread);
    if (removed) {
        thread->blocking_ep = nullptr;
    }
    return removed;
}

void Endpoint::add_send_waiter(Thread* thread) {
    if (!thread) return;
    thread->blocking_ep = this;
    send_waiters_.push(thread);
}

Thread* Endpoint::pop_send_waiter() {
    Thread* t = send_waiters_.pop();
    if (t) {
        t->blocking_ep = nullptr;
    }
    return t;
}

bool Endpoint::remove_send_waiter(Thread* thread) {
    const bool removed = send_waiters_.remove(thread);
    if (removed) {
        thread->blocking_ep = nullptr;
    }
    return removed;
}

} // namespace oz
