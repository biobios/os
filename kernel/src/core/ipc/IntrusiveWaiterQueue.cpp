#include "core/ipc/IntrusiveWaiterQueue.hpp"
#include "core/sched/Thread.hpp"

namespace oz {

void IntrusiveWaiterQueue::push(Thread* t) {
    if (!t) return;
    t->next_waiter = nullptr;
    if (tail_) {
        tail_->next_waiter = t;
        tail_ = t;
    } else {
        head_ = tail_ = t;
    }
}

Thread* IntrusiveWaiterQueue::pop() {
    if (!head_) return nullptr;
    Thread* t = head_;
    head_ = t->next_waiter;
    if (!head_) tail_ = nullptr;
    t->next_waiter = nullptr;
    return t;
}

bool IntrusiveWaiterQueue::remove(Thread* t) {
    if (!head_ || !t) return false;
    if (head_ == t) {
        head_ = t->next_waiter;
        if (!head_) tail_ = nullptr;
        t->next_waiter = nullptr;
        return true;
    }
    Thread* curr = head_;
    while (curr->next_waiter && curr->next_waiter != t) {
        curr = curr->next_waiter;
    }
    if (curr->next_waiter == t) {
        curr->next_waiter = t->next_waiter;
        if (tail_ == t) {
            tail_ = curr;
        }
        t->next_waiter = nullptr;
        return true;
    }
    return false;
}

} // namespace oz
