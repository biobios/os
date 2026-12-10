#pragma once
#include "core/Capability.hpp"
#include "core/Thread.hpp"
#include <cstdint>

#include "core/VSpace.hpp"
#include "core/Notification.hpp"
#include "utils/utils.hpp"

void dprint_hex(std::uint64_t);
void dprint_dec(std::uint64_t);

namespace oz {

inline std::int64_t validate_tcb_reconfig_guards(Thread* t) {
    if (!t) return SYS_ERR_INVALID;
    if (t->is_dead()) {
        return SYS_ERR_INVALID_STATE;
    }
    if (t == oz::get_current_context()) {
        return SYS_ERR_BUSY;
    }
    if (t->call_prev != nullptr || t->call_next != nullptr || t->is_irq_handling()) {
        return SYS_ERR_BUSY;
    }
    Baton* active_b = t->get_active_baton();
    if (active_b && (active_b->is_in_chain() || active_b->state == BatonState::WAIT_START)) {
        return SYS_ERR_BUSY;
    }
    if (t->state != ThreadState::Runnable &&
        t->state != ThreadState::BlockedOnFault) {
        return SYS_ERR_INVALID_STATE;
    }
    return 0;
}

class TCB : public KernelObject, public PhysicalAddressProvider {
private:
    Thread* thread_;
    bool owned_;  // If true, TCB owns the thread and will destroy it on destruction

public:
    TCB(Thread* thread, bool owned, bool placement_backed = false)
        : KernelObject(ObjectType::TCB, placement_backed),
          thread_(thread), owned_(owned) {}

    ~TCB() override {
        if (thread_) {
            Thread* t = thread_;
            if (owned_) {
                if (!is_placement_backed_) {
                    delete t;
                    thread_ = nullptr;
                    return;
                } else {
                    t->~Thread();
                }
            } else {
                t->detach_ipc_wait_state();
                while (consume_or_release_recv_placeholder(t)) {}
                cleanup_ipc_send_slot(t);
                unregister_thread(t);
            }
            t->state = ThreadState::Dead;
            thread_ = nullptr;
        }
    }

    Thread* getThread() const { return thread_; }
    std::uint64_t getThreadId() const { return thread_ ? thread_->id : 0; }

    Endpoint* getFaultEndpoint() const {
        return thread_ ? thread_->get_fault_ep() : nullptr;
    }

    Notification* getSchedNotification() const {
        return thread_ ? thread_->get_sched_notif() : nullptr;
    }

    std::uint64_t getSchedBadge() const {
        return thread_ ? thread_->get_sched_badge() : 0;
    }

    // Cancel blocked IPC and revoke pending replies
    bool cancel_ipc() {
        if (!thread_) return false;
        return thread_->cancel_ipc();
    }

    // Get accumulated CPU TSC cycles (O(1))
    std::uint64_t get_total_cpu_tsc() const {
        if (!thread_) return 0;
        return thread_->total_cpu_tsc;
    }

    bool configure(void* process_ptr) {
        if (!thread_) return false;
        thread_->user_data = process_ptr;
        return true;
    }
};

} // namespace oz
