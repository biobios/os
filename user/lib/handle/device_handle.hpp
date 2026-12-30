#pragma once

#include "cap_handle_base.hpp"
#include "detail/invoke_helpers.hpp"
#include <cstdint>

namespace oz {

// ============================================================================
// IRQHandler
// ============================================================================

class IRQHandler : public CapHandleMixin<IRQHandler> {
public:
    using CapHandleMixin<IRQHandler>::CapHandleMixin;

    std::int64_t set_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(IRQOp::SetNotification),
                                       notif_cptr,
                                       mask_lo,
                                       mask_hi);
    }

    std::int64_t set_budget_notif(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(IRQOp::SetBudgetNotif),
                                       notif_cptr,
                                       mask_lo,
                                       mask_hi);
    }

    std::int64_t bind_sched_node(std::uint64_t sched_cptr) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(IRQOp::BindSchedNode),
                                       sched_cptr);
    }

    std::int64_t configure_budget(std::uint64_t budget_us, std::uint64_t per_irq_limit_us = 0) const {
        return detail::invoke_status(cptr_,
                                     static_cast<std::uint64_t>(IRQOp::ConfigureBudget),
                                     budget_us,
                                     per_irq_limit_us);
    }

    std::int64_t ack() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IRQOp::Ack));
    }

    std::int64_t trigger() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IRQOp::Trigger));
    }
};
static_assert(sizeof(IRQHandler) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// IOPortHandle
// ============================================================================

class IOPortHandle : public CapHandleMixin<IOPortHandle> {
public:
    using CapHandleMixin<IOPortHandle>::CapHandleMixin;

    std::int64_t create(std::uint16_t base_port, std::uint32_t port_count, std::uint64_t dest_cptr) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(IOPortOp::Create),
                                         dest_cptr,
                                         base_port,
                                         port_count);
    }

    std::int64_t out(std::uint16_t port, std::uint32_t width, std::uint64_t value) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IOPortOp::Out), port, width, value);
    }
};
static_assert(sizeof(IOPortHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// DeviceControlHandle / IommuGroupHandle / DeviceHandle
// ============================================================================

struct LegacyIrqInfo {
    std::uint32_t ioapic_count{0};
    std::uint32_t max_gsi_exclusive{0};
};

class DeviceControlHandle : public CapHandleMixin<DeviceControlHandle> {
public:
    using CapHandleMixin<DeviceControlHandle>::CapHandleMixin;

    static DeviceControlHandle root() noexcept {
        return DeviceControlHandle(encode_cptr(CAP_DEVICE_CONTROL, 12), false);
    }

    std::int64_t create_group(std::uint32_t group_id, std::uint64_t dest_cptr) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(DeviceControlOp::CreateGroup),
                                         dest_cptr,
                                         group_id);
    }

    std::int64_t get_legacy_irq_info(LegacyIrqInfo* out_info) const {
        auto res = detail::invoke_call(cptr_, static_cast<std::uint64_t>(DeviceControlOp::GetLegacyIrqInfo));
        std::int64_t st = detail::unpack_status(res);
        if (st != 0) return st;
        if (out_info) {
            out_info->ioapic_count      = static_cast<std::uint32_t>(res.rdx);
            out_info->max_gsi_exclusive = static_cast<std::uint32_t>(res.r10);
        }
        return 0;
    }

    std::int64_t configure_legacy_irq(std::uint32_t gsi, std::uint64_t flags,
                                      std::uint64_t irq_handler_cptr = CPTR_NULL) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(DeviceControlOp::ConfigureLegacyIrq),
                                       irq_handler_cptr,
                                       static_cast<std::uint64_t>(gsi),
                                       flags);
    }
};
static_assert(sizeof(DeviceControlHandle) == sizeof(CapHandle));

class IommuGroupHandle : public CapHandleMixin<IommuGroupHandle> {
public:
    using CapHandleMixin<IommuGroupHandle>::CapHandleMixin;

    std::int64_t bind_ioas(std::uint64_t root_iopt_cptr) const {
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(IommuGroupOp::BindIOAS),
                                       root_iopt_cptr);
    }

    std::int64_t unbind_ioas() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IommuGroupOp::UnbindIOAS));
    }

    std::int64_t create_device(std::uint32_t segment_bdf, std::uint64_t dest_cptr) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(IommuGroupOp::CreateDevice),
                                         dest_cptr,
                                         segment_bdf);
    }

    std::int64_t set_fault_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(IommuGroupOp::SetFaultNotification),
                                       notif_cptr,
                                       mask_lo,
                                       mask_hi);
    }
};
static_assert(sizeof(IommuGroupHandle) == sizeof(CapHandle));

class DeviceHandle : public CapHandleMixin<DeviceHandle> {
public:
    using CapHandleMixin<DeviceHandle>::CapHandleMixin;

    std::int64_t set_bus_master(bool enable) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(DeviceOp::SetBusMaster), enable ? 1ULL : 0ULL);
    }

    std::int64_t derive_bar_frame(std::uint32_t bar_idx, std::uint64_t dest_cptr) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(DeviceOp::DeriveBarFrame),
                                         dest_cptr,
                                         bar_idx);
    }

    std::int64_t configure_msi(std::uint32_t msi_index, std::uint64_t irq_cptr) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(DeviceOp::ConfigureMsi),
                                       irq_cptr,
                                       msi_index);
    }
};
static_assert(sizeof(DeviceHandle) == sizeof(CapHandle));

} // namespace oz
