#include "core/syscall/InvocationHelpers.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/ipc/DeferredSignalList.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/Kernel.hpp"
#include "core/KernelUtils.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Scheduler.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

namespace {

DispatchDecision handle_send_endpoint_call(
    Thread* cur, TrapFrame* tf, CapSlot* sender_ep_slot, SchedNode* cur_sched) {
    auto ep_opt = CapSlotRefOf<SendEndpointData>::try_from(sender_ep_slot);
    if (!ep_opt || !(*ep_opt)->endpoint) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
        return {cur};
    }
    auto ep_cap = *ep_opt;
    Endpoint* ep = ep_cap->endpoint.get();

    std::uint64_t rsi = tf->rsi;
    std::uint64_t rdx = tf->rdx;
    std::uint64_t r10 = tf->r10;
    std::uint64_t r8  = tf->r8;
    std::uint64_t r9  = tf->r9;
    std::uint64_t r12 = tf->r12;
    std::uint64_t recv_cptr = tf->r13;
    std::uint64_t raw_rax = tf->rax;
    IpcSendCapMode cap_mode = get_ipc_cap_mode(raw_rax);
    std::uint64_t send_cptr = (cap_mode != IpcSendCapMode::NONE) ? r12 : CPTR_NULL;

    SchedNode* sched_to_lend = cur_sched;
    CapSlot* send_src_slot = nullptr;

    if (cap_mode != IpcSendCapMode::NONE) {
        ValidatedSendCap send_val = validate_ipc_send_cap(cur, send_cptr, sender_ep_slot, {
            .allow_grant_reply = false,
            .require_cnode_remove = false,
            .require_receiver_grant = true,
        });
        if (send_val.tier1_err != 0) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(send_val.tier1_err));
            return {cur};
        }
        send_src_slot = send_val.slot;
    }

    bool nonblock = is_nonblock(raw_rax) || (ep_cap->mode == static_cast<std::uint64_t>(ChannelMode::CALL_NONBLOCK));
    if (nonblock && !ep->has_recv_waiters()) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK));
        return {cur};
    }

    OutputSlotResult recv_val = validate_recv_slot(cur, recv_cptr);
    if (recv_val.tier1_err != 0) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(recv_val.tier1_err));
        return {cur};
    }

    cur->ipc_has_send_cap = false;
    cur->ipc_send_flags = 0;
    if (cap_mode != IpcSendCapMode::NONE) {
        if (!cur->ipc_send_slot.is_null()) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            return {cur};
        }
        auto derived = send_src_slot->derive_unchecked();
        if (!derived) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            return {cur};
        }
        cur->ipc_send_slot = std::move(*derived);
        cur->ipc_has_send_cap = true;
        cur->ipc_send_flags = (cap_mode == IpcSendCapMode::COPY_REVOKE) ? IPC_SEND_FLAG_AUTOREVOKE : 0;
    }

    Thread* receiver = nullptr;
    DetachedCapSlot old_recv_wait{};
    {
        SpinlockGuard g_ep(ep->state_lock());
        receiver = ep->pop_recv_waiter_locked();
        if (receiver) {
            SpinlockGuard g_r(receiver->state_lock());
            if (!receiver->ipc_wait_cslot.is_null()) {
                ByteSpinlockGuard g_cdt(ep->cdt_lock(), LockRank::Rank6_Cdt, "ipc_call_pop_recv_cdt");
                receiver->ipc_wait_cslot.detach_into(old_recv_wait);
            }
        }
    }
    old_recv_wait.reset();

    std::uint64_t sender_badge = ep_cap->badge;
    cur->reply_grant_allowed = ep_cap.has_comm_right(CommRights::GRANT) ||
                               ep_cap.has_comm_right(CommRights::GRANT_REPLY);
    cur->ipc_badge = sender_badge;

    if (recv_val.slot) {
        ByteSpinlockGuard g_slot(recv_val.slot->slot_lock(), LockRank::Rank1_CapSlot, "ipc_call_ph_slot");
        ByteSpinlockGuard g_ph(cur->recv_placeholder_root.cdt_lock(), LockRank::Rank6_Cdt, "ipc_call_ph_cdt");
        place_recv_placeholder(cur, recv_val.slot);
    }

    if (receiver) {
        CapSlot* server_recv_slot = consume_or_release_recv_placeholder(receiver);
        bool cap_transferred = false;
        if (cur->ipc_has_send_cap && server_recv_slot != nullptr && server_recv_slot->is_null()) {
            if (auto derived = cur->ipc_send_slot.derive_unchecked()) {
                *server_recv_slot = std::move(*derived);
                cap_transferred = true;
            }
        }
        IpcPayload out_payload{rsi, rdx, r10, r8, r9, (cap_mode == IpcSendCapMode::NONE) ? r12 : 0ULL};
        set_ipc_message_result(receiver, cap_transferred ? IPC_FLAG_ATTACH_CAP : 0, sender_badge, out_payload);

        CallNode* root = (cur->call_root != nullptr) ? cur->call_root : static_cast<CallNode*>(cur);
        cur->call_root = root;
        cur->call_next = receiver;
        receiver->call_prev = cur;
        receiver->call_next = nullptr;
        receiver->call_root = root;
        receiver->call_leaf = nullptr;
        root->call_leaf = receiver;

        cur->state = ThreadState::BlockedOnCall;
        cur->blocking_ep = nullptr;

        unblock_thread_raw(receiver);
        return {receiver};
    }

    // Server not waiting
    DeferredSignalList deferred{};
    {
        SpinlockGuard g_ep(ep->state_lock());
        SpinlockGuard g_t(cur->state_lock());
        cur->state = ThreadState::BlockedOnCall;
        cur->blocking_ep = ep;
        {
            ByteSpinlockGuard g_cdt(ep->cdt_lock(), LockRank::Rank6_Cdt, "ipc_call_waiter_cdt");
            cur->ipc_wait_cslot = SendEndpointData::create_bound_send_waiter(ep_cap, cur);
        }
        ep->add_send_waiter_locked(cur);
        ep->collect_bound_notif_locked(deferred);
    }
    deferred.flush();

    std::uint64_t now = oz::x86_64::rdtsc();
    Thread* next = Kernel::instance().getScheduler().popSchedNodeAndReturnToCaller(
        cur, sched_to_lend, UnwindReason::Blocked, now);
    return {next};
}

