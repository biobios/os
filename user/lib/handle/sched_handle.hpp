#pragma once

#include "cap_handle_base.hpp"
#include "detail/invoke_helpers.hpp"
#include "handle/ipc_handle.hpp"
#include <oz/SchedTypes.hpp>
#include <cstdint>

namespace oz {

// ============================================================================
// TCBHandle / TCB
// ============================================================================

class TCBHandle : public CapHandleMixin<TCBHandle> {
public:
    using CapHandleMixin<TCBHandle>::CapHandleMixin;
    static TCBHandle create(std::uint32_t ram_cap = CAP_RAM) {
        std::uint32_t slot = sys_tcb_create(ram_cap);
        if (slot == INVALID_CAP_ID) return TCBHandle{};
        return TCBHandle(encode_cptr(slot, 12), true);
    }

    std::int64_t set_cspace(std::uint64_t cspace_cptr, std::uint32_t rights_mask = 0) const {
        std::uint64_t cs = (cspace_cptr == 0 || cspace_cptr == CAP_SELF_CSPACE || cspace_cptr == CPTR_ROOT)
                             ? to_root_cptr(CAP_SELF_CSPACE)
                             : to_root_cptr(cspace_cptr);
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(TCBOp::SetCSpace),
                                       cs,
                                       static_cast<std::uint64_t>(rights_mask));
    }

    std::int64_t set_vspace(std::uint64_t vspace_cptr) const {
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(TCBOp::SetVSpace),
                                       vspace_cptr);
    }

    std::int64_t set_context(std::uint64_t rip, std::uint64_t user_rsp) const {
        return detail::invoke_status(cptr_,
                                     static_cast<std::uint64_t>(TCBOp::SetContext),
                                     rip,
                                     user_rsp);
    }

    std::int64_t configure(std::uint64_t cspace_cptr, std::uint64_t vspace_cptr, std::uint64_t rip, std::uint64_t user_rsp) const {
        std::int64_t err = set_cspace(cspace_cptr);
        if (err != 0) return err;
        err = set_vspace(vspace_cptr);
        if (err != 0) return err;
        return set_context(rip, user_rsp);
    }

    std::int64_t set_fault_ep(std::uint64_t ep_cptr, std::uint32_t exception_mask = 0) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(TCBOp::SetFaultEp),
                                       ep_cptr,
                                       static_cast<std::uint64_t>(exception_mask));
    }

    Result<void> set_fault_handler(const EndpointHandle& fault_ep, std::uint32_t exception_mask = 0) {
        if (!is_valid() || !fault_ep.is_valid()) return OzError::InvalidCptr;
        return detail::to_result(set_fault_ep(fault_ep.cptr(), exception_mask));
    }

    std::int64_t set_fault_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(TCBOp::SetFaultNotif),
                                       notif_cptr,
                                       mask_lo,
                                       mask_hi);
    }

    std::int64_t resume_fault() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::ResumeFault));
    }

    std::int64_t get_fault_info(TcbFaultInfo* out_info) const {
        auto res = detail::invoke_call(cptr_, static_cast<std::uint64_t>(TCBOp::GetFaultInfo));
        std::int64_t st = detail::unpack_status(res);
        if (st != 0) return st;
        if (out_info) {
            out_info->vector     = res.rdx;
            out_info->error_code = res.r10;
            out_info->fault_addr = res.r8;
            out_info->rip        = res.r9;
            out_info->rsp        = res.r12;
        }
        return 0;
    }

    std::int64_t bind_sched_node(std::uint64_t sched_cptr) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(TCBOp::BindSchedNode),
                                       sched_cptr);
    }

    std::int64_t cancel_ipc() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::CancelIPC));
    }

    std::int64_t get_cpu_time(std::uint64_t* out_cycles) const {
        auto res = detail::invoke_call(cptr_, static_cast<std::uint64_t>(TCBOp::GetCPUTime));
        std::int64_t st = detail::unpack_status(res);
        if (st != 0) return st;
        if (out_cycles) *out_cycles = res.rdx;
        return 0;
    }

    std::int64_t get_id(std::uint64_t* out_id) const {
        auto res = detail::invoke_call(cptr_, static_cast<std::uint64_t>(TCBOp::GetId));
        std::int64_t st = detail::unpack_status(res);
        if (st != 0) return st;
        if (out_id) *out_id = res.rdx;
        return 0;
    }
};
static_assert(sizeof(TCBHandle) == sizeof(CapHandle), "Derived handle must not add members");

using TCB = TCBHandle;

// ============================================================================
// SchedNodeHandle / SchedNode
// ============================================================================

class SchedNodeHandle : public CapHandleMixin<SchedNodeHandle> {
public:
    using CapHandleMixin<SchedNodeHandle>::CapHandleMixin;
    static SchedNodeHandle create(std::uint32_t ram_cap = CAP_RAM) {
        std::uint32_t slot = sys_sched_node_create(ram_cap);
        if (slot == INVALID_CAP_ID) return SchedNodeHandle{};
        return SchedNodeHandle(encode_cptr(slot, 12), true);
    }

    std::int64_t switch_to(std::uint64_t callee_cptr, std::uint64_t time_limit_us = 0) const {
        if (callee_cptr == CPTR_NULL || callee_cptr == INVALID_CAP_ID) {
            return SYS_ERR_INVALID_CPTR;
        }
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(SchedNodeOp::Switch),
                                       callee_cptr,
                                       time_limit_us);
    }

    std::int64_t bind_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(SchedNodeOp::BindNotif),
                                       notif_cptr,
                                       mask_lo,
                                       mask_hi);
    }

    std::int64_t get_state(SchedNodeStateInfo* out_info) const {
        auto res = detail::invoke_call(cptr_, static_cast<std::uint64_t>(SchedNodeOp::GetState), 0);
        std::int64_t st = detail::unpack_status(res);
        if (st != 0) return st;
        if (out_info) {
            out_info->state          = unpack_sched_node_state(res.rdx);
            out_info->dispatch_state = unpack_sched_node_dispatch_state(res.rdx);
            out_info->is_infinite    = unpack_sched_node_is_infinite(res.rdx);
            out_info->has_callee     = unpack_sched_node_has_callee(res.rdx);
            out_info->has_tcb        = unpack_sched_node_has_tcb(res.rdx);
            out_info->remaining_us   = res.r10;
        }
        return 0;
    }
};
static_assert(sizeof(SchedNodeHandle) == sizeof(CapHandle), "Derived handle must not add members");

using SchedNode = SchedNodeHandle;

} // namespace oz
