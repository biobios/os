#pragma once

#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::device {

struct GroupCountInfo {
    std::uint32_t group_count{0};
    std::uint8_t  iommu_pt_levels{0};
    bool          iommu_enabled{false};
};

struct GroupDeviceInfo {
    std::uint64_t flags{0};
    std::uint32_t segment_bdf{0};
    std::uint32_t vendor_device_id{0};
    std::uint32_t class_code{0};
    std::uint32_t reserved{0};

    [[nodiscard]] constexpr bool flr_capable() const noexcept {
        return (flags & DeviceInfoFlags::FLR_CAPABLE) != 0;
    }
    [[nodiscard]] constexpr bool is_pcie() const noexcept {
        return (flags & DeviceInfoFlags::IS_PCIE) != 0;
    }
    [[nodiscard]] constexpr bool has_msi() const noexcept {
        return (flags & DeviceInfoFlags::HAS_MSI) != 0;
    }
    [[nodiscard]] constexpr bool has_msix() const noexcept {
        return (flags & DeviceInfoFlags::HAS_MSIX) != 0;
    }
};

struct LegacyIrqInfo {
    std::uint32_t ioapic_count{0};
    std::uint32_t max_gsi_exclusive{0};
};

struct IommuFaultInfo {
    std::uint64_t fault_addr{0};
    std::uint64_t fault_info{0};
};

// DeviceControl operations

[[nodiscard]] inline Result<GroupCountInfo> control_get_group_count(sys::CPtr dev_ctrl) noexcept {
    auto res = detail::invoke(dev_ctrl,
                              static_cast<std::uint32_t>(DeviceControlOp::GetGroupCount));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return GroupCountInfo{
        .group_count     = static_cast<std::uint32_t>(r.data[1]),
        .iommu_pt_levels = static_cast<std::uint8_t>(r.data[2]),
        .iommu_enabled   = (r.data[3] != 0),
    };
}

[[nodiscard]] inline Result<std::uint32_t> control_get_group_device_count(
    sys::CPtr dev_ctrl,
    std::uint32_t group_id) noexcept {
    auto res = detail::invoke(dev_ctrl,
                              static_cast<std::uint32_t>(DeviceControlOp::GetGroupDeviceCount),
                              static_cast<std::uint64_t>(group_id));
    if (!res.is_ok()) {
        return res.error();
    }
    return static_cast<std::uint32_t>(res.value().data[1]);
}

[[nodiscard]] inline Result<GroupDeviceInfo> control_get_group_device_info(
    sys::CPtr dev_ctrl,
    std::uint32_t group_id,
    std::uint32_t index) noexcept {
    auto res = detail::invoke(dev_ctrl,
                              static_cast<std::uint32_t>(DeviceControlOp::GetGroupDeviceInfo),
                              static_cast<std::uint64_t>(group_id),
                              static_cast<std::uint64_t>(index));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return GroupDeviceInfo{
        .flags            = r.data[4],
        .segment_bdf      = static_cast<std::uint32_t>(r.data[1]),
        .vendor_device_id = static_cast<std::uint32_t>(r.data[2]),
        .class_code       = static_cast<std::uint32_t>(r.data[3]),
        .reserved         = 0,
    };
}

[[nodiscard]] inline Result<void> control_create_group(sys::CPtr dev_ctrl,
                                                       std::uint32_t group_id,
                                                       sys::CPtr dest) noexcept {
    return detail::invoke_void(dev_ctrl,
                               static_cast<std::uint32_t>(DeviceControlOp::CreateGroup),
                               static_cast<std::uint64_t>(group_id),
                               0,
                               0,
                               0,
                               0,
                               dest);
}

[[nodiscard]] inline Result<LegacyIrqInfo> control_get_legacy_irq_info(sys::CPtr dev_ctrl) noexcept {
    auto res = detail::invoke(dev_ctrl,
                              static_cast<std::uint32_t>(DeviceControlOp::GetLegacyIrqInfo));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return LegacyIrqInfo{
        .ioapic_count      = static_cast<std::uint32_t>(r.data[1]),
        .max_gsi_exclusive = static_cast<std::uint32_t>(r.data[2]),
    };
}

[[nodiscard]] inline Result<void> control_configure_legacy_irq(
    sys::CPtr dev_ctrl,
    std::uint32_t gsi,
    std::uint64_t flags,
    sys::CPtr irq_handler = sys::CPTR_NULL) noexcept {
    return detail::invoke_optional_cap_void(
        dev_ctrl,
        static_cast<std::uint32_t>(DeviceControlOp::ConfigureLegacyIrq),
        irq_handler,
        static_cast<std::uint64_t>(gsi),
        flags);
}

