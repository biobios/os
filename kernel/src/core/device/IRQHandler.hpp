#pragma once
#include "core/cap/Capability.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/Thread.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/SchedDomain.hpp"
#include "core/device/IRQDispatch.hpp"
#include <cstdint>
#include <new>

namespace oz {

// IRQHandler: capability-based interrupt handler object
// Associates an IRQ vector with a Notification or channel endpoint.
// When the interrupt fires, the kernel signals the Notification (pure notification,
// no CPU time theft) and temporarily masks the IRQ line until acknowledged.
class IRQHandler {
public:
    SendNotifSlot notif_cslot{};                // CDT-participating Notification binding (budget exhaustion)
    Endpoint      irq_endpoint{};               // Embedded RecvEndpoint (ref_count_ >= 1 always)
    SchedNode     virtual_sched{};              // Embedded virtual IRQ SchedNode
    CdtRoot       ep_cap_root{};                // Null CDT anchor for issued RecvEndpoint caps
    Thread*       inflight_handler{nullptr};    // Handler currently processing this IRQ
    CallNode      virtual_root{};               // Virtual root R_IRQ (virtual_irq_owner = this, own_sched = &virtual_sched)
    SchedDomain   domain{};                     // Embedded execution domain for this IRQ

private:
    using HwMaskFn = void (*)(void* ctx, std::size_t idx, bool masked);
    HwMaskFn    hw_mask_fn_{nullptr};
    void*       hw_owner_ctx_{nullptr};
    std::size_t hw_owner_idx_{0};

    std::uint32_t cap_ref_count_{0};           // Number of live IRQHandler capabilities
    bool initialized_{false};
    bool is_registered_{false};

public:
    std::uint8_t vector{0};
    bool         is_masked{true};              // Hardware line mask state
    bool         pending{false};               // Pending IRQ arrived while masked / zero budget

    IRQHandler() {
        initialized_ = true;
        virtual_root.virtual_irq_owner = this;
        virtual_root.own_sched = &virtual_sched;
        domain = SchedDomain{};
        domain.root_sched = &virtual_sched;
        domain.owner_irq = this;
        irq_endpoint.set_owner_irq_handler(this);
    }

    ~IRQHandler();

    void init(std::uint8_t vec) {
        if (!initialized_) {
            new (&virtual_root) CallNode{};
            new (&virtual_sched) SchedNode();
            new (&irq_endpoint) Endpoint();
            new (&ep_cap_root) CdtRoot{};
            new (&notif_cslot) SendNotifSlot{};
            initialized_ = true;
        } else {
            if (is_registered_ || cap_ref_count_ != 0) {
                kernel_panic("IRQHandler::init: re-init on active handler");
            }
            ep_cap_root.reset();
            if (!notif_cslot.is_clean_null()) {
                kernel_panic("IRQHandler::init: re-init with active notif_cslot");
            }
            virtual_root = CallNode{};
            virtual_sched.reset_to_wait_start(/*clear_remaining=*/true);
        }
        vector = vec;
        inflight_handler = nullptr;
        is_masked = true;
        pending = false;
        is_registered_ = false;
        cap_ref_count_ = 0;
        hw_mask_fn_ = nullptr;
        hw_owner_ctx_ = nullptr;
        hw_owner_idx_ = 0;
        virtual_root.virtual_irq_owner = this;
        virtual_root.own_sched = &virtual_sched;
        domain = SchedDomain{};
        domain.root_sched = &virtual_sched;
        domain.owner_irq = this;
        irq_endpoint.set_owner_irq_handler(this);
    }

    bool is_domain_active() const {
        return domain.prev_domain != nullptr || virtual_sched.is_in_chain();
    }

    static IRQHandler* from_virtual_root(CallNode* n) {
        return n ? n->virtual_irq_owner : nullptr;
    }

    std::uint8_t get_vector() const { return vector; }
    bool isRegistered() const { return is_registered_; }
    bool isMasked() const { return is_masked; }
    bool hasPending() const { return pending; }
    void setPending(bool p = true) { pending = p; }
    void clearPending() { pending = false; }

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

    void on_cap_created() { ++cap_ref_count_; }
    void on_cap_destroyed() {
        if (cap_ref_count_ > 0) --cap_ref_count_;
        if (cap_ref_count_ == 0) {
            unregisterAndReset();
        }
    }
    std::uint32_t cap_ref_count() const { return cap_ref_count_; }

    // Bind SendNotification and 128-bit mask (for budget-exhaustion signaling)
    [[nodiscard]] bool setNotification(CapSlotPtr notif_slot, NotifMask mask);

    void notifyBudgetExhausted() {
        if (const auto* cap = notif_cslot.get()) {
            const NotifMask m{cap->mask[0], cap->mask[1]};
            if (cap->notification && m.non_zero()) {
                cap->notification->signal(m.lo, m.hi);
            }
        }
    }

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
