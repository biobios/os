#pragma once
#include <cstdint>
#include <oz/Cptr.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/SyscallNumbers.hpp>
#include "arch/x86_64/TrapFrame.hpp"
#include "core/cap/CNode.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/mem/PageTableObject.hpp"

namespace oz {

class Endpoint;
class Notification;
class DeferredSignalList;
class DetachedCapSlot;
class Thread;
struct DispatchDecision;

void unblock_thread_raw(Thread* t);
void unblock_thread(Thread* t);
Thread* get_current_context();

enum class ThreadState : std::uint8_t {
    Runnable,
    BlockedOnRecv,
    BlockedOnCall,
    BlockedOnNotif,
    BlockedOnFault
};

inline constexpr std::uint8_t IPC_SEND_FLAG_AUTOREVOKE = (1u << 0);

struct alignas(16) FpuState {
    std::uint8_t raw[512]{};

    void reset() {
        __builtin_memset(raw, 0, sizeof(raw));
        // x86_64 architectural reset values:
        // FCW (offset 0, 2B) = 0x037F (mask all x87 exceptions, 64-bit precision)
        raw[0] = 0x7F;
        raw[1] = 0x03;
        // MXCSR (offset 24, 4B) = 0x1F80 (mask all SIMD exceptions)
        raw[24] = 0x80;
        raw[25] = 0x1F;
    }
};
static_assert(sizeof(FpuState) == 512 && alignof(FpuState) == 16);

struct CallNode {
    SchedNode* own_sched{nullptr}; // Own SchedNode (set via TCBOp::BindSchedNode)
    CallNode*  call_root{nullptr}; // Call chain root (nullptr when not in chain)
    CallNode*  call_prev{nullptr}; // Upstream caller node (replaces reply_target)
    CallNode*  call_next{nullptr}; // Downstream callee node (replaces pending_server)
    CallNode*  call_leaf{nullptr}; // Current leaf callee (maintained on call_root; nullptr when not in chain)
};
static_assert(sizeof(CallNode) == 40, "CallNode size must remain 40 bytes");

class alignas(64) Thread : public ObjectHeader, public CallNode {
public:
    mutable Spinlock<LockClass::TCB> state_lock_{"tcb_state"};

    std::uint64_t id{0};
    ThreadState state{ThreadState::Runnable};

    TrapFrame trap_frame{};
    std::uint64_t user_fs_base{0};
    std::uint64_t user_gs_base{0};

    CNodeSlot root_cslot{};

    // SchedNode Scheduling Context (v2 Independent Capability Model)
    std::uint64_t last_switched_in{0};
    std::uint64_t last_consumed_tsc{0};
    std::uint64_t total_cpu_tsc{0};

    Thread* next{nullptr};              // Optional linked list pointer
    Thread* next_waiter{nullptr};       // For Notification wait queue / Endpoint wait queue

    static constexpr bool is_blocked_state(ThreadState s) noexcept {
        return s == ThreadState::BlockedOnNotif ||
               s == ThreadState::BlockedOnRecv ||
               s == ThreadState::BlockedOnCall ||
               s == ThreadState::BlockedOnFault;
    }

    ThreadState load_state_acquire() const noexcept {
        return static_cast<ThreadState>(
            __atomic_load_n(reinterpret_cast<const std::uint8_t*>(&state), __ATOMIC_ACQUIRE));
    }

    bool is_blocked() const noexcept {
        return is_blocked_state(load_state_acquire());
    }

    bool is_ipc_blocked() const {
        return state == ThreadState::BlockedOnRecv ||
               state == ThreadState::BlockedOnCall ||
               state == ThreadState::BlockedOnNotif;
    }

    bool has_sched_node() const { return get_active_sched() != nullptr; }

    bool is_in_fault_ipc() const {
        return trap_frame.trap_num != TRAP_NUM_SYSCALL;
    }

    // IPC reply authorization & Phase 2 continuation state
    bool reply_grant_allowed{false};
    bool ipc_reply_completed{false};

