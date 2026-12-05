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

inline std::int64_t validate_tcb_reconfig_guards(ExecutionContext* ctx) {
    if (!ctx) return SYS_ERR_INVALID;
    if (ctx->is_dead()) {
        return SYS_ERR_INVALID_STATE;
    }
    if (ctx == oz::get_current_context()) {
        return SYS_ERR_BUSY;
    }
    Thread* t = static_cast<Thread*>(ctx);
    if (t->call_prev != nullptr || t->call_next != nullptr || t->is_irq_handling()) {
        return SYS_ERR_BUSY;
    }
    Baton* active_b = t->get_active_baton();
    if (active_b && (active_b->is_in_chain() || active_b->state == BatonState::WAIT_START)) {
        return SYS_ERR_BUSY;
    }
    if (t->state != ThreadState::Unconfigured && t->state != ThreadState::Runnable) {
        return SYS_ERR_INVALID_STATE;
    }
    return 0;
}

inline std::int64_t validate_configure_execution_context(
    ExecutionContext* ctx, VSpace* vspace, std::uint64_t rip, std::uint64_t user_rsp) {
    std::int64_t guard_err = validate_tcb_reconfig_guards(ctx);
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
    ExecutionContext* ctx, VSpace* vspace, std::uint64_t rip, std::uint64_t user_rsp) {
    std::int64_t err = validate_configure_execution_context(ctx, vspace, rip, user_rsp);
    if (err != 0) return err;
    Thread* t = static_cast<Thread*>(ctx);
    t->pml4_phys = vspace->getPhysicalPML4();
    t->trap_frame = TrapFrame{};
    t->trap_frame.rip = rip;
    t->trap_frame.cs = USER_CS_SELECTOR;
    t->trap_frame.rflags = USER_RFLAGS_FIXED;
    t->trap_frame.rsp = user_rsp;
    t->trap_frame.ss = USER_DS_SELECTOR;
    t->trap_frame.trap_num = TRAP_NUM_SYSCALL;
    t->user_fs_base = 0;
    t->user_gs_base = 0;
    t->pending_fault_vector = 0;
    t->state = ThreadState::Runnable;
    return 0;
}

class TCB : public KernelObject, public PhysicalAddressProvider {
private:
    Thread* thread_;
    bool owned_;  // If true, TCB owns the thread and will destroy it on destruction

public:
    TCB(Thread* thread, bool owned,
        void (*queue_fn)(void*, Thread*) = nullptr, void* scheduler = nullptr,
        bool untyped = false)
        : KernelObject(ObjectType::TCB, untyped),
          thread_(thread), owned_(owned) {
        (void)queue_fn; (void)scheduler;
    }

    TCB(Thread* thread, bool owned,
        void (*queue_thread_fn)(Thread*),
        bool untyped = false)
        : KernelObject(ObjectType::TCB, untyped),
          thread_(thread), owned_(owned) {
        (void)queue_thread_fn;
    }

    ~TCB() override {
        if (thread_) {
            Thread* t = thread_;
            if (owned_) {
                if (!is_untyped_backed_) {
                    delete t;
                    thread_ = nullptr;
                    return;
                } else {
                    t->~Thread();
                }
            } else {
                t->detach_ipc_wait_state();
                consume_or_release_recv_placeholder(t);
                cleanup_ipc_send_slot(t);
                unregister_thread(t);
            }
            t->state = ThreadState::Dead;
            thread_ = nullptr;
        }
    }

    Thread* getThread() const { return thread_; }
    std::uint64_t getThreadId() const { return thread_ ? thread_->id : 0; }

    void setFaultEndpoint(Endpoint* ep) {
        if (thread_) {
            thread_->fault_ep = ep;
        }
    }

    Endpoint* getFaultEndpoint() const {
        return thread_ ? thread_->fault_ep : nullptr;
    }

    void setSchedNotification(Notification* notif, std::uint64_t badge) {
        if (thread_) {
            thread_->sched_notif = notif;
            thread_->sched_badge = badge;
        }
    }

    Notification* getSchedNotification() const {
        return thread_ ? thread_->sched_notif : nullptr;
    }

    std::uint64_t getSchedBadge() const {
        return thread_ ? thread_->sched_badge : 0;
    }

    // Cancel blocked IPC and revoke pending replies
    bool cancel_ipc() {
        if (!thread_) return false;
        return thread_->cancel_ipc();
    }

    // Get accumulated CPU cycles (O(1))
    std::uint64_t get_total_cpu_cycles() const {
        if (!thread_) return 0;
        return thread_->total_cpu_cycles;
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
