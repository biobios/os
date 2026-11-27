#pragma once

#include "core/syscall/SyscallCommon.hpp"

namespace oz {

struct Capability;
class ExecutionContext;

// Baton Invocation Handlers
IpcPayload sys_baton_switch_handler(Capability* slot, std::uint64_t quantum_us);
IpcPayload sys_baton_inject_handler(Capability* slot, std::uint64_t budget_us);
IpcPayload sys_baton_bind_notification_handler(ExecutionContext* ctx, Capability* slot, std::uint64_t notif_cptr, std::uint64_t badge);
IpcPayload sys_baton_set_budget_handler(Capability* slot, std::uint64_t budget_us);

// System Call Handlers (4 Pure IPC Primitives)
std::uint64_t sys_call_handler(std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
                               std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
                               std::uint64_t raw_rax);
std::uint64_t sys_reply_recv_handler(std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
                                     std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
                                     std::uint64_t raw_rax);
std::uint64_t sys_recv_handler(std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
                               std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
                               std::uint64_t raw_rax);
std::uint64_t sys_reply_handler(std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
                                std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
                                std::uint64_t raw_rax);

// Capability Invocation Handlers
struct InvocationArgs;
struct ResolvedSlot;

IpcPayload dispatch_cnode_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_tcb_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_notif_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_pt_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_untyped_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_baton_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_irq_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_endpoint_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_ioport_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
IpcPayload dispatch_frame_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);

} // namespace oz
