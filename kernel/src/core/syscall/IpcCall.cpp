#include "core/syscall/InvocationHelpers.hpp"
#include "core/Channel.hpp"
#include "core/Notification.hpp"
#include "core/Scheduler.hpp"
#include "core/Kernel.hpp"
#include "core/KernelUtils.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

namespace {

DispatchDecision handle_send_endpoint_call(
    Thread* cur, TrapFrame* tf, Capability* sender_ep_slot, Baton* cur_baton) {
    auto ep_cap = TypedCap<SendEndpointData>::from(sender_ep_slot);
    if (!ep_cap || !ep_cap->endpoint) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
        return {cur, DispatchMode::Normal};
    }
    Endpoint* ep = ep_cap->endpoint;
    if (!ep->is_server_alive()) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
        return {cur, DispatchMode::Normal};
    }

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

    Baton* baton_to_lend = cur_baton;
    Capability* send_src_slot = nullptr;

    if (cap_mode != IpcSendCapMode::NONE) {
        if (!sender_ep_slot->has_rights(CapRights::GRANT)) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            return {cur, DispatchMode::Normal};
        }
        if (send_cptr == CPTR_NULL) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
            return {cur, DispatchMode::Normal};
        }
        if (send_cptr == CPTR_ROOT) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            return {cur, DispatchMode::Normal};
        }
        ResolvedSlot src_res = resolve_cslot(cur, send_cptr);
        if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(src_res.error != 0 ? src_res.error : SYS_ERR_INVALID));
            return {cur, DispatchMode::Normal};
        }
        if (src_res.slot->type() == CapType::Placeholder) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
            return {cur, DispatchMode::Normal};
        }
        if (!src_res.slot->can_duplicate() || !src_res.slot->has_rights(CapRights::GRANT)) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            return {cur, DispatchMode::Normal};
        }
        send_src_slot = src_res.slot;
    }

    Thread* receiver = ep->pop_recv_waiter();
    while (receiver && (receiver->is_dead() || receiver->pml4_phys.get() == 0)) {
        receiver->blocking_ep = nullptr;
        consume_or_release_recv_placeholder(receiver);
        receiver = ep->pop_recv_waiter();
    }

    bool nonblock = is_nonblock(raw_rax) || (ep_cap->mode == static_cast<std::uint64_t>(ChannelMode::CALL_NONBLOCK));
    if (nonblock && !receiver) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK));
        return {cur, DispatchMode::Normal};
    }

    RecvSlotValidation recv_val = validate_recv_slot(cur, recv_cptr);
    if (recv_val.error != 0) {
        if (receiver) {
            receiver->blocking_ep = ep;
            ep->push_front_recv_waiter(receiver);
        }
        set_ipc_status_only(cur, static_cast<std::uint64_t>(recv_val.error));
        return {cur, DispatchMode::Normal};
    }

    cur->ipc_has_send_cap = false;
    cur->ipc_send_flags = 0;
    if (cap_mode != IpcSendCapMode::NONE) {
        if (!cap_ipc_derive_slot(send_src_slot, &cur->ipc_send_slot)) {
            if (receiver) {
                receiver->blocking_ep = ep;
                ep->push_front_recv_waiter(receiver);
            }
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
            return {cur, DispatchMode::Normal};
        }
        cur->ipc_has_send_cap = true;
        cur->ipc_send_flags = (cap_mode == IpcSendCapMode::COPY_REVOKE) ? IPC_SEND_FLAG_AUTOREVOKE : 0;
    }

    std::uint64_t sender_badge = ep_cap->badge;
    cur->reply_grant_allowed = sender_ep_slot->rights().has(CommRights::GRANT) ||
                               sender_ep_slot->rights().has(CommRights::GRANT_REPLY);
    cur->ipc_badge = sender_badge;
    cur->ipc_has_grant = sender_ep_slot->has_rights(CapRights::GRANT);

    if (recv_val.slot) {
        place_recv_placeholder(cur, recv_val.slot, recv_val.parent_cnode);
    }

    if (receiver) {
        receiver->blocking_ep = nullptr;
        Capability* server_recv_slot = consume_or_release_recv_placeholder(receiver);
        bool cap_transferred = false;
        if (cur->ipc_has_send_cap && server_recv_slot != nullptr && server_recv_slot->is_null()) {
            cap_transferred = cap_ipc_derive_slot(&cur->ipc_send_slot, server_recv_slot);
        }
        IpcPayload out_payload{rsi, rdx, r10, r8, r9, (cap_mode == IpcSendCapMode::NONE) ? r12 : 0ULL};
        set_ipc_message_result(receiver, cap_transferred ? IPC_FLAG_ATTACH_CAP : 0, sender_badge, out_payload);

        CallNode* root = (cur->call_root != nullptr) ? cur->call_root : static_cast<CallNode*>(cur);
        cur->call_root = root;
        cur->call_next = receiver;
        receiver->call_prev = cur;
        receiver->call_next = nullptr;
        receiver->call_root = root;
        if (baton_to_lend) {
            baton_to_lend->thread = receiver;
        }

        cur->state = ThreadState::BlockedOnCall;
        cur->blocking_ep = nullptr;

        unblock_thread_raw(receiver);
        return {receiver, DispatchMode::Normal};
    }

    // Server not waiting
    cur->state = ThreadState::BlockedOnCall;
    cur->blocking_ep = ep;
    ep->add_send_waiter(cur);

    if (ep->get_bound_notification()) {
        ep->get_bound_notification()->signal(ep->get_bound_badge());
    }

    if (cur->is_irq_handling()) {
        return Kernel::instance().getScheduler().demoteIrqOnBlockOrExit(baton_to_lend, false);
    }

    std::uint64_t now = oz::x86_64::rdtsc();
    Thread* next = Kernel::instance().getScheduler().popBatonAndReturnToCaller(
        cur, baton_to_lend, SchedReason::BLOCKED, now);
    return {next, DispatchMode::Normal};
}

