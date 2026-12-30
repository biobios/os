#pragma once

#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::irq {

[[nodiscard]] inline Result<void> set_notification(sys::CPtr irq,
                                                   sys::CPtr send_notif,
                                                   std::uint64_t mask_lo = 0,
                                                   std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_optional_cap_void(irq,
                                            static_cast<std::uint32_t>(IRQOp::SetNotification),
                                            send_notif,
                                            mask_lo,
                                            mask_hi);
}

[[nodiscard]] inline Result<void> configure_budget(sys::CPtr irq,
                                                   std::uint64_t budget_us,
                                                   std::uint64_t per_irq_limit_us = 0) noexcept {
    return detail::invoke_void(irq,
                               static_cast<std::uint32_t>(IRQOp::ConfigureBudget),
                               budget_us,
                               per_irq_limit_us);
}

[[nodiscard]] inline Result<void> trigger(sys::CPtr irq) noexcept {
    return detail::invoke_void(irq, static_cast<std::uint32_t>(IRQOp::Trigger));
}

[[nodiscard]] inline Result<void> set_budget_notif(sys::CPtr irq,
                                                   sys::CPtr send_notif,
                                                   std::uint64_t mask_lo = 0,
                                                   std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_optional_cap_void(irq,
                                            static_cast<std::uint32_t>(IRQOp::SetBudgetNotif),
                                            send_notif,
                                            mask_lo,
                                            mask_hi);
}

[[nodiscard]] inline Result<void> bind_sched_node(sys::CPtr irq,
                                                  sys::CPtr sched_node) noexcept {
    return detail::invoke_optional_cap_void(irq,
                                            static_cast<std::uint32_t>(IRQOp::BindSchedNode),
                                            sched_node);
}

[[nodiscard]] inline Result<void> ack(sys::CPtr irq) noexcept {
    return detail::invoke_void(irq, static_cast<std::uint32_t>(IRQOp::Ack));
}

} // namespace oz::kproto::irq
