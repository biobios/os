#include "core/syscall/InvocationHelpers.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/Baton.hpp"
#include "core/IRQHandler.hpp"
#include "core/Scheduler.hpp"
#include "core/Kernel.hpp"
#include "core/KernelUtils.hpp"
#include "core/SavedInterruptFrame.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

namespace {

struct OwnBatonNotifyGuard {
    Thread* cur{nullptr};
    Baton* saved_own{nullptr};
    BatonDispatchState own_before{BatonDispatchState::Unready};

    explicit OwnBatonNotifyGuard(Thread* t)
        : cur(t),
          saved_own(t ? t->own_baton : nullptr),
          own_before(saved_own ? saved_own->dispatch_state() : BatonDispatchState::Unready) {}

    void commit_if_alive() const {
        Thread* now_cur = get_cpu_local().current_thread;
        if (now_cur == cur && !cur->is_dead() &&
            cur->own_baton == saved_own && saved_own != nullptr &&
            own_before == BatonDispatchState::Unready &&
            saved_own->dispatch_state() == BatonDispatchState::Ready) {
            saved_own->signal_bound_notif();
        }
    }
};

struct ReplyPhaseResult {
    bool early_return{false};
    DispatchDecision decision{};
    bool relinquished{false};
    bool was_irq{false};
    SavedInterruptFrame irq_sf{};
    DispatchDecision next_dec{};
};

ReplyPhaseResult handle_irq_reply_phase(
    Thread* cur,
    CallNode* prev_node,
    Baton* b_baton,
    IpcSendCapMode cap_mode,
    Syscall sys_type,
    std::uint64_t now,
    const OwnBatonNotifyGuard& own_guard)
{
    ReplyPhaseResult res{};
    if (cap_mode != IpcSendCapMode::NONE) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
        res.early_return = true;
        res.decision = {cur, DispatchMode::Normal};
        return res;
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    IRQHandler* irq = b_baton ? b_baton->bound_irq_handler : nullptr;
    if (b_baton) {
        sched.deductIrqBatonBudget(b_baton);
    }

    prev_node->call_next = nullptr;
    prev_node->call_root = nullptr;
    cur->call_prev = nullptr;
    cur->call_root = nullptr;
    if (b_baton) {
        b_baton->thread = nullptr;
        b_baton->state = BatonState::IDLE;
        sched.unlinkIrqBatonFromStack(b_baton);
        res.irq_sf = b_baton->saved_frame;
        b_baton->saved_frame.clear();
    }

    if (irq && irq->inflight_handler == cur) {
        irq->inflight_handler = nullptr;
    }
    if (irq && b_baton && b_baton->remaining == 0) {
        irq->mask();
        cdt_revoke_children(&irq->ep_cap_root);
        irq->notifyBudgetExhausted();
    } else if (irq) {
        if (irq->ep_cap_root.cdt_next_child != nullptr && irq->irq_endpoint.is_server_alive()) {
            irq->unmask();
        } else {
            irq->mask();
        }
    }

    res.relinquished = true;
    res.was_irq = true;
    if (sys_type == Syscall::Reply) {
        set_ipc_status_only(cur, 0);
        own_guard.commit_if_alive();
        res.early_return = true;
        res.decision = sched.resumeInterruptedContext(res.irq_sf, now);
    }
    return res;
}

ReplyPhaseResult handle_normal_reply_phase(
    Thread* cur,
    CallNode* prev_node,
    Thread* client,
    Baton* b_baton,
    IpcSendCapMode cap_mode,
    std::uint64_t send_cptr,
    const IpcPayload& in_payload,
    std::uint64_t now)
{
    ReplyPhaseResult res{};
    Scheduler& sched = Kernel::instance().getScheduler();

    if (client->state == ThreadState::Unconfigured || client->pml4_phys.get() == 0) {
        if (!client->is_dead() && client->pml4_phys.get() == 0) {
            client->state = ThreadState::Unconfigured;
        }
        consume_or_release_recv_placeholder(client);
        prev_node->call_next = nullptr;
        if (prev_node->call_prev == nullptr) {
            prev_node->call_root = nullptr;
        }
        cur->call_prev = nullptr;
        cur->call_root = nullptr;
        if (b_baton) {
            b_baton->thread = client;
        }
        res.relinquished = true;

        std::uint64_t client_id = client->id;
        cleanup_ipc_send_slot(client);
        bool client_alive = (client_id != 0 && get_thread_by_id(client_id) == client);
        DispatchDecision pending_dec = sched.takePendingDestructionDecision();
        bool client_on_active_baton = client_alive &&
            b_baton != nullptr &&
            (sched.running_baton == b_baton || g_current_irq_baton == b_baton) &&
            b_baton->thread == client;
        if (!client_on_active_baton) {
            res.next_dec = sched.resolvePostDestructionDecision(pending_dec);
        } else if (b_baton->is_irq_baton) {
            res.next_dec = sched.demoteIrqOnBlockOrExit(b_baton, false);
        } else {
            Thread* charge_t = (get_cpu_local().current_thread == cur && !cur->is_dead()) ? cur : nullptr;
            res.next_dec = {sched.popBatonAndReturnToCaller(charge_t, b_baton, SchedReason::BLOCKED, now), DispatchMode::Normal};
        }

        Thread* now_cur = get_cpu_local().current_thread;
        if (now_cur != cur || cur->is_dead()) {
            res.early_return = true;
            res.decision = res.next_dec;
            return res;
        }
        if (cur->pml4_phys.get() == 0) {
            cur->state = ThreadState::Unconfigured;
            res.early_return = true;
            res.decision = res.next_dec;
            return res;
        }
        return res;
    }

    // Step 1: Pre-validation (no side effects)
    Capability* src_slot = nullptr;
    bool is_copy_delete = (cap_mode == IpcSendCapMode::COPY_DELETE);
    if (cap_mode != IpcSendCapMode::NONE) {
        if (send_cptr == CPTR_NULL) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
            res.early_return = true;
            res.decision = {cur, DispatchMode::Normal};
            return res;
        }
        if (!client->reply_grant_allowed) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            res.early_return = true;
            res.decision = {cur, DispatchMode::Normal};
            return res;
        }
        ResolvedSlot src_res = resolve_cslot(cur, send_cptr);
        if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(
                src_res.error != 0 ? src_res.error : SYS_ERR_INVALID));
            res.early_return = true;
            res.decision = {cur, DispatchMode::Normal};
            return res;
        }
        if (src_res.slot->type() == CapType::Placeholder) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
            res.early_return = true;
            res.decision = {cur, DispatchMode::Normal};
            return res;
        }
        if (is_copy_delete) {
            if (!src_res.parent_rights.has_object(ObjectRights::CNode::REMOVE)) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                res.early_return = true;
                res.decision = {cur, DispatchMode::Normal};
                return res;
            }
        }
        if (!src_res.slot->can_duplicate() ||
            (!src_res.slot->has_rights(CapRights::GRANT) &&
             !src_res.slot->has_rights(CapRights::GRANT_REPLY))) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            res.early_return = true;
            res.decision = {cur, DispatchMode::Normal};
            return res;
        }
        src_slot = src_res.slot;
    }

    // Step 2: Self-return check, parent CNode pinning & direct derivation
    bool client_autorevoke = (client->ipc_send_flags & IPC_SEND_FLAG_AUTOREVOKE) != 0 &&
                             !client->ipc_send_slot.is_null();
    bool client_has_send_cap = client->ipc_has_send_cap || !client->ipc_send_slot.is_null();
    bool cap_transferred = false;
    CNode* pinned_parent_cnode = nullptr;
    Capability* client_recv_slot = nullptr;

    if (cap_mode != IpcSendCapMode::NONE) {
        if (client_autorevoke && is_descendant_of(src_slot, &client->ipc_send_slot)) {
            consume_or_release_recv_placeholder(client);
            cap_transferred = false;
        } else if (CdtNode* ph_node = client->recv_placeholder_root.cdt_next_child) {
            if (auto ph_data = TypedCap<PlaceholderData>::from(static_cast<Capability*>(ph_node))) {
                if (client_has_send_cap && ph_data->parent_cnode) {
                    pinned_parent_cnode = ph_data->parent_cnode;
                    pinned_parent_cnode->add_ref();
                }
            }
            client_recv_slot = consume_or_release_recv_placeholder(client);
            if (client_recv_slot && client_recv_slot->is_null() &&
                cap_ipc_derive_slot(src_slot, client_recv_slot)) {
                cap_transferred = true;
            }
        }
    } else {
        consume_or_release_recv_placeholder(client);
    }

    // Step 3: Commit client TrapFrame & return Baton
    IpcPayload out_payload = in_payload;
    if (cap_mode != IpcSendCapMode::NONE) {
        out_payload.data[5] = 0; // Anti-leak
    }
    set_ipc_message_result(client, cap_transferred ? IPC_FLAG_ATTACH_CAP : 0, 0, out_payload);

    prev_node->call_next = nullptr;
    if (prev_node->call_prev == nullptr) {
        prev_node->call_root = nullptr;
    }
    cur->call_prev = nullptr;
    cur->call_root = nullptr;

    if (b_baton) {
        b_baton->thread = client;
    }
    unblock_thread_raw(client);
    res.relinquished = true;
    res.next_dec = {client, DispatchMode::Normal};

    // Step 4: CopyDelete BEFORE cleanup_ipc_send_slot
    std::uint64_t client_id = client->id;
    if (is_copy_delete && src_slot) {
        cdt_remove_and_reparent(src_slot);
    }

    // Step 5: Uniform cleanup_ipc_send_slot with UAF guard + ATTACH_CAP fixup + unpin
    auto is_call_baton_active = [&]() {
        return b_baton != nullptr && (sched.running_baton == b_baton || g_current_irq_baton == b_baton);
    };
    bool client_alive = (client_id != 0 && get_thread_by_id(client_id) == client);
    if (client_alive) {
        cleanup_ipc_send_slot(client);
        client_alive = (get_thread_by_id(client_id) == client);
        if (client_alive && client_autorevoke && cap_transferred &&
            client_recv_slot && client_recv_slot->is_null()) {
            set_ipc_status_only(client, 0);
        }
    }
    if (pinned_parent_cnode) {
        pinned_parent_cnode->release();
        pinned_parent_cnode = nullptr;
        client_alive = (client_id != 0 && get_thread_by_id(client_id) == client);
    }

    // Step 6: Continuation-Passing self/client destruction & VSpace eviction exit
    if (is_copy_delete || client_has_send_cap) {
        DispatchDecision pending_dec = sched.takePendingDestructionDecision();
        bool client_on_active_baton = client_alive && is_call_baton_active() && b_baton->thread == client;
        if (!client_on_active_baton) {
            res.next_dec = sched.resolvePostDestructionDecision(pending_dec);
        } else if (!client->is_dispatchable()) {
            if (!client->is_dead() && client->pml4_phys.get() == 0) {
                client->state = ThreadState::Unconfigured;
            }
            if (b_baton && b_baton->is_irq_baton) {
                res.next_dec = sched.demoteIrqOnBlockOrExit(b_baton, false);
            } else {
                Thread* charge_t = (get_cpu_local().current_thread == cur && !cur->is_dead()) ? cur : nullptr;
                res.next_dec = {sched.popBatonAndReturnToCaller(charge_t, b_baton, SchedReason::BLOCKED, now), DispatchMode::Normal};
            }
        }

        Thread* now_cur = get_cpu_local().current_thread;
        if (now_cur != cur || cur->is_dead()) {
            res.early_return = true;
            res.decision = res.next_dec;
            return res;
        }
        if (cur->pml4_phys.get() == 0) {
            cur->state = ThreadState::Unconfigured;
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
    const RecvSlotValidation& recv_val,
    const ReplyPhaseResult& p1,
    std::uint64_t now,
    const OwnBatonNotifyGuard& own_guard,
    DispatchDecision& out_decision)
{
    Scheduler& sched = Kernel::instance().getScheduler();
    while (Thread* sender = ep->pop_send_waiter()) {
        sender->blocking_ep = nullptr;

        bool is_fault_sender = (sender->trap_frame.trap_num != TRAP_NUM_SYSCALL);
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
        Baton* sender_baton = root->own_baton;
        BatonNotifyTx sender_tx(resolve_notify_baton(sender_baton));
        sender->call_root = root;
        sender->call_next = cur;
        cur->call_prev = sender;
        cur->call_next = nullptr;
        cur->call_root = root;
        if (sender_baton) {
            sender_baton->thread = cur;
        }
        sender->state = ThreadState::BlockedOnCall;
        cur->state = ThreadState::Runnable;
        sender_tx.commit();

        if (ep->has_send_waiters() && ep->get_bound_notification()) {
            ep->get_bound_notification()->signal(ep->get_bound_badge());
        }

        if (p1.was_irq) {
            own_guard.commit_if_alive();
            out_decision = sched.resumeInterruptedContext(
                const_cast<SavedInterruptFrame&>(p1.irq_sf), oz::x86_64::rdtsc());
            return true;
        }
        if (p1.relinquished) {
            own_guard.commit_if_alive();
            out_decision = p1.next_dec;
            return true;
        }
        Thread* next = sched.popBatonAndReturnToCaller(cur, cur->own_baton, SchedReason::BLOCKED, now);
        out_decision = {next, DispatchMode::Normal};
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
    const OwnBatonNotifyGuard& own_guard)
{
    Scheduler& sched = Kernel::instance().getScheduler();
    bool reply_done = (sys_type == Syscall::ReplyRecv && p1.relinquished);
    auto return_phase2_error = [&](std::int64_t err) -> DispatchDecision {
        cur->ipc_reply_completed = false;
        std::int64_t out_err = reply_done
            ? static_cast<std::int64_t>(make_recv_phase_error(static_cast<int>(err)))
            : err;
        set_ipc_status_only(cur, static_cast<std::uint64_t>(out_err));
        if (p1.was_irq) {
            own_guard.commit_if_alive();
            return sched.resumeInterruptedContext(p1.irq_sf, oz::x86_64::rdtsc());
        }
        if (p1.relinquished) {
            own_guard.commit_if_alive();
            return p1.next_dec;
        }
        return {cur, DispatchMode::Normal};
    };

    Endpoint* ep = nullptr;
    ResolvedSlot ep_res = resolve_cslot(cur, rdi);
    if (ep_res.error != 0) {
        return return_phase2_error(ep_res.error);
    }
    if (!ep_res.slot || ep_res.slot->type() != CapType::RecvEndpoint) {
        return return_phase2_error(SYS_ERR_INVALID_TYPE);
    }
    if (!ep_res.slot->rights().has_object(ObjectRights::RecvEndpoint::RECV)) {
        return return_phase2_error(SYS_ERR_PERM);
    }
    auto ep_cap = TypedCap<RecvEndpointData>::from(ep_res.slot);
    if (!ep_cap || !ep_cap->endpoint) {
        return return_phase2_error(SYS_ERR_INVALID);
    }
    ep = ep_cap->endpoint;

    RecvSlotValidation recv_val = validate_recv_slot(cur, recv_cptr);
    if (recv_val.error != 0) {
        return return_phase2_error(recv_val.error);
    }

    if (IRQHandler* irq = ep->owner_irq_handler()) {
        if (irq->inflight_handler == cur) {
            irq->inflight_handler = nullptr;
            if (irq->virtual_baton.remaining > 0) {
                irq->unmask();
            }
        }
        if (!p1.was_irq && irq->hasPending() &&
            irq->inflight_handler == nullptr && irq->virtual_baton.remaining > 0) {
            irq->clearPending();
            irq->mask();
            irq->inflight_handler = cur;
            set_ipc_message_result(cur, 0, irq->vector, IpcPayload(irq->vector));
            if (p1.relinquished) {
                own_guard.commit_if_alive();
                return p1.next_dec;
            }
            return {cur, DispatchMode::Normal};
        }
    }

    DispatchDecision rendezvous_dec{};
    if (try_rendezvous_send_waiter(cur, ep, recv_val, p1, now, own_guard, rendezvous_dec)) {
        return rendezvous_dec;
    }

    if (nonblock) {
        return return_phase2_error(SYS_ERR_WOULDBLOCK);
    }

    if (recv_val.slot) {
        place_recv_placeholder(cur, recv_val.slot, recv_val.parent_cnode);
    }

    cur->ipc_reply_completed = reply_done;
    cur->state = ThreadState::BlockedOnRecv;
    cur->blocking_ep = ep;
    ep->add_recv_waiter(cur);
    if (p1.was_irq) {
        if (IRQHandler* irq = ep->owner_irq_handler()) {
            if (irq->hasPending() && irq->inflight_handler == nullptr &&
                irq->virtual_baton.remaining > 0) {
                irq->clearPending();
                irq->unmask();
                oz::x86_64::sendLAPICIPI(irq->vector);
            }
        }
        own_guard.commit_if_alive();
        return sched.resumeInterruptedContext(p1.irq_sf, oz::x86_64::rdtsc());
    }
    if (p1.relinquished) {
        own_guard.commit_if_alive();
        return p1.next_dec;
    }
    if (cur->is_irq_handling()) {
        return sched.demoteIrqOnBlockOrExit(cur->get_active_baton(), false);
    }
    Thread* next = sched.popBatonAndReturnToCaller(cur, cur->own_baton, SchedReason::BLOCKED, now);
    return {next, DispatchMode::Normal};
}

DispatchDecision handle_reply_recv_internal(
    Syscall sys_type,
    Thread* cur,
    TrapFrame* tf)
{
    if (!cur || !tf) return {nullptr, DispatchMode::Normal};

    Baton* cur_baton = cur->get_active_baton();
    if (!cur_baton) {
        kernel_panic("sys_ipc invoked without active baton");
    }

    if (sys_type == Syscall::Recv && (cur->is_irq_handling() || cur->call_prev != nullptr)) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE));
        return {cur, DispatchMode::Normal};
    }

    OwnBatonNotifyGuard own_guard(cur);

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
        Baton* b_baton = (prev_node != nullptr) ? get_call_chain_baton(cur) : nullptr;

        if (prev_node == nullptr) {
            if (sys_type == Syscall::Reply || cap_mode != IpcSendCapMode::NONE) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
                return {cur, DispatchMode::Normal};
            }
        }

        if (prev_node != nullptr && prev_node->is_virtual_irq) {
            p1 = handle_irq_reply_phase(cur, prev_node, b_baton, cap_mode, sys_type, now, own_guard);
            if (p1.early_return) {
                return p1.decision;
            }
        } else if (prev_node != nullptr && client != nullptr) {
            p1 = handle_normal_reply_phase(
                cur, prev_node, client, b_baton, cap_mode, send_cptr, in_payload, now);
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