// IommuGroup operations

[[nodiscard]] inline Result<void> group_bind_ioas(sys::CPtr group,
                                                  sys::CPtr root_iopt) noexcept {
    return detail::invoke_with_cap_void(group,
                                        static_cast<std::uint32_t>(IommuGroupOp::BindIOAS),
                                        root_iopt);
}

[[nodiscard]] inline Result<void> group_unbind_ioas(sys::CPtr group) noexcept {
    return detail::invoke_void(group,
                               static_cast<std::uint32_t>(IommuGroupOp::UnbindIOAS));
}

[[nodiscard]] inline Result<void> group_create_device(sys::CPtr group,
                                                      std::uint32_t segment_bdf,
                                                      sys::CPtr dest) noexcept {
    return detail::invoke_void(group,
                               static_cast<std::uint32_t>(IommuGroupOp::CreateDevice),
                               static_cast<std::uint64_t>(segment_bdf),
                               0,
                               0,
                               0,
                               0,
                               dest);
}

[[nodiscard]] inline Result<void> group_set_fault_notification(
    sys::CPtr group,
    sys::CPtr send_notif,
    std::uint64_t mask_lo = 0,
    std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_optional_cap_void(
        group,
        static_cast<std::uint32_t>(IommuGroupOp::SetFaultNotification),
        send_notif,
        mask_lo,
        mask_hi);
}

[[nodiscard]] inline Result<IommuFaultInfo> group_get_last_fault(sys::CPtr group) noexcept {
    auto res = detail::invoke(group,
                              static_cast<std::uint32_t>(IommuGroupOp::GetLastFault));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return IommuFaultInfo{
        .fault_addr = r.data[1],
        .fault_info = r.data[2],
    };
}

// Device operations

[[nodiscard]] inline Result<void> set_bus_master(sys::CPtr dev,
                                                 bool enable) noexcept {
    return detail::invoke_void(dev,
                               static_cast<std::uint32_t>(DeviceOp::SetBusMaster),
                               enable ? 1ULL : 0ULL);
}

[[nodiscard]] inline Result<void> derive_bar_frame(sys::CPtr dev,
                                                   std::uint32_t bar_idx,
                                                   sys::CPtr dest) noexcept {
    return detail::invoke_void(dev,
                               static_cast<std::uint32_t>(DeviceOp::DeriveBarFrame),
                               static_cast<std::uint64_t>(bar_idx),
                               0,
                               0,
                               0,
                               0,
                               dest);
}

[[nodiscard]] inline Result<std::uint32_t> read_config(sys::CPtr dev,
                                                       std::uint16_t offset,
                                                       std::uint8_t width) noexcept {
    auto res = detail::invoke(dev,
                              static_cast<std::uint32_t>(DeviceOp::ReadConfig),
                              static_cast<std::uint64_t>(offset),
                              static_cast<std::uint64_t>(width));
    if (!res.is_ok()) {
        return res.error();
    }
    return static_cast<std::uint32_t>(res.value().data[1]);
}

[[nodiscard]] inline Result<void> write_config(sys::CPtr dev,
                                               std::uint16_t offset,
                                               std::uint8_t width,
                                               std::uint32_t value) noexcept {
    return detail::invoke_void(dev,
                               static_cast<std::uint32_t>(DeviceOp::WriteConfig),
                               static_cast<std::uint64_t>(offset),
                               static_cast<std::uint64_t>(width),
                               static_cast<std::uint64_t>(value));
}

[[nodiscard]] inline Result<void> reset(sys::CPtr dev,
                                        std::uint64_t phase = 0) noexcept {
    return detail::invoke_void(dev,
                               static_cast<std::uint32_t>(DeviceOp::Reset),
                               phase);
}

[[nodiscard]] inline Result<void> configure_msi(
    sys::CPtr dev,
    std::uint32_t msi_index,
    sys::CPtr irq_handler = sys::CPTR_NULL) noexcept {
    return detail::invoke_optional_cap_void(dev,
                                            static_cast<std::uint32_t>(DeviceOp::ConfigureMsi),
                                            irq_handler,
                                            static_cast<std::uint64_t>(msi_index));
}

} // namespace oz::kproto::device
