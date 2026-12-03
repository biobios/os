#include "core/IRQDispatch.hpp"
#include "core/IRQHandler.hpp"
#include "core/KernelUtils.hpp"

namespace oz {

IRQHandler g_irq_handlers[256];

IRQHandler::~IRQHandler() {
    unregisterHandler();
    Thread* ht = handler_thread;
    if (ht && ht->bound_irq_handler == this) {
        ht->bound_irq_handler = nullptr;
    }
    handler_thread = nullptr;
    assigned_irq_baton = nullptr;
    if (ht && ht->state == ThreadState::Blocked) {
        oz::unblock_thread(ht);
    }
}

void IRQHandler::onInterrupt() {
    if (is_masked) return;
    is_masked = true; // Temporary mask to avoid interrupt storm
    acknowledged_ = false;

    // 1. Scheduling Context Donation model: pure notification signal
    if (notif_) {
        notif_->signal(badge_ ? badge_ : (1ULL << (vector % 64)));
    }

    // 2. Endpoint waiter support
    if (notification_ep_) {
        Thread* waiter = notification_ep_->pop_recv_waiter();
        if (waiter) {
            waiter->blocking_ep = nullptr;
            oz::unblock_thread(waiter);
        }
    }
}

void IRQHandler::unregisterAndReset() {
    unregisterHandler();
    Thread* ht = handler_thread;
    if (ht && ht->bound_irq_handler == this) {
        ht->bound_irq_handler = nullptr;
    }
    handler_thread = nullptr;
    assigned_irq_baton = nullptr;
    notif_ = nullptr;
    notification_ep_ = nullptr;
    badge_ = 0;
    acknowledged_ = true;
    is_masked = false;
    pending = false;
    if (ht && ht->state == ThreadState::Blocked) {
        oz::unblock_thread(ht);
    }
}

namespace irq {

static IRQHandler* dispatch_table[256] = {};
static void (*unblock_fn)(Thread*) = nullptr;
static void (*tick_fn)() = nullptr;

void registerHandler(std::uint8_t vector, IRQHandler* handler) {
    if (dispatch_table[vector] == nullptr) {
        dispatch_table[vector] = handler;
    }
}

bool unregisterHandler(std::uint8_t vector, IRQHandler* handler) {
    if (dispatch_table[vector] == handler) {
        dispatch_table[vector] = nullptr;
        return true;
    }
    return false;
}

IRQHandler* getHandler(std::uint8_t vector) {
    return dispatch_table[vector];
}

void setUnblockFn(void (*fn)(Thread*)) {
    unblock_fn = fn;
}

void (*getUnblockFn())(Thread*) {
    return unblock_fn;
}

void setTimerTickFn(void (*fn)()) {
    tick_fn = fn;
}

void (*getTimerTickFn())() {
    return tick_fn;
}

}
}
