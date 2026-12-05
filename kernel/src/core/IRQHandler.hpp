#pragma once
#include "core/Capability.hpp"
#include "core/Channel.hpp"
#include "core/Notification.hpp"
#include "core/ExecutionContext.hpp"
#include "core/Thread.hpp"
#include "core/Baton.hpp"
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
    Baton        virtual_baton{true};          // Embedded virtual IRQ baton (budget + saved_frame)
    Endpoint     irq_endpoint{true};           // Embedded RecvEndpoint (ref_count_ >= 1 always)
    Capability   ep_cap_root{};                // Null CDT anchor for issued RecvEndpoint caps
    Thread*      inflight_handler{nullptr};    // Handler currently processing this IRQ
    bool         is_masked{true};              // Hardware line mask state
    bool         pending{false};               // Pending IRQ arrived while masked / zero budget
    Notification* notif_{nullptr};             // Bound Notification object (budget exhaustion)
    std::uint64_t badge_{0};                   // Badge to signal on budget exhaustion

private:
    bool is_registered_{false};
    std::uint32_t cap_ref_count_{0};           // Number of live IRQHandler capabilities

    // Function pointers for interrupt management (set by Kernel.hpp)
    void (*register_fn_)(std::uint8_t vector, IRQHandler* handler){nullptr};
    void (*unregister_fn_)(std::uint8_t vector, IRQHandler* handler){nullptr};

public:
    IRQHandler() {
        virtual_root.is_virtual_irq = true;
        virtual_root.own_baton = &virtual_baton;
        virtual_baton.is_irq_baton = true;
        virtual_baton.bound_irq_handler = this;
        irq_endpoint.set_owner_irq_handler(this);
    }

    ~IRQHandler();

    void init(std::uint8_t vec) {
        new (&virtual_root) CallNode{};
        new (&virtual_baton) Baton(true);
        new (&irq_endpoint) Endpoint(true);
        new (&ep_cap_root) Capability{};
        vector = vec;
        inflight_handler = nullptr;
        is_masked = true;
        pending = false;
        notif_ = nullptr;
        badge_ = 0;
        is_registered_ = false;
        cap_ref_count_ = 0;
        virtual_root.is_virtual_irq = true;
        virtual_root.own_baton = &virtual_baton;
        virtual_baton.is_irq_baton = true;
        virtual_baton.bound_irq_handler = this;
        irq_endpoint.set_owner_irq_handler(this);
    }

    std::uint8_t get_vector() const { return vector; }
    bool isRegistered() const { return is_registered_; }
    bool isMasked() const { return is_masked; }
    bool hasPending() const { return pending; }
    void setPending(bool p = true) { pending = p; }
    void clearPending() { pending = false; }

    void mask() { is_masked = true; }
    void unmask() { is_masked = false; }

    void on_cap_created() { ++cap_ref_count_; }
    void on_cap_destroyed() {
        if (cap_ref_count_ > 0) --cap_ref_count_;
        if (cap_ref_count_ == 0) {
            unregisterAndReset();
        }
    }
    std::uint32_t cap_ref_count() const { return cap_ref_count_; }

    // Bind Notification and badge (for budget-exhaustion signaling)
    bool setNotification(Notification* notif, std::uint64_t badge) {
        notif_ = notif;
        badge_ = badge;
        return true;
    }

    void notifyBudgetExhausted() {
        if (notif_) {
            notif_->signal(badge_ | IRQ_BUDGET_EXHAUSTED_BADGE);
        }
    }

    // Register / unregister this handler with the kernel interrupt system
    bool registerHandler() {
        if (is_registered_) return true;
        if (register_fn_) {
            register_fn_(vector, this);
        } else {
            oz::irq::registerHandler(vector, this);
        }
        is_registered_ = true;
        return true;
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