DispatchDecision finalize_kernel_invocation(
    Thread* cur, const InvocationOutcome& outcome, IpcSendCapMode cap_mode) {
    Scheduler& sched = Kernel::instance().getScheduler();
    CpuLocal& cpu = get_cpu_local();
    DispatchDecision pending = sched.takePendingDestructionDecision();

    if (outcome.decided) {
        return outcome.decision;
    }

    // 1. Check self-TCB destruction BEFORE writing TrapFrame
    if (cpu.current_thread == nullptr || cur->is_dead()) {
        return sched.resolvePostDestructionDecision(pending);
    }

    // 2. Write invocation result payload safely while cur is confirmed alive
    if (outcome.tier1_error) {
        set_ipc_status_only(cur, outcome.payload.data[0]);
    } else {
        set_invocation_result(cur, outcome.payload, outcome.cap_attached, cap_mode != IpcSendCapMode::NONE);
    }

    // 3. Check self VSpace eviction
    if (cur->pml4_phys.get() == 0) {
        consume_or_release_recv_placeholder(cur);
        cur->state = ThreadState::Unconfigured;
        cleanup_ipc_send_slot(cur);
        if (cpu.current_thread != cur || cur->is_dead()) {
            return sched.resolvePostDestructionDecision(sched.takePendingDestructionDecision());
        }
        std::uint64_t now = oz::x86_64::rdtsc();
        if (cur->call_prev != nullptr && cur->call_prev->is_virtual_irq) {
            return sched.perform_irq_timeout_unwind(cur->get_active_baton());
        }
        if (cur->call_prev != nullptr || cur->call_next != nullptr) {
            if (teardown_call_chain_on_death(cur, true)) {
                return sched.resolvePostDestructionDecision(sched.takePendingDestructionDecision());
            }
        }
        Thread* next = sched.popBatonAndReturnToCaller(cur, cur->get_active_baton(), SchedReason::FAULT, now);
        return {next, DispatchMode::Normal};
    }

    // 4. Check self Baton destruction or chain preemption
    if (!cur->get_active_baton() || (!cur->is_irq_handling() && sched.running_baton != cur->get_active_baton())) {
        if (!cur->is_irq_handling()) {
            cur->state = (cur->pml4_phys.get() == 0) ? ThreadState::Unconfigured : ThreadState::Runnable;
        }
        return sched.resolvePostDestructionDecision(pending);
    }

    return {cur, DispatchMode::Normal};
}

} // namespace

DispatchDecision sys_call_handler(Thread* cur, TrapFrame* tf) {
    if (!cur || !tf) return {nullptr, DispatchMode::Normal};

    Baton* cur_baton = cur->get_active_baton();
    if (!cur_baton) {
        kernel_panic("sys_ipc invoked without active baton");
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
        return {cur, DispatchMode::Normal};
    }
    if (!resolved.slot || resolved.slot->is_null()) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
        return {cur, DispatchMode::Normal};
    }
    if (resolved.slot->type() == CapType::Placeholder) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
        return {cur, DispatchMode::Normal};
    }

    if (resolved.slot->type() == CapType::SendEndpoint) {
        return handle_send_endpoint_call(cur, tf, resolved.slot, cur_baton);
    }

    // Kernel Object Invocation
    InvocationArgs args = make_invocation_args(rdi, rsi, rdx, r10, r8, r9, r12, recv_cptr, raw_rax);
    InvocationOutcome outcome = dispatch_kernel_invocation(cur, resolved, args);
    return finalize_kernel_invocation(cur, outcome, cap_mode);
}

} // namespace oz
