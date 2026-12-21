#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/KernelUtils.hpp"
#include "core/cap/CapOperations.hpp"

namespace oz {

IRQHandler g_irq_handlers[256];

IRQHandler::~IRQHandler() {
    unregisterHandler();
    inflight_handler = nullptr;
    if (!notif_cslot.is_null()) {
        cdt_remove_and_reparent(&notif_cslot);
    }
}

bool IRQHandler::setNotification(Capability* notif_slot, NotifMask mask) {
    Capability notif_pin;
    if (notif_slot != nullptr) {
        cap_derive_temp(notif_slot, &notif_pin);
    }
    if (!notif_cslot.is_null()) {
        cdt_remove_and_reparent(&notif_cslot);
    }
    bool ok = true;
    if (notif_slot != nullptr) {
        ok = !notif_pin.is_null() &&
             cap_bind_slot<BindingSlotKind::IrqNotif>(&notif_cslot, &notif_pin, this, mask);
    }
    return ok;
}

void IRQHandler::unregisterAndReset() {
    unregisterHandler();
    if (!notif_cslot.is_null()) {
        cdt_remove_and_reparent(&notif_cslot);
    }
    mask();
    pending = false;
    cap_ref_count_ = 0;

    Scheduler* sched = g_scheduler_ptr;
    if (is_domain_active() && sched) {
        const bool is_current = (sched->current_domain == &domain);
        std::uint64_t now = 0;
        if (is_current) {
            now = oz::x86_64::rdtsc();
            CpuLocal& cpu = get_cpu_local();
            Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                   ? cpu.current_thread
                                   : virtual_sched.thread;
            sched->chargeAndPause(charge_t, now);
        }
        if (virtual_sched.get_callee() != nullptr) {
            kernel_panic("IRQHandler::unregisterAndReset: V_IRQ must not delegate via Switch");
        }
        domain.pop_leaf(&virtual_sched, /*orphan_thread=*/true);
        if (is_current) {
            Thread* next = sched->finishAndPopIrqDomain(&domain, false);
            sched->pending_destruction_decision = {next};
        } else {
            if (virtual_root.call_next != nullptr) {
                cut_call_chain_after(&virtual_root, nullptr);
            }
            sched->unlinkPausedDomain(&domain);
        }
    } else if (virtual_root.call_next != nullptr) {
        cut_call_chain_after(&virtual_root, nullptr);
    }

    inflight_handler = nullptr;
    virtual_sched.reset_to_wait_start(/*clear_remaining=*/true);
    domain.reset_runtime_state();
    domain.root_sched = &virtual_sched;
    domain.owner_irq = this;
    virtual_root.call_next = nullptr;
    virtual_root.call_root = nullptr;
    cdt_revoke_children(&ep_cap_root);
}

namespace irq {

static IRQHandler* dispatch_table[256] = {};
static void (*unblock_fn)(Thread*) = nullptr;

bool registerHandler(std::uint8_t vector, IRQHandler* handler) {
    if (!isValidUserVector(vector) || handler == nullptr || dispatch_table[vector] != nullptr) {
        return false;
    }
    dispatch_table[vector] = handler;
    return true;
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
