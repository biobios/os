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
    if (t->state != ThreadState::Unconfigured &&
        t->state != ThreadState::Runnable &&
        t->state != ThreadState::BlockedOnFault) {
        return SYS_ERR_INVALID_STATE;
    }
    return 0;
}

inline std::int64_t validate_configure_execution_context(
    Thread* t, VSpace* vspace, std::uint64_t rip, std::uint64_t user_rsp) {
    std::int64_t guard_err = validate_tcb_reconfig_guards(t);
    if (guard_err != 0) return guard_err;
    constexpr std::uint64_t USER_SPACE_LIMIT = 0x0000800000000000ULL;
    if (rip == 0 || rip >= USER_SPACE_LIMIT || user_rsp == 0 || user_rsp >= USER_SPACE_LIMIT) {
        return SYS_ERR_INVALID;
    }
    if (!vspace || !vspace->is_bound() || vspace->level() != 4) {
        return SYS_ERR_INVALID;
    }
    return 0;
}

inline std::int64_t configure_execution_context(
    Thread* t, VSpace* vspace, std::uint64_t rip, std::uint64_t user_rsp) {
    std::int64_t err = validate_configure_execution_context(t, vspace, rip, user_rsp);
    if (err != 0) return err;
    t->pml4_phys = vspace->getPhysicalPML4();
    t->init_user_context(rip, user_rsp);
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

    // Configure: associate VSpace and execution context
    bool configure(VSpace* vspace, std::uint64_t rip, std::uint64_t user_rsp) {
        return configure_execution_context(thread_, vspace, rip, user_rsp) == 0;
    }

    bool configure(void* process_ptr) {
        if (!thread_) return false;
        thread_->user_data = process_ptr;
        return true;
    }
};

} // namespace oz
