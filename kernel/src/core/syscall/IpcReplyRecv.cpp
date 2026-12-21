#include "core/syscall/InvocationHelpers.hpp"
#include "core/sched/CartesianTree.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/Kernel.hpp"
#include "core/KernelUtils.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Scheduler.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

namespace {

struct OwnSchedNotifyGuard {
    Thread* cur{nullptr};
    SchedNode* saved_own{nullptr};
    SchedNodeDispatchState own_before{SchedNodeDispatchState::Unready};

    explicit OwnSchedNotifyGuard(Thread* t)
        : cur(t),
          saved_own(t ? t->own_sched : nullptr),
          own_before(saved_own ? saved_own->dispatch_state() : SchedNodeDispatchState::Unready) {}

    void commit_if_alive() const {
        Thread* now_cur = get_cpu_local().current_thread;
        if (now_cur == cur &&
            cur->own_sched == saved_own && saved_own != nullptr &&
            own_before == SchedNodeDispatchState::Unready &&
            saved_own->dispatch_state() == SchedNodeDispatchState::Ready) {
            saved_own->signal_bound_notif();
        }
    }
};

struct ReplyPhaseResult {
    bool early_return{false};
    DispatchDecision decision{};
    bool relinquished{false};
    bool replied_to_irq{false};
    DispatchDecision next_dec{};
};

ReplyPhaseResult handle_irq_reply_phase(
    Thread* cur,
    CallNode* prev_node,
    SchedNode* b_sched,
    IpcSendCapMode cap_mode,
    std::uint64_t now)
{
    ReplyPhaseResult res{};
    if (cap_mode != IpcSendCapMode::NONE) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
        res.early_return = true;
        res.decision = {cur};
        return res;
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    IRQHandler* irq = IRQHandler::from_virtual_root(prev_node);

    sched.chargeAndPause(cur, now);
    if (b_sched) {
        cartesianPushDownPathTo(b_sched);
    }

    prev_node->call_next = nullptr;
    prev_node->call_root = nullptr;
    cur->call_prev = nullptr;
    cur->call_root = nullptr;

    if (irq && irq->inflight_handler == cur) {
        irq->inflight_handler = nullptr;
    }

    bool exhausted = (b_sched && b_sched->remaining_us == 0);
    sched.popIrqDomainOnReply(b_sched);

    if (irq && exhausted) {
        irq->mask();
        cdt_revoke_children(&irq->ep_cap_root);
        irq->notifyBudgetExhausted();
    } else if (irq) {
        if (irq->ep_cap_root.first_child() != nullptr && irq->irq_endpoint.is_server_alive()) {
            irq->unmask();
        } else {
            irq->mask();
        }
    }

    res.relinquished = true;
    res.replied_to_irq = true;
    res.next_dec = sched.resolveCurrentDispatch(nullptr, nullptr, {});
    return res;
}

ReplyPhaseResult handle_normal_reply_phase(
    Thread* cur,
    CallNode* prev_node,
    Thread* client,
    SchedNode* b_sched,
    IpcSendCapMode cap_mode,
    std::uint64_t send_cptr,
    const IpcPayload& in_payload)
{
    ReplyPhaseResult res{};
    Scheduler& sched = Kernel::instance().getScheduler();

    // Step 1: Pre-validation (no side effects)
    Capability* src_slot = nullptr;
    bool is_copy_delete = (cap_mode == IpcSendCapMode::COPY_DELETE);
    if (cap_mode != IpcSendCapMode::NONE) {
        if (send_cptr == CPTR_NULL) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
            res.early_return = true;
            res.decision = {cur};
            return res;
        }
        if (!client->reply_grant_allowed) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            res.early_return = true;
            res.decision = {cur};
            return res;
        }
        ResolvedSlot src_res = resolve_cslot(cur, send_cptr);
        if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(
                src_res.error != 0 ? src_res.error : SYS_ERR_INVALID));
            res.early_return = true;
            res.decision = {cur};
            return res;
        }
        if (src_res.slot->type() == CapType::Placeholder) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
            res.early_return = true;
            res.decision = {cur};
            return res;
        }
        if (is_copy_delete) {
            if (!src_res.parent_rights.has_object(ObjectRights::CNode::REMOVE)) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                res.early_return = true;
                res.decision = {cur};
                return res;
            }
        }
        if (!src_res.slot->can_duplicate() ||
            (!src_res.slot->rights().has(CommRights::GRANT) &&
             !src_res.slot->rights().has(CommRights::GRANT_REPLY))) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            res.early_return = true;
            res.decision = {cur};
            return res;
        }
        src_slot = src_res.slot;
    }

    bool client_has_send_cap = client->ipc_has_send_cap || !client->ipc_send_slot.is_null();
    std::uint64_t client_id = client->id;

    {
        // Step 2: Stack temporary derivation (placeholder is consumed uniformly in Step 5)
        Capability reply_cap_temp;
        if (cap_mode != IpcSendCapMode::NONE) {
            cap_derive_temp(src_slot, &reply_cap_temp);
        }

        // Step 3: Commit client TrapFrame (IPC_FLAG_ATTACH_CAP is deferred until Step 5) & return SchedNode
        IpcPayload out_payload = in_payload;
        if (cap_mode != IpcSendCapMode::NONE) {
            out_payload.data[5] = 0; // Anti-leak
        }
        set_ipc_message_result(client, 0, 0, out_payload);

        prev_node->call_next = nullptr;
        if (prev_node->call_prev == nullptr) {
            prev_node->call_root = nullptr;
        }
        cur->call_prev = nullptr;
        cur->call_root = nullptr;

        if (b_sched) {
            b_sched->thread = client;
        }
        unblock_thread_raw(client);
        res.relinquished = true;
        res.next_dec = {client};

        // Step 4: CopyDelete BEFORE cleanup_ipc_send_slot
        if (is_copy_delete && src_slot) {
            cdt_remove_and_reparent(src_slot);
        }

        // Step 5: Uniform cleanup_ipc_send_slot, then consume placeholder & transfer cap if alive
        bool client_alive = (client_id != 0 && get_thread_by_id(client_id) == client);
        if (client_alive) {
            cleanup_ipc_send_slot(client);
            client_alive = (get_thread_by_id(client_id) == client);
            if (client_alive) {
                Capability* client_recv_slot = consume_or_release_recv_placeholder(client);
                if (!reply_cap_temp.is_null() && client_recv_slot && client_recv_slot->is_null()) {
                    if (cap_ipc_derive_slot(&reply_cap_temp, client_recv_slot)) {
                        set_ipc_status_only(client, IPC_FLAG_ATTACH_CAP);
                    }
                }
            }
        }
    }

    // Step 6: Continuation-Passing self/client destruction & VSpace eviction exit
    if (is_copy_delete || client_has_send_cap || cap_mode != IpcSendCapMode::NONE) {
        DispatchDecision pending_dec = sched.takePendingDestructionDecision();
        res.next_dec = sched.resolveCurrentDispatch(nullptr, nullptr, pending_dec);

        Thread* now_cur = get_cpu_local().current_thread;
        if (now_cur != cur) {
            res.early_return = true;
            res.decision = res.next_dec;
            return res;
        }
    }

    return res;
}

