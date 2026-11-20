#pragma once

#include "core/syscall/SyscallCommon.hpp"

namespace oz {

SyscallResult handleSyscallChannel(const SyscallArgs& args);
SyscallResult handleSyscallMemory(const SyscallArgs& args);
SyscallResult handleSyscallProcess(const SyscallArgs& args);
SyscallResult handleSyscallCapability(const SyscallArgs& args);
SyscallResult handleSyscallHardware(const SyscallArgs& args);

// Process / Baton Handlers
SyscallResult sys_baton_switch_handler(const SyscallArgs& args);
SyscallResult sys_baton_inject_handler(const SyscallArgs& args);
SyscallResult sys_baton_bind_notification_handler(const SyscallArgs& args);
SyscallResult sys_baton_set_budget_handler(const SyscallArgs& args);

// Capability Invocation Handlers
struct InvocationArgs;
struct ResolvedSlot;

SyscallResult handleSyscallInvoke(
    std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
    std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
    std::uint64_t raw_rax);

SyscallResult dispatch_cnode_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
SyscallResult dispatch_tcb_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
SyscallResult dispatch_notif_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
SyscallResult dispatch_pt_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
SyscallResult dispatch_untyped_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
SyscallResult dispatch_baton_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
SyscallResult dispatch_irq_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);
SyscallResult dispatch_endpoint_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args);

} // namespace oz