    // Minimal continuation / fault state (all registers live directly in trap_frame)
    std::uint64_t fault_addr{0};
    std::uint64_t ipc_badge{0};
    bool          ipc_has_send_cap{false};
    std::uint8_t  ipc_send_flags{0};

    inline PhysFrame get_pml4_phys() const {
        const auto* cap = vspace_cslot.get();
        return (cap && cap->self_pt) ? cap->self_pt->phys_addr() : PhysFrame::null();
    }

    inline Endpoint* get_fault_ep() const {
        const auto* cap = fault_ep_cslot.get();
        return cap ? cap->endpoint.get() : nullptr;
    }
    inline std::uint64_t get_fault_badge() const {
        const auto* cap = fault_ep_cslot.get();
        return cap ? cap->badge : 0;
    }
    inline Endpoint* resolve_fault_ep(std::uint8_t vec) const {
        if (vec >= 32) return nullptr;
        std::uint32_t bit = (1u << vec);
        if ((bit & USER_FAULT_EXCEPTION_MASK) == 0 || (fault_ep_mask & bit) == 0) {
            return nullptr;
        }
        return get_fault_ep();
    }
    inline Notification* get_fault_notif() const {
        const auto* cap = fault_notif_cslot.get();
        return cap ? cap->notification.get() : nullptr;
    }
    inline NotifMask get_fault_notif_mask() const {
        const auto* cap = fault_notif_cslot.get();
        return cap ? NotifMask{cap->mask[0], cap->mask[1]} : NotifMask{};
    }
    bool collect_fault_notif_locked(DeferredSignalList& out) const;
    void log_unhandled_fault() const;
    void signal_fault_notif();
    void notify_or_log_fault();

    Spinlock<LockClass::TCB>& state_lock() const noexcept { return state_lock_; }

    static void on_vspace_cslot_released(Thread* t, PageTableObject* old_pt);
    static void on_fault_ep_cslot_released(Thread* t, Endpoint* old_ep);
    static void on_own_sched_cslot_released(Thread* t, SchedNode* old_sched);
    static void on_own_sched_binding_released(Thread* t, SchedNode* old_sched);

    inline SchedNode* get_active_sched() const {
        if (call_next != nullptr) {
            // Lent execution authority to callee (BlockedOnCall)
            return nullptr;
        }
        if (call_prev != nullptr) {
            // Call chain leaf: driven by call_root->own_sched (normal root or virtual IRQ root)
            return call_root ? call_root->own_sched : nullptr;
        }
        return own_sched;
    }

    inline bool is_call_root() const {
        return call_root == static_cast<const CallNode*>(this) &&
               call_prev == nullptr &&
               call_next != nullptr;
    }

    inline bool is_call_leaf() const {
        return call_prev != nullptr && call_next == nullptr;
    }

    inline Thread* get_call_leaf() {
        return call_leaf != nullptr ? static_cast<Thread*>(call_leaf) : this;
    }

    inline const Thread* get_call_leaf() const {
        return call_leaf != nullptr ? static_cast<const Thread*>(call_leaf) : this;
    }

    inline bool is_dispatchable() const noexcept {
        return load_state_acquire() == ThreadState::Runnable;
    }

    inline void init_user_context(std::uint64_t rip, std::uint64_t user_rsp) {
        trap_frame = TrapFrame{};
        trap_frame.rip = rip;
        trap_frame.cs = USER_CS_SELECTOR;
        trap_frame.rflags = USER_RFLAGS_FIXED;
        trap_frame.rsp = user_rsp;
        trap_frame.ss = USER_DS_SELECTOR;
        trap_frame.trap_num = TRAP_NUM_SYSCALL;
        user_fs_base = 0;
        user_gs_base = 0;
        fault_addr = 0;
        fpu_state.reset();
    }

    FpuState fpu_state{};
    Endpoint* blocking_ep{nullptr};
    Notification* blocking_notif{nullptr};
    CdtRoot recv_placeholder_root{};
    CapSlot ipc_send_slot{};
    CapSlot ipc_wait_cslot{};
    BoundVSpaceSlot   vspace_cslot{};
    BoundFaultEpSlot  fault_ep_cslot{};
    SendNotifSlot     fault_notif_cslot{};
    BoundOwnSchedSlot own_sched_cslot{};

