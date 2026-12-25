#pragma once

namespace oz {

class Thread;

// Thread::next_waiter をリンクに使う非ポリモーフィック単方向 FIFO 待機キュー
class IntrusiveWaiterQueue {
private:
    Thread* head_{nullptr};
    Thread* tail_{nullptr};

public:
    constexpr IntrusiveWaiterQueue() = default;

    [[nodiscard]] bool empty() const { return head_ == nullptr; }
    [[nodiscard]] bool has_waiters() const { return head_ != nullptr; }
    [[nodiscard]] Thread* peek() const { return head_; }

    void push(Thread* t);
    Thread* pop();
    bool remove(Thread* t);
};

static_assert(!__is_polymorphic(IntrusiveWaiterQueue), "IntrusiveWaiterQueue must be non-polymorphic");
static_assert(__is_standard_layout(IntrusiveWaiterQueue), "IntrusiveWaiterQueue must be standard-layout");

} // namespace oz
