#pragma once
#include "core/Capability.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/Thread.hpp"
#include "core/Baton.hpp"
#include "core/BatonDomain.hpp"
#include "core/IRQDispatch.hpp"
#include <cstdint>
#include <new>

namespace oz {

// IRQHandler: capability-based interrupt handler object
// Associates an IRQ vector with a Notification or channel endpoint.
// When the interrupt fires, the kernel signals the Notification (pure notification,
// no CPU time theft) and temporarily masks the IRQ line until acknowledged.
class IRQHandler {
public:
    std::uint8_t vector{0};
    CallNode     virtual_root{};               // Virtual root R_IRQ (is_virtual_irq = true, own_baton = &virtual_baton)
    Baton        virtual_baton{};              // Embedded virtual IRQ baton
    BatonDomain  domain{};                     // Embedded execution domain for this IRQ
    Endpoint     irq_endpoint{};               // Embedded RecvEndpoint (ref_count_ >= 1 always)
    Capability   ep_cap_root{};                // Null CDT anchor for issued RecvEndpoint caps
    Thread*      inflight_handler{nullptr};    // Handler currently processing this IRQ
    bool         is_masked{true};              // Hardware line mask state
    bool         pending{false};               // Pending IRQ arrived while masked / zero budget
    Capability   notif_cslot{};                // CDT-participating Notification binding (budget exhaustion)

private:
    bool initialized_{false};
    bool is_registered_{false};
    std::uint32_t cap_ref_count_{0};           // Number of live IRQHandler capabilities

    using HwMaskFn = void (*)(void* ctx, std::size_t idx, bool masked);
    HwMaskFn    hw_mask_fn_{nullptr};
    void*       hw_owner_ctx_{nullptr};
    std::size_t hw_owner_idx_{0};

    // Function pointers for interrupt management (set by Kernel.hpp)
    bool (*register_fn_)(std::uint8_t vector, IRQHandler* handler){nullptr};
    void (*unregister_fn_)(std::uint8_t vector, IRQHandler* handler){nullptr};

public:
    IRQHandler() {
        initialized_ = true;
        virtual_root.is_virtual_irq = true;
        virtual_root.own_baton = &virtual_baton;
        domain = BatonDomain{};
        domain.root_baton = &virtual_baton;
        domain.owner_irq = this;
        irq_endpoint.set_owner_irq_handler(this);
    }

    ~IRQHandler();

    void init(std::uint8_t vec) {
        if (!initialized_) {
            new (&virtual_root) CallNode{};
            new (&virtual_baton) Baton();
            new (&irq_endpoint) Endpoint();
            new (&ep_cap_root) Capability{};
            new (&notif_cslot) Capability{};
            initialized_ = true;
        } else {
            if (is_registered_ || cap_ref_count_ != 0) {
                kernel_panic("IRQHandler::init: re-init on active handler");
            }
            ep_cap_root.clear_without_release();
            notif_cslot.clear_without_release();
            virtual_root = CallNode{};
            virtual_baton.remaining = 0;
            virtual_baton.quantum = 0;
            virtual_baton.lazy_delta = 0;
            virtual_baton.resetCartesian();
            virtual_baton.owner_domain = nullptr;
            virtual_baton.caller_baton = nullptr;
            virtual_baton.callee_baton = nullptr;
            virtual_baton.tail_baton = nullptr;
            virtual_baton.sub_min_baton = nullptr;
            virtual_baton.thread = nullptr;
            virtual_baton.state = BatonState::IDLE;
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
        virtual_root.is_virtual_irq = true;
        virtual_root.own_baton = &virtual_baton;
        domain = BatonDomain{};
        domain.root_baton = &virtual_baton;
        domain.owner_irq = this;
        irq_endpoint.set_owner_irq_handler(this);
    }

    bool is_domain_active() const {
        return domain.prev_domain != nullptr || virtual_baton.is_in_chain();
    }

    static IRQHandler* from_virtual_root(CallNode* n) {
        if (!n || !n->is_virtual_irq) return nullptr;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
        constexpr std::size_t kOffset = __builtin_offsetof(IRQHandler, virtual_root);
#pragma GCC diagnostic pop
        return reinterpret_cast<IRQHandler*>(
            reinterpret_cast<std::uintptr_t>(n) - kOffset);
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

    // Bind Notification and badge (for budget-exhaustion signaling)
    bool setNotification(Capability* notif_slot, std::uint64_t badge, CNode* parent_cnode = nullptr);

    void notifyBudgetExhausted() {
        if (auto cap = TypedCap<NotificationData>::from(&notif_cslot)) {
            if (cap->notification && cap->badge != 0) {
                cap->notification->signal(cap->badge);
            }
        }
    }

    // Register / unregister this handler with the kernel interrupt system
    bool registerHandler() {
        if (is_registered_) return true;
        bool ok = false;
        if (register_fn_) {
            ok = register_fn_(vector, this);
        } else {
            ok = oz::irq::registerHandler(vector, this);
        }
        if (ok) {
            is_registered_ = true;
        }
        return ok;
    }

    bool unregisterHandler() {
        if (!is_registered_) return false;
        if (unregister_fn_) {
            unregister_fn_(vector, this);
        } else {
            oz::irq::unregisterHandler(vector, this);
        }
        is_registered_ = false;
        return true;
    }

    void unregisterAndReset();
};

extern IRQHandler g_irq_handlers[256];

} // namespace oz
