#pragma once
#include <cstdint>
#include <oz/Cptr.hpp>
#include "core/ExecutionContext.hpp"
#include "core/Channel.hpp"
#include "core/SavedInterruptFrame.hpp"
#include "core/Baton.hpp"

namespace oz {

class Endpoint;
using ChannelEndpoint = Endpoint;
class Notification;
class IRQHandler;

class alignas(64) Thread : public ExecutionContext {
public:
    Thread* next{nullptr};              // Optional linked list pointer
    Thread* next_waiter{nullptr};       // For Notification wait queue / Channel wait queue

    Endpoint* fault_ep{nullptr};

    // Parent scheduler notification
    Notification* sched_notif{nullptr};
    std::uint64_t sched_badge{0};

    // Hardware IRQ handler state
    IRQHandler* bound_irq_handler{nullptr};    // Bound IRQHandler (optional)
    Notification* bound_notification{nullptr}; // Timeout notification destination
    SavedInterruptFrame saved_frame{};          // Preempted context frame during IRQ handling
    Thread* next_nested_irq{nullptr};           // Nested IRQ stack link

    // Baton Scheduling Context (Dual Baton Model)
    Baton* own_baton{nullptr};          // Thread's own baton (set via TCBOp::BindBaton)
    Baton* borrowed_baton{nullptr};     // Baton borrowed from sys_call client or hardware IRQ

    Thread* reply_target{nullptr};      // Pending Reply destination client
    Thread* pending_server{nullptr};    // Server thread currently holding this client's baton

    // IPC CNode Windows (Hybrid Cap Transfer ABI)
    std::uint64_t send_cnode_cptr{CPTR_ROOT};
    std::uint64_t recv_cnode_cptr{CPTR_ROOT};
    bool reply_grant_allowed{false};

    // Minimal continuation / fault state (all registers live directly in trap_frame)
    std::uint64_t fault_addr{0};
    std::uint64_t ipc_badge{0};
    std::uint64_t fault_badge{0};
    bool          ipc_has_grant{false};
    std::uint8_t  pending_fault_vector{0};

    Baton* get_active_baton() const override {
        return borrowed_baton ? borrowed_baton : own_baton;
    }

    inline bool is_irq_handling() const {
        return borrowed_baton && borrowed_baton->is_irq_baton;
    }

    Endpoint* blocking_ep{nullptr};

    bool detach_ipc_wait_state();
    bool cancel_ipc_raw();
    bool cancel_ipc();

    explicit Thread(std::uint64_t id,
                    PhysicalAddress<PageTable> pml4_phys = PhysicalAddressProvider::nullPhysicalAddress<PageTable>());
    ~Thread() override;

    bool isInterruptThread() const override { return false; }
};

inline void set_invocation_result_words(Thread* t, std::uint64_t d0 = 0, std::uint64_t d1 = 0,
                                        std::uint64_t d2 = 0, std::uint64_t d3 = 0, std::uint64_t d4 = 0) {
    if (!t) return;
    t->trap_frame.rax = 0;
    t->trap_frame.rdi = 0;
    t->trap_frame.rsi = d0;
    t->trap_frame.rdx = d1;
    t->trap_frame.r10 = d2;
    t->trap_frame.r8  = d3;
    t->trap_frame.r9  = d4;
}

inline void set_baton_switch_result(Thread* caller, SchedReason reason, std::uint64_t detail_rdx = 0) {
    set_invocation_result_words(caller, static_cast<std::uint64_t>(reason), detail_rdx);
}

inline void set_ipc_status_only(Thread* dst, std::uint64_t rax_status) {
    if (!dst || dst->trap_frame.trap_num != TRAP_NUM_SYSCALL) {
        return; // Protect user registers of #PF Fault IPC waiter
    }
    dst->trap_frame.rax = rax_status;
}

void register_thread(Thread* t);
void unregister_thread(Thread* t);
Thread* get_thread_by_id(std::uint64_t id);
void dump_threads();

void for_each_registered_thread_impl(void (*callback)(Thread*, void*), void* data);

template <typename Fn>
inline void for_each_registered_thread(Fn&& fn) {
    auto cb = [](Thread* t, void* user) {
        (*reinterpret_cast<std::decay_t<Fn>*>(user))(t);
    };
    for_each_registered_thread_impl(cb, const_cast<void*>(reinterpret_cast<const void*>(&fn)));
}

} // namespace oz
