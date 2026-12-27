#pragma once

#include <cstdint>
#include <oz/CapabilityTypes.hpp>
#include "arch/x86_64/TrapFrame.hpp"
#include "core/cap/Capability.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/ipc/IpcPayload.hpp"

namespace oz {

class CapSlot;
class CNode;
class Thread;

// Tx 0 非 CDT ピン留めレシーバ（RefPtr 生存保証 + CDT 子作成用元スロット参照）
struct PinnedReceiver {
    PinnedCap     pin{};
    RefPtr<CNode> parent_cnode{};
    CapSlot*      source_slot{nullptr};
    CapRights     parent_rights{CapRights::NONE};

    CapType type() const noexcept { return pin.type(); }
    CapRights rights() const noexcept { return pin.rights(); }
    bool is_valid() const noexcept { return pin.is_valid() && source_slot != nullptr; }
    CapSlot* cdt_parent_slot() const noexcept { return source_slot; }
};

struct InvocationOutcome {
    bool decided{false};
    bool cap_attached{false};
    bool tier1_error{false};
    bool write_reply{true};
    DispatchDecision decision{};
    IpcPayload payload{};

    static InvocationOutcome blocked() {
        InvocationOutcome out{};
        out.write_reply = false;
        return out;
    }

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
    static InvocationOutcome dispatch(Thread* next) {
        InvocationOutcome out{};
        out.decided = true;
        out.decision = {next};
        return out;
    }
    static InvocationOutcome dispatch(DispatchDecision dec) {
        InvocationOutcome out{};
        out.decided = true;
        out.decision = dec;
        return out;
    }
};

// SchedNode Invocation Handlers
InvocationOutcome sys_sched_node_switch_handler(Thread* cur, CapSlot& caller_slot, CapSlot& callee_slot, std::uint64_t time_limit_us);
IpcPayload sys_sched_node_bind_notification_handler(const PinnedCapRefOf<SchedNodeData>& sched_cap, CapSlot* notif_slot, NotifMask mask);

// System Call Handlers (4 Pure IPC Primitives)
DispatchDecision sys_call_handler(Thread* cur, TrapFrame* tf);
DispatchDecision sys_reply_recv_handler(Thread* cur, TrapFrame* tf);
DispatchDecision sys_recv_handler(Thread* cur, TrapFrame* tf);
DispatchDecision sys_reply_handler(Thread* cur, TrapFrame* tf);

// Capability Invocation Handlers
struct InvocationArgs;

InvocationOutcome dispatch_kernel_invocation(Thread* cur, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_cnode_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_tcb_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_recv_notification_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_send_notification_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_pt_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_iopt_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_ram_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_sched_node_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_irq_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_ioport_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_frame_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_recv_endpoint_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_device_control_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_cpu_control_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_cpu_core_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_iommu_group_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);
InvocationOutcome dispatch_device_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args);

} // namespace oz