DispatchDecision finalize_kernel_invocation(
    Thread* cur, SchedNode* entry_sched, const InvocationOutcome& outcome, IpcSendCapMode cap_mode) {
    Scheduler& sched = Kernel::instance().getScheduler();
    CpuLocal& cpu = get_cpu_local();
    DispatchDecision pending = sched.takePendingDestructionDecision();

    if (outcome.decided) {
        return outcome.decision;
    }

    // Phase A: 呼び出し元が生存し、かつ返信を書き込む操作なら TrapFrame へ書き込む
    if (outcome.write_reply && cpu.current_thread == cur) {
        if (outcome.tier1_error) {
            set_ipc_status_only(cur, outcome.payload.data[0]);
        } else {
            set_invocation_result(cur, outcome.payload, outcome.cap_attached, cap_mode != IpcSendCapMode::NONE);
        }
    }

    // Phase B: SchedNode 主体 (current_domain->running_sched) で次スレッドまたは巻き戻しを決定
    return sched.resolveCurrentDispatch(cur, entry_sched, pending);
}

} // namespace

DispatchDecision sys_call_handler(Thread* cur, TrapFrame* tf) {
    if (!cur || !tf) return {nullptr};

    SchedNode* cur_sched = cur->get_active_sched();
    if (!cur_sched) {
        kernel_panic("sys_ipc invoked without active sched_node");
    }

    std::uint64_t rdi = tf->rdi;
    std::uint64_t rsi = tf->rsi;
    std::uint64_t rdx = tf->rdx;
    std::uint64_t r10 = tf->r10;
    std::uint64_t r8  = tf->r8;
    std::uint64_t r9  = tf->r9;
    std::uint64_t r12 = tf->r12;
    std::uint64_t recv_cptr = tf->r13;
    std::uint64_t raw_rax = tf->rax;
    IpcSendCapMode cap_mode = get_ipc_cap_mode(raw_rax);

    ResolvedSlot resolved = resolve_cslot(cur, rdi);
    if (resolved.error != 0) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(resolved.error));
        return {cur};
    }
    if (!resolved.slot || resolved.slot->is_null()) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
        return {cur};
    }
    if (resolved.slot->type() == CapType::Placeholder) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
        return {cur};
    }

    if (resolved.slot->type() == CapType::SendEndpoint) {
        return handle_send_endpoint_call(cur, tf, resolved.slot, cur_sched);
    }

    // Kernel Object Invocation
    InvocationOutcome outcome{};
    {
        std::optional<PinnedCap> pin_opt{};
        {
            ByteSpinlockGuard g_slot(resolved.slot->slot_lock(), LockRank::Rank1_CapSlot, "pin_receiver");
            pin_opt = PinnedCap::try_from(*resolved.slot);
        }
        if (!pin_opt) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
            return {cur};
        }
        PinnedReceiver receiver{
            std::move(*pin_opt),
            std::move(resolved.parent_cnode),
            resolved.slot,
            resolved.parent_rights,
        };
        InvocationArgs args = make_invocation_args(rdi, rsi, rdx, r10, r8, r9, r12, recv_cptr, raw_rax);
        outcome = dispatch_kernel_invocation(cur, receiver, args);
    }
    ASSERT_NO_LOCKS_HELD();
    return finalize_kernel_invocation(cur, cur_sched, outcome, cap_mode);
}

} // namespace oz
