#pragma once

#include "core/syscall/SyscallCommon.hpp"
#include "arch/x86_64/TrapFrame.hpp"
#include "core/CpuLocal.hpp"

namespace oz {

struct Capability;
class ExecutionContext;

struct InvocationOutcome {
    bool decided{false};
    bool cap_attached{false};
    bool tier1_error{false};
    DispatchDecision decision{};
    IpcPayload payload{};

    static InvocationOutcome payloadOnly(const IpcPayload& p) {
        InvocationOutcome out{};
        out.payload = p;
        return out;
    }
    static InvocationOutcome capAttached(const IpcPayload& p = IpcPayload(0)) {
        InvocationOutcome out{};
        out.cap_attached = true;
        out.payload = p;
        return out;
    }
    static InvocationOutcome tier1Error(std::int64_t err) {
        InvocationOutcome out{};
        out.tier1_error = true;
        out.payload = IpcPayload(static_cast<std::uint64_t>(err));
        return out;
    }
    static InvocationOutcome dispatch(Thread* next, DispatchMode mode = DispatchMode::Normal) {
        InvocationOutcome out{};
        out.decided = true;
        out.decision = {next, mode};
        return out;
    }
    static InvocationOutcome dispatch(DispatchDecision dec) {
        InvocationOutcome out{};
        out.decided = true;
        out.decision = dec;
        return out;
    }
};

// Baton Invocation Handlers
DispatchDecision sys_baton_switch_handler(Thread* cur, Capability* slot, std::uint64_t quantum_us);
IpcPayload sys_baton_inject_handler(Capability* slot, std::uint64_t budget_us);
class CNode;
IpcPayload sys_baton_bind_notification_handler(Capability* slot, Capability* notif_slot, std::uint64_t badge, CNode* notif_parent_cnode = nullptr);

// System Call Handlers (4 Pure IPC Primitives)
DispatchDecision sys_call_handler(Thread* cur, TrapFrame* tf);
DispatchDecision sys_reply_recv_handler(Thread* cur, TrapFrame* tf);
DispatchDecision sys_recv_handler(Thread* cur, TrapFrame* tf);
DispatchDecision sys_reply_handler(Thread* cur, TrapFrame* tf);

// Capability Invocation Handlers
struct InvocationArgs;
struct ResolvedSlot;

InvocationOutcome dispatch_kernel_invocation(Thread* cur, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_cnode_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_tcb_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_notif_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_pt_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_ram_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_slab_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_baton_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_irq_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_ioport_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_frame_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_recv_endpoint_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);

} // namespace oz
