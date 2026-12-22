#pragma once
#include "core/cap/Capability.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/SchedDomain.hpp"
#include "core/device/IRQDispatch.hpp"
#include <cstdint>
#include <new>

namespace oz {

// IRQHandler: capability-based interrupt handler object.
// Signals an event Notification (128-bit mask) and optionally delegates execution
// temporarily from virtual_sched (V_IRQ) to a bound user SchedNode (S).
class IRQHandler {
public:
    SchedNode         virtual_sched{};              // Embedded virtual IRQ SchedNode (cumulative budget & exhaustion notif)
    SchedDomain       domain{};                     // Embedded execution domain for this IRQ
    SendNotifSlot     irq_notif_cslot{};            // CDT-participating event Notification binding
    BoundIrqSchedSlot sched_cslot{};                // CDT-participating optional SchedNode binding
    std::uint64_t     per_irq_limit_us{0};          // Per-interrupt time limit (0 = unlimited, clamped by V_IRQ.remaining_us)

private:
    using HwMaskFn = void (*)(void* ctx, std::size_t idx, bool masked);
    HwMaskFn    hw_mask_fn_{nullptr};
    void*       hw_owner_ctx_{nullptr};
    std::size_t hw_owner_idx_{0};

    std::uint32_t cap_ref_count_{0};                // Number of live IRQHandler capabilities
    bool          initialized_{false};
    bool          is_registered_{false};

public:
    std::uint8_t vector{0};
    bool         is_masked{true};                   // Hardware line mask state

    IRQHandler() {
        initialized_ = true;
        domain = SchedDomain{};
        domain.root_sched = &virtual_sched;
        domain.owner_irq = this;
    }

    ~IRQHandler();

    void init(std::uint8_t vec) {
        if (!initialized_) {
            new (&virtual_sched) SchedNode();
            new (&irq_notif_cslot) SendNotifSlot{};
            new (&sched_cslot) BoundIrqSchedSlot{};
            initialized_ = true;
        } else {
            if (is_registered_ || cap_ref_count_ != 0) {
                kernel_panic("IRQHandler::init: re-init on active handler");
            }
            if (!irq_notif_cslot.is_clean_null()) {
                kernel_panic("IRQHandler::init: re-init with active irq_notif_cslot");
            }
            if (!sched_cslot.is_clean_null()) {
                kernel_panic("IRQHandler::init: re-init with active sched_cslot");
            }
            if (!virtual_sched.bound_notif_cslot.is_clean_null()) {
                kernel_panic("IRQHandler::init: re-init with active virtual_sched.bound_notif_cslot");
            }
            virtual_sched.reset_to_wait_start(/*clear_remaining=*/true);
        }
        vector = vec;
        per_irq_limit_us = 0;
        is_masked = true;
        is_registered_ = false;
        cap_ref_count_ = 0;
        hw_mask_fn_ = nullptr;
        hw_owner_ctx_ = nullptr;
        hw_owner_idx_ = 0;
        domain = SchedDomain{};
        domain.root_sched = &virtual_sched;
        domain.owner_irq = this;
    }

    bool is_domain_active() const {
        return domain.prev_domain != nullptr || virtual_sched.is_in_chain();
    }

    std::uint8_t get_vector() const { return vector; }
    bool isRegistered() const { return is_registered_; }
    bool isMasked() const { return is_masked; }

    SchedNode* get_bound_sched() const {
        const auto* cap = sched_cslot.get();
        return cap ? cap->sched_node.get() : nullptr;
    }

    void setHwMaskOwner(void* ctx, std::size_t idx, HwMaskFn fn) {
        hw_owner_ctx_ = ctx;
        hw_owner_idx_ = idx;
        hw_mask_fn_ = fn;
    }
    void clearHwMaskOwner(void* ctx, std::size_t idx) {
        if (hw_owner_ctx_ == ctx && hw_owner_idx_ == idx) {
            hw_owner_ctx_ = nullptr;
            hw_owner_idx_ = 0;
            hw_mask_fn_ = nullptr;
        }
    }
    bool hasHwMaskOwner() const { return hw_owner_ctx_ != nullptr; }
    bool isHwMaskOwnedBy(const void* ctx, std::size_t idx) const {
        return hw_owner_ctx_ == ctx && hw_owner_idx_ == idx;
    }

    void mask() {
        is_masked = true;
        if (hw_mask_fn_ && hw_owner_ctx_) {
            hw_mask_fn_(hw_owner_ctx_, hw_owner_idx_, true);
        }
    }
    void unmask() {
        is_masked = false;
        if (hw_mask_fn_ && hw_owner_ctx_) {
            hw_mask_fn_(hw_owner_ctx_, hw_owner_idx_, false);
        }
    }

    void on_cap_created() {
        if (cap_ref_count_ == 0xFFFFFFFFu) {
            kernel_panic("IRQHandler: cap_ref_count overflow");
        }
        ++cap_ref_count_;
    }
    void on_cap_destroyed() {
        if (cap_ref_count_ == 0) {
            kernel_panic("IRQHandler: cap_ref_count underflow");
        }
        --cap_ref_count_;
        if (cap_ref_count_ == 0) {
            unregisterAndReset();
        }
    }
    std::uint32_t cap_ref_count() const { return cap_ref_count_; }

    // Bind event SendNotification (128-bit mask)
    [[nodiscard]] bool setNotification(CapSlotPtr notif_slot, NotifMask mask);
    // Bind cumulative budget-exhaustion SendNotification on virtual_sched (128-bit mask)
    [[nodiscard]] bool setBudgetNotif(CapSlotPtr notif_slot, NotifMask mask);
    // Bind optional user SchedNode for immediate V_IRQ -> S delegation
    [[nodiscard]] bool bindSchedNode(CapSlotPtr sched_slot);

    void signalEventNotif(DeferredSchedNotify* deferred_notify = nullptr) {
        if (const auto* cap = irq_notif_cslot.get()) {
            const NotifMask m{cap->mask[0], cap->mask[1]};
            if (cap->notification && m.non_zero()) {
                cap->notification->signal(m.lo, m.hi, deferred_notify);
            }
        }
    }

    // Detach temporary V_IRQ -> S delegation link without touching sched_cslot.
    // Preserves S as a frozen subchain root if S has downstream children.
    SchedNode* unlink_irq_callee();

    // CDT release hook invoked by ~BoundIrqSchedData()
    static void on_sched_cslot_released(IRQHandler* owner, SchedNode* target);

    // Register / unregister this handler with the kernel interrupt system
    [[nodiscard]] bool registerHandler() {
        if (is_registered_) return true;
        if (oz::irq::registerHandler(vector, this)) {
            is_registered_ = true;
            return true;
        }
        return false;
    }

    bool unregisterHandler() {
        if (!is_registered_) return false;
        oz::irq::unregisterHandler(vector, this);
        is_registered_ = false;
        return true;
    }

    void unregisterAndReset();
};

extern IRQHandler g_irq_handlers[256];

} // namespace oz
