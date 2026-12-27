#include <oz/CapabilityTypes.hpp>
#include <oz/ErrorCodes.hpp>
#include "core/cap/CNode.hpp"
#include "core/ipc/IpcPayload.hpp"
#include "core/sched/Thread.hpp"
#include "core/syscall/InvocationDispatch.hpp"
#include "core/syscall/SyscallHandlers.hpp"

namespace oz {

InvocationOutcome dispatch_kernel_invocation(Thread* cur, PinnedReceiver& receiver, const InvocationArgs& args) {
    if ((args.raw_rsi >> 16) != 0) {
        return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
    }
    switch (receiver.type()) {
        case CapType::RecvEndpoint:
            return dispatch_recv_endpoint_invocation(cur, receiver, args);
        case CapType::CNode:
            return dispatch_cnode_invocation(cur, receiver, args);
        case CapType::TCB:
            return dispatch_tcb_invocation(cur, receiver, args);
        case CapType::RecvNotification:
            return dispatch_recv_notification_invocation(cur, receiver, args);
        case CapType::SendNotification:
            return dispatch_send_notification_invocation(cur, receiver, args);
        case CapType::PageTable:
        case CapType::VSpace:
            return dispatch_pt_invocation(cur, receiver, args);
        case CapType::IOPageTable:
            return dispatch_iopt_invocation(cur, receiver, args);
        case CapType::Ram:
            return dispatch_ram_invocation(cur, receiver, args);
        case CapType::SchedNode:
            return dispatch_sched_node_invocation(cur, receiver, args);
        case CapType::IRQHandler:
            return dispatch_irq_invocation(cur, receiver, args);
        case CapType::IOPort:
            return dispatch_ioport_invocation(cur, receiver, args);
        case CapType::Frame:
            return dispatch_frame_invocation(cur, receiver, args);
        case CapType::DeviceControl:
            return dispatch_device_control_invocation(cur, receiver, args);
        case CapType::CpuControl:
            return dispatch_cpu_control_invocation(cur, receiver, args);
        case CapType::CpuCore:
            return dispatch_cpu_core_invocation(cur, receiver, args);
        case CapType::IommuGroup:
            return dispatch_iommu_group_invocation(cur, receiver, args);
        case CapType::Device:
            return dispatch_device_invocation(cur, receiver, args);
        case CapType::Null:
        case CapType::SendEndpoint:
        case CapType::Placeholder:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundSchedCaller:
        case CapType::BoundSchedTcb:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
        case CapType::BoundIrqSched:
        case CapType::BoundCpuBaseSched:
        case CapType::BoundLegacyIrq:
        case CapType::BoundSendWaiter:
        case CapType::BoundRecvWaiter:
        case CapType::BoundNotifWaiter:
            kernel_panic("dispatch_kernel_invocation: bound CapType reached invocation");
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            kernel_panic("dispatch_kernel_invocation: internal CDT node reached invocation");
    }
    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
}

} // namespace oz
