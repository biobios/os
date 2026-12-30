#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::tcb {

[[nodiscard]] inline Result<void> set_cspace(sys::CPtr tcb,
                                             sys::CPtr cnode,
                                             CapRights rights_mask = CapRights::NONE) noexcept {
    return detail::invoke_with_cap_void(tcb,
                                        static_cast<std::uint32_t>(TCBOp::SetCSpace),
                                        cnode,
                                        rights_mask.raw());
}

[[nodiscard]] inline Result<void> set_vspace(sys::CPtr tcb,
                                             sys::CPtr vspace) noexcept {
    return detail::invoke_with_cap_void(tcb,
                                        static_cast<std::uint32_t>(TCBOp::SetVSpace),
                                        vspace);
}

[[nodiscard]] inline Result<void> set_context(sys::CPtr tcb,
                                              std::uint64_t rip,
                                              std::uint64_t user_rsp) noexcept {
    return detail::invoke_void(tcb,
                               static_cast<std::uint32_t>(TCBOp::SetContext),
                               rip,
                               user_rsp);
}

[[nodiscard]] inline Result<void> set_fault_ep(sys::CPtr tcb,
                                               sys::CPtr send_ep,
                                               std::uint32_t exception_mask = 0) noexcept {
    return detail::invoke_optional_cap_void(tcb,
                                            static_cast<std::uint32_t>(TCBOp::SetFaultEp),
                                            send_ep,
                                            static_cast<std::uint64_t>(exception_mask));
}

[[nodiscard]] inline Result<void> set_fault_notif(sys::CPtr tcb,
                                                  sys::CPtr send_notif,
                                                  std::uint64_t mask_lo = 0,
                                                  std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_optional_cap_void(tcb,
                                            static_cast<std::uint32_t>(TCBOp::SetFaultNotif),
                                            send_notif,
                                            mask_lo,
                                            mask_hi);
}

[[nodiscard]] inline Result<void> resume_fault(sys::CPtr tcb) noexcept {
    return detail::invoke_void(tcb, static_cast<std::uint32_t>(TCBOp::ResumeFault));
}

[[nodiscard]] inline Result<TcbFaultInfo> get_fault_info(sys::CPtr tcb) noexcept {
    auto res = detail::invoke(tcb, static_cast<std::uint32_t>(TCBOp::GetFaultInfo));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return TcbFaultInfo{
        .vector     = r.data[1],
        .error_code = r.data[2],
        .fault_addr = r.data[3],
        .rip        = r.data[4],
        .rsp        = r.data[5],
    };
}

[[nodiscard]] inline Result<void> cancel_ipc(sys::CPtr tcb) noexcept {
    return detail::invoke_void(tcb, static_cast<std::uint32_t>(TCBOp::CancelIPC));
}

[[nodiscard]] inline Result<std::uint64_t> get_cpu_time(sys::CPtr tcb) noexcept {
    auto res = detail::invoke(tcb, static_cast<std::uint32_t>(TCBOp::GetCPUTime));
    if (!res.is_ok()) {
        return res.error();
    }
    return res.value().data[1];
}

[[nodiscard]] inline Result<std::uint64_t> get_id(sys::CPtr tcb) noexcept {
    auto res = detail::invoke(tcb, static_cast<std::uint32_t>(TCBOp::GetId));
    if (!res.is_ok()) {
        return res.error();
    }
    return res.value().data[1];
}

[[nodiscard]] inline Result<void> bind_sched_node(sys::CPtr tcb,
                                                  sys::CPtr sched_node) noexcept {
    return detail::invoke_optional_cap_void(tcb,
                                            static_cast<std::uint32_t>(TCBOp::BindSchedNode),
                                            sched_node);
}

[[nodiscard]] inline Result<void> unbind_sched_node(sys::CPtr tcb) noexcept {
    return bind_sched_node(tcb, sys::CPTR_NULL);
}

} // namespace oz::kproto::tcb
