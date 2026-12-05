#include "core/IRQDispatch.hpp"
#include "core/IRQHandler.hpp"
#include "core/KernelUtils.hpp"

namespace oz {

IRQHandler g_irq_handlers[256];

IRQHandler::~IRQHandler() {
    unregisterHandler();
    inflight_handler = nullptr;
}

void IRQHandler::unregisterAndReset() {
    unregisterHandler();
    inflight_handler = nullptr;
    notif_ = nullptr;
    badge_ = 0;
    is_masked = true;
    pending = false;
    cap_ref_count_ = 0;
    virtual_baton.remaining = 0;
    virtual_baton.thread = nullptr;
    virtual_baton.state = BatonState::IDLE;
    virtual_root.call_next = nullptr;
    virtual_root.call_root = nullptr;
    cdt_revoke_children(&ep_cap_root);
}

namespace irq {

static IRQHandler* dispatch_table[256] = {};
static void (*unblock_fn)(Thread*) = nullptr;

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

} // namespace irq
} // namespace oz
