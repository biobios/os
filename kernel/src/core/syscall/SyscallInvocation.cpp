#include "core/syscall/InvocationDispatch.hpp"
#include "core/syscall/SyscallHandlers.hpp"
#include "core/CNode.hpp"
#include "core/Thread.hpp"

namespace oz {

InvocationOutcome dispatch_kernel_invocation(Thread* cur, const ResolvedSlot& resolved, const InvocationArgs& args) {
    switch (resolved.slot->type()) {
        case CapType::RecvEndpoint:
            return dispatch_recv_endpoint_invocation(cur, resolved, args);
        case CapType::CNode:
            return dispatch_cnode_invocation(cur, resolved, args);
        case CapType::TCB:
            return dispatch_tcb_invocation(cur, resolved, args);
        case CapType::Notification:
            return dispatch_notif_invocation(cur, resolved, args);
        case CapType::PageTable:
        case CapType::VSpace:
            return dispatch_pt_invocation(cur, resolved, args);
        case CapType::Ram:
            return dispatch_ram_invocation(cur, resolved, args);
        case CapType::ObjectSlab:
            return dispatch_slab_invocation(cur, resolved, args);
        case CapType::Baton:
            return dispatch_baton_invocation(cur, resolved, args);
        case CapType::IRQHandler:
            return dispatch_irq_invocation(cur, resolved, args);
        case CapType::IOPort:
            return dispatch_ioport_invocation(cur, resolved, args);
        case CapType::Frame:
            return dispatch_frame_invocation(cur, resolved, args);
        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
}

} // namespace oz
