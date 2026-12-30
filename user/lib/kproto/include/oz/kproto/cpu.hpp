#pragma once

#include <oz/SyscallNumbers.hpp>
#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::cpu {

struct CpuCountInfo {
    std::uint32_t online_count{0};
    std::uint32_t bsp_cpu_id{0};
};

struct CpuCoreInfo {
    std::uint64_t flags{0};
    std::uint32_t cpu_id{0};
    std::uint32_t apic_id{0};

    [[nodiscard]] constexpr bool is_bsp() const noexcept {
        return (flags & CpuCoreFlags::BSP) != 0;
    }
};

[[nodiscard]] inline Result<CpuCountInfo> get_cpu_count(sys::CPtr cpu_ctrl) noexcept {
    auto res = detail::invoke(cpu_ctrl,
                              static_cast<std::uint32_t>(CpuControlOp::GetCpuCount));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return CpuCountInfo{
        .online_count = static_cast<std::uint32_t>(r.data[1]),
        .bsp_cpu_id   = static_cast<std::uint32_t>(r.data[2]),
    };
}

[[nodiscard]] inline Result<void> create_core(sys::CPtr cpu_ctrl,
                                              std::uint32_t cpu_id,
                                              sys::CPtr dest) noexcept {
    return detail::invoke_void(cpu_ctrl,
                               static_cast<std::uint32_t>(CpuControlOp::CreateCore),
                               static_cast<std::uint64_t>(cpu_id),
                               0,
                               0,
                               0,
                               0,
                               dest);
}

[[nodiscard]] inline Result<CpuCoreInfo> get_core_info(sys::CPtr cpu_core) noexcept {
    auto res = detail::invoke(cpu_core,
                              static_cast<std::uint32_t>(CpuCoreOp::GetInfo));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return CpuCoreInfo{
        .flags   = r.data[3],
        .cpu_id  = static_cast<std::uint32_t>(r.data[1]),
        .apic_id = static_cast<std::uint32_t>(r.data[2]),
    };
}

[[nodiscard]] inline Result<void> bind_base_sched(sys::CPtr cpu_core,
                                                  sys::CPtr sched_node) noexcept {
    return detail::invoke_optional_cap_void(cpu_core,
                                            static_cast<std::uint32_t>(CpuCoreOp::BindBaseSched),
                                            sched_node);
}

[[nodiscard]] inline Result<void> unbind_base_sched(sys::CPtr cpu_core) noexcept {
    return bind_base_sched(cpu_core, sys::CPTR_NULL);
}

[[nodiscard]] inline Result<void> create_irq_handler(sys::CPtr cpu_core,
                                                     std::uint8_t vector,
                                                     sys::CPtr dest) noexcept {
    return detail::invoke_void(cpu_core,
                               static_cast<std::uint32_t>(CpuCoreOp::CreateIrqHandler),
                               static_cast<std::uint64_t>(vector),
                               0,
                               0,
                               0,
                               0,
                               dest);
}

} // namespace oz::kproto::cpu
