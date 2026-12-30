#pragma once

#include <oz/SchedTypes.hpp>
#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::sched {

[[nodiscard]] inline Result<void> switch_to(sys::CPtr caller_sched,
                                            sys::CPtr callee_sched,
                                            std::uint64_t time_limit_us = 0) noexcept {
    return detail::invoke_with_cap_void(caller_sched,
                                        static_cast<std::uint32_t>(SchedNodeOp::Switch),
                                        callee_sched,
                                        time_limit_us);
}

[[nodiscard]] inline Result<void> bind_notification(sys::CPtr sched,
                                                    sys::CPtr send_notif,
                                                    std::uint64_t mask_lo = 0,
                                                    std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_optional_cap_void(sched,
                                            static_cast<std::uint32_t>(SchedNodeOp::BindNotif),
                                            send_notif,
                                            mask_lo,
                                            mask_hi);
}

[[nodiscard]] inline Result<void> unbind_notification(sys::CPtr sched) noexcept {
    return bind_notification(sched, sys::CPTR_NULL);
}

[[nodiscard]] inline Result<SchedNodeStateInfo> get_state(sys::CPtr sched) noexcept {
    auto res = detail::invoke(sched, static_cast<std::uint32_t>(SchedNodeOp::GetState), 0);
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    const std::uint64_t meta = r.data[1];
    return SchedNodeStateInfo{
        .state          = unpack_sched_node_state(meta),
        .dispatch_state = unpack_sched_node_dispatch_state(meta),
        .is_infinite    = unpack_sched_node_is_infinite(meta),
        .has_callee     = unpack_sched_node_has_callee(meta),
        .has_tcb        = unpack_sched_node_has_tcb(meta),
        .remaining_us   = r.data[2],
    };
}

} // namespace oz::kproto::sched