    SchedNode* get_bound_own_sched() const {
        const auto* cap = own_sched_cslot.get();
        return cap ? cap->sched_node.get() : nullptr;
    }

    void detach_own_sched_binding();

    std::uint32_t fault_ep_mask{0};
    TcbFaultInfo last_fault{};

    inline void capture_fault_info() {
        last_fault.vector     = trap_frame.trap_num;
        last_fault.error_code = trap_frame.error_code;
        last_fault.fault_addr = fault_addr;
        last_fault.rip        = trap_frame.rip;
        last_fault.rsp        = trap_frame.rsp;
    }

    inline void clear_fault_info() {
        last_fault = TcbFaultInfo{};
    }

    bool detach_ipc_wait_state();
    bool cancel_ipc_raw();
    bool cancel_ipc(bool allow_auto_revoke = false);

    explicit Thread(std::uint64_t id);
    ~Thread();
};

inline ResolvedSlot resolve_cslot(Thread* ctx, std::uint64_t packed_cptr) {
    if (!ctx) {
        return {{}, nullptr, CapRights::NONE, SYS_ERR_INVALID};
    }
    if (packed_cptr == CPTR_ROOT) {
        return {{}, &ctx->root_cslot.slot(), CapRights::NONE, 0};
    }
    return resolve_cslot(ctx->root_cslot.slot(), packed_cptr, CapRights::NONE);
}

static_assert(alignof(Thread) == 64, "Thread must be 64-byte aligned");
static_assert((alignof(Thread) % alignof(TrapFrame)) == 0,
              "Thread alignment must satisfy TrapFrame alignment");
static_assert(alignof(Thread) <= 4096, "Thread alignment must not exceed 4 KiB");
static_assert(!__is_polymorphic(Thread), "Thread/TCB must be non-polymorphic");
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert((__builtin_offsetof(Thread, fpu_state) % 16) == 0,
              "Thread::fpu_state must be 16-byte aligned for fxsave64/fxrstor64");
#pragma GCC diagnostic pop

inline CapSlot* consume_or_release_recv_placeholder_locked_tcb(
    Thread* tcb, DetachedCapSlot& out_detached) {
    if (!tcb) return nullptr;
    SpinlockGuard g_ph(
        tcb->recv_placeholder_root.cdt_lock(), "tcb_placeholder_cdt");
    CdtLink* node = tcb->recv_placeholder_root.first_child();
    if (!node) return nullptr;
    auto* ph = reinterpret_cast<CapSlot*>(node);
    if (auto* ph_data = ph->as<PlaceholderData>()) {
        ph_data->owner_thread = nullptr;
    }
    ph->detach_into(out_detached);
    return ph;
}

inline CapSlot* consume_or_release_recv_placeholder(Thread* tcb) {
    if (!tcb) return nullptr;
    DetachedCapSlot detached{};
    CapSlot* ph = consume_or_release_recv_placeholder_locked_tcb(tcb, detached);
    detached.reset();
    return ph;
}

inline void place_recv_placeholder(Thread* tcb, CapSlot* slot) {
    if (!tcb || !slot) return;
    *slot = CapSlot::create<PlaceholderData>(&tcb->recv_placeholder_root, CapRights::NONE, tcb);
}

inline void cleanup_ipc_send_slot(Thread* tcb, bool allow_auto_revoke = false) {
    if (!tcb) return;
    bool auto_revoke = allow_auto_revoke && ((tcb->ipc_send_flags & IPC_SEND_FLAG_AUTOREVOKE) != 0);
    tcb->ipc_has_send_cap = false;
    tcb->ipc_send_flags = 0;
    if (!tcb->ipc_send_slot.is_null()) {
        if (auto_revoke) {
            RefPtr<Thread> tcb_pin = (tcb->get_ref_count() > 0) ? ref_from_this(tcb) : RefPtr<Thread>{};
            tcb->ipc_send_slot.revoke_children();
            tcb->ipc_send_slot.reset();
            return;
        }
        tcb->ipc_send_slot.reset();
    }
}

inline Thread* as_thread(CallNode* n) {
    return n ? static_cast<Thread*>(n) : nullptr;
}

inline const Thread* as_thread(const CallNode* n) {
    return n ? static_cast<const Thread*>(n) : nullptr;
}

inline CallNode* find_call_leaf(CallNode* t) {
    if (!t) return nullptr;
    while (t->call_next) {
        t = t->call_next;
    }
    return t;
}

inline SchedNode* get_call_chain_sched(const CallNode* t) {
    if (!t || !t->call_root) return nullptr;
    return t->call_root->own_sched;
}

void promote_call_subchain(CallNode* new_root, DeferredSignalList* out_deferred = nullptr);
std::int64_t cut_call_chain_after(CallNode* s, Thread* cur = nullptr, DeferredSignalList* out_deferred = nullptr);
bool teardown_call_chain_on_death(Thread* t, bool set_pending_decision);

inline void set_invocation_result_words(Thread* t, std::uint64_t d0 = 0, std::uint64_t d1 = 0,
                                        std::uint64_t d2 = 0, std::uint64_t d3 = 0, std::uint64_t d4 = 0,
                                        std::uint64_t d5 = 0) {
    if (!t || t->is_in_fault_ipc()) return;
    t->trap_frame.rax = 0;
    t->trap_frame.rdi = 0;
    t->trap_frame.rsi = d0;
    t->trap_frame.rdx = d1;
    t->trap_frame.r10 = d2;
    t->trap_frame.r8  = d3;
    t->trap_frame.r9  = d4;
    t->trap_frame.r12 = d5;
}

inline void set_ipc_status_only(Thread* dst, std::uint64_t rax_status) {
    if (!dst || dst->is_in_fault_ipc()) {
        return; // Protect user registers of Fault IPC waiter
    }
    dst->trap_frame.rax = rax_status;
}

inline void enter_blocked_on_fault_locked(
    Thread* t, DeferredSignalList& out_deferred, bool& out_need_log) {
    if (!t) return;
    t->capture_fault_info();
    t->state = ThreadState::BlockedOnFault;
    if (!t->collect_fault_notif_locked(out_deferred)) {
        out_need_log = true;
    }
}

inline void enter_blocked_on_fault_from_ipc_cancel(Thread* t) {
    if (!t) return;
    DeferredSignalList deferred{};
    bool need_log = false;
    {
        SpinlockGuard g(t->state_lock());
        enter_blocked_on_fault_locked(t, deferred, need_log);
    }
    if (need_log) {
        t->log_unhandled_fault();
    } else {
        deferred.flush();
    }
}

inline void complete_ipc_cancel_status_locked(
    Thread* dst, DeferredSignalList& out_deferred, bool& out_need_log,
    int base_err = static_cast<int>(SYS_ERR_CANCELLED)) {
    if (!dst) return;
    bool apply_offset = dst->ipc_reply_completed;
    dst->ipc_reply_completed = false;
    if (!dst->is_in_fault_ipc()) {
        int code = apply_offset ? make_recv_phase_error(base_err) : base_err;
        dst->trap_frame.rax = static_cast<std::uint64_t>(static_cast<std::int64_t>(code));
    } else {
        enter_blocked_on_fault_locked(dst, out_deferred, out_need_log);
    }
}

inline void complete_ipc_cancel_status(Thread* dst, int base_err = static_cast<int>(SYS_ERR_CANCELLED)) {
    if (!dst) return;
    DeferredSignalList deferred{};
    bool need_log = false;
    {
        SpinlockGuard g(dst->state_lock());
        complete_ipc_cancel_status_locked(dst, deferred, need_log, base_err);
    }
    if (need_log) {
        dst->log_unhandled_fault();
    } else {
        deferred.flush();
    }
}

} // namespace oz