bool try_rendezvous_send_waiter(
    Thread* cur,
    Endpoint* ep,
    const OutputSlotResult& recv_val,
    const ReplyPhaseResult& p1,
    std::uint64_t now,
    const OwnSchedNotifyGuard& own_guard,
    DispatchDecision& out_decision)
{
    Scheduler& sched = Kernel::instance().getScheduler();
    while (Thread* sender = ep->pop_send_waiter()) {
        sender->blocking_ep = nullptr;

        bool is_fault_sender = sender->is_in_fault_ipc();
        if (!is_fault_sender && sender->ipc_has_send_cap && sender->ipc_send_slot.is_null()) {
            consume_or_release_recv_placeholder(sender);
            sender->ipc_has_send_cap = false;
            sender->ipc_send_flags = 0;
            set_ipc_status_only(sender, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
            unblock_thread(sender);
            continue;
        }

        bool cap_transferred = false;
        if (!is_fault_sender && sender->ipc_has_send_cap) {
            if (recv_val.slot != nullptr && recv_val.slot->is_null()) {
                cap_transferred = cap_ipc_derive_slot(&sender->ipc_send_slot, recv_val.slot);
            }
        }

        std::uint64_t sender_badge = is_fault_sender ? sender->get_fault_badge() : sender->ipc_badge;
        IpcPayload s_out_payload = is_fault_sender
            ? IpcPayload(sender->trap_frame.trap_num, sender->fault_addr, sender->trap_frame.error_code, sender->trap_frame.rip, sender->trap_frame.rsp, 0)
            : IpcPayload(sender->trap_frame.rsi, sender->trap_frame.rdx, sender->trap_frame.r10,
                         sender->trap_frame.r8, sender->trap_frame.r9,
                         sender->ipc_has_send_cap ? 0ULL : sender->trap_frame.r12);

        set_ipc_message_result(cur, cap_transferred ? IPC_FLAG_ATTACH_CAP : 0, sender_badge, s_out_payload);

        CallNode* root = (sender->call_root != nullptr) ? sender->call_root : static_cast<CallNode*>(sender);
        SchedNode* sender_sched = root->own_sched;
        SchedNodeNotifyTx sender_tx(resolve_notify_sched_node(sender_sched));
        sender->call_root = root;
        sender->call_next = cur;
        cur->call_prev = sender;
        cur->call_next = nullptr;
        cur->call_root = root;
        if (sender_sched) {
            sender_sched->thread = cur;
        }
        sender->state = ThreadState::BlockedOnCall;
        cur->state = ThreadState::Runnable;
        sender_tx.commit();

        if (ep->has_send_waiters()) {
            ep->signal_bound_notif();
        }

        if (p1.relinquished) {
            own_guard.commit_if_alive();
            out_decision = (p1.next_dec.next == cur)
                ? sched.resolveCurrentDispatch(nullptr, nullptr, {})
                : p1.next_dec;
            return true;
        }
        Thread* next = sched.popSchedNodeAndReturnToCaller(cur, cur->own_sched, UnwindReason::Blocked, now);
        out_decision = {next};
        return true;
    }
    return false;
}

DispatchDecision handle_recv_phase(
    Syscall sys_type,
    Thread* cur,
    std::uint64_t rdi,
    std::uint64_t recv_cptr,
    bool nonblock,
    std::uint64_t now,
    ReplyPhaseResult& p1,
    const OwnSchedNotifyGuard& own_guard)
{
    Scheduler& sched = Kernel::instance().getScheduler();
    bool reply_done = (sys_type == Syscall::ReplyRecv && p1.relinquished);
    auto return_phase2_error = [&](std::int64_t err) -> DispatchDecision {
        cur->ipc_reply_completed = false;
        std::int64_t out_err = reply_done
            ? static_cast<std::int64_t>(make_recv_phase_error(static_cast<int>(err)))
            : err;
        set_ipc_status_only(cur, static_cast<std::uint64_t>(out_err));
        if (p1.relinquished) {
            own_guard.commit_if_alive();
            return p1.next_dec;
        }
        return {cur};
    };

    Endpoint* ep = nullptr;
    ResolvedSlot ep_res = resolve_cslot(cur, rdi);
    if (ep_res.error != 0) {
        return return_phase2_error(ep_res.error);
    }
    auto ep_cap = TypedCap<RecvEndpointData>::from(ep_res.slot);
    if (!ep_cap) {
        return return_phase2_error(SYS_ERR_INVALID_TYPE);
    }
    if (!ep_cap.has_right(ObjectRights::RecvEndpoint::RECV)) {
        return return_phase2_error(SYS_ERR_PERM);
    }
    if (!ep_cap->endpoint) {
        return return_phase2_error(SYS_ERR_INVALID);
    }
    ep = ep_cap->endpoint;

    OutputSlotResult recv_val = validate_recv_slot(cur, recv_cptr);
    if (recv_val.tier1_err != 0) {
        return return_phase2_error(recv_val.tier1_err);
    }

    if (IRQHandler* irq = ep->owner_irq_handler()) {
        if (irq->inflight_handler == cur) {
            irq->inflight_handler = nullptr;
            if (irq->virtual_sched.remaining_us > 0) {
                irq->unmask();
            }
        }
    }

    DispatchDecision rendezvous_dec{};
    if (try_rendezvous_send_waiter(cur, ep, recv_val, p1, now, own_guard, rendezvous_dec)) {
        return rendezvous_dec;
    }

    if (nonblock) {
        if (ep->owner_irq_handler() == nullptr && ep->send_cap_count() == 0) {
            return return_phase2_error(SYS_ERR_PEER_CLOSED);
        }
        return return_phase2_error(SYS_ERR_WOULDBLOCK);
    }

    if (recv_val.slot) {
        place_recv_placeholder(cur, recv_val.slot);
    }

    cur->ipc_reply_completed = reply_done;
    cur->state = ThreadState::BlockedOnRecv;
    cur->blocking_ep = ep;
    ep->add_recv_waiter(cur);
    if (IRQHandler* irq = ep->owner_irq_handler()) {
        if (irq->isRegistered() && irq->hasPending() && irq->inflight_handler == nullptr &&
            !irq->is_domain_active() && irq->virtual_sched.remaining_us > 0) {
            irq->clearPending();
            irq->unmask();
            oz::x86_64::sendLAPICIPI(irq->vector);
        }
    }
    if (p1.relinquished) {
        own_guard.commit_if_alive();
        if (p1.next_dec.next == cur) {
            return sched.resolveCurrentDispatch(nullptr, nullptr, {});
        }
        return p1.next_dec;
    }
    Thread* next = sched.popSchedNodeAndReturnToCaller(cur, cur->own_sched, UnwindReason::Blocked, now);
    return {next};
}

DispatchDecision handle_reply_recv_internal(
    Syscall sys_type,
    Thread* cur,
    TrapFrame* tf)
{
    if (!cur || !tf) return {nullptr};

    SchedNode* cur_sched = cur->get_active_sched();
    if (!cur_sched) {
        kernel_panic("sys_ipc invoked without active sched_node");
    }

    if (sys_type == Syscall::Recv && cur->call_prev != nullptr) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE));
        return {cur};
    }

    OwnSchedNotifyGuard own_guard(cur);

    std::uint64_t rdi = tf->rdi;
    std::uint64_t raw_rax = tf->rax;
    IpcSendCapMode cap_mode = get_ipc_cap_mode(raw_rax);
    std::uint64_t send_cptr = (cap_mode != IpcSendCapMode::NONE) ? tf->r12 : CPTR_NULL;
    std::uint64_t recv_cptr = tf->r13;
    IpcPayload in_payload{
        tf->rsi, tf->rdx, tf->r10, tf->r8, tf->r9,
        (cap_mode == IpcSendCapMode::NONE) ? tf->r12 : 0ULL
    };
    bool nonblock = is_nonblock(raw_rax);
    std::uint64_t now = oz::x86_64::rdtsc();

    ReplyPhaseResult p1{};
    if (sys_type == Syscall::ReplyRecv || sys_type == Syscall::Reply) {
        CallNode* prev_node = cur->call_prev;
        Thread* client = as_thread(prev_node);
        SchedNode* b_sched = (prev_node != nullptr) ? get_call_chain_sched(cur) : nullptr;

        if (prev_node == nullptr) {
            if (sys_type == Syscall::Reply || cap_mode != IpcSendCapMode::NONE) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
                return {cur};
            }
        }

        if (prev_node != nullptr && prev_node->is_virtual_irq()) {
            p1 = handle_irq_reply_phase(cur, prev_node, b_sched, cap_mode, now);
            if (p1.early_return) {
                return p1.decision;
            }
        } else if (prev_node != nullptr && client != nullptr) {
            p1 = handle_normal_reply_phase(
                cur, prev_node, client, b_sched, cap_mode, send_cptr, in_payload);
            if (p1.early_return) {
                return p1.decision;
            }
        }

        if (sys_type == Syscall::Reply) {
            set_ipc_status_only(cur, 0);
            own_guard.commit_if_alive();
            return p1.next_dec;
        }
    }

    return handle_recv_phase(sys_type, cur, rdi, recv_cptr, nonblock, now, p1, own_guard);
}

} // namespace

DispatchDecision sys_reply_recv_handler(Thread* cur, TrapFrame* tf) {
    return handle_reply_recv_internal(Syscall::ReplyRecv, cur, tf);
}

DispatchDecision sys_recv_handler(Thread* cur, TrapFrame* tf) {
    return handle_reply_recv_internal(Syscall::Recv, cur, tf);
}

DispatchDecision sys_reply_handler(Thread* cur, TrapFrame* tf) {
    return handle_reply_recv_internal(Syscall::Reply, cur, tf);
}

} // namespace oz
