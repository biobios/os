#pragma once

#include "core/syscall/SyscallCommon.hpp"
#include "arch/x86_64/TrapFrame.hpp"
#include "core/CpuLocal.hpp"

namespace oz {

struct Capability;
class ExecutionContext;

struct InvocationOutcome {
    bool decided{false};
    DispatchDecision decision{};
    IpcPayload payload{};

    static InvocationOutcome payloadOnly(const IpcPayload& p) {
        return {false, {}, p};
    }
    static InvocationOutcome dispatch(Thread* next, DispatchMode mode = DispatchMode::Normal) {
        return {true, {next, mode}, {}};
    }
    static InvocationOutcome dispatch(DispatchDecision dec) {
        return {true, dec, {}};
    }
};

// Baton Invocation Handlers
DispatchDecision sys_baton_switch_handler(Thread* cur, Capability* slot, std::uint64_t quantum_us);
IpcPayload sys_baton_inject_handler(Capability* slot, std::uint64_t budget_us);
IpcPayload sys_baton_bind_notification_handler(ExecutionContext* ctx, Capability* slot, std::uint64_t notif_cptr, std::uint64_t badge);
IpcPayload sys_baton_set_budget_handler(Capability* slot, std::uint64_t budget_us);

// System Call Handlers (4 Pure IPC Primitives)
DispatchDecision sys_call_handler(Thread* cur, TrapFrame* tf);
DispatchDecision sys_reply_recv_handler(Thread* cur, TrapFrame* tf);
DispatchDecision sys_recv_handler(Thread* cur, TrapFrame* tf);
DispatchDecision sys_reply_handler(Thread* cur, TrapFrame* tf);

// Capability Invocation Handlers
struct InvocationArgs;
struct ResolvedSlot;

IpcPayload dispatch_cnode_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_tcb_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_notif_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_pt_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_untyped_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_baton_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
InvocationOutcome dispatch_irq_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_ioport_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_frame_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);

} // namespace oz
