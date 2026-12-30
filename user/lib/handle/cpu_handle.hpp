#pragma once

#include "cap_handle_base.hpp"
#include "detail/invoke_helpers.hpp"
#include "handle/device_handle.hpp"
#include <cstdint>

namespace oz {

// ============================================================================
// CpuCoreInfo
// ============================================================================

struct CpuCoreInfo {
    std::uint64_t flags{0};
    std::uint32_t cpu_id{0};
    std::uint32_t apic_id{0};

    bool is_bsp() const noexcept {
        return (flags & CpuCoreFlags::BSP) != 0;
    }
};

// ============================================================================
// CpuCoreHandle
// ============================================================================

class CpuCoreHandle : public CapHandleMixin<CpuCoreHandle> {
public:
    using CapHandleMixin<CpuCoreHandle>::CapHandleMixin;

    std::int64_t get_info(CpuCoreInfo* out_info) const {
        auto res = detail::invoke_call(cptr_, static_cast<std::uint64_t>(CpuCoreOp::GetInfo));
        std::int64_t st = detail::unpack_status(res);
        if (st != 0) return st;
        if (out_info) {
            out_info->cpu_id  = static_cast<std::uint32_t>(res.rdx);
            out_info->apic_id = static_cast<std::uint32_t>(res.r10);
            out_info->flags   = res.r8;
        }
        return 0;
    }

    std::int64_t bind_base_sched(std::uint64_t sched_cptr) const {
        return detail::invoke_bind_cap(cptr_,
                                       static_cast<std::uint64_t>(CpuCoreOp::BindBaseSched),
                                       sched_cptr);
    }

    std::int64_t unbind_base_sched() const {
        return bind_base_sched(CPTR_NULL);
    }

    std::int64_t create_irq_handler(std::uint8_t vector, std::uint64_t dest_cptr) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(CpuCoreOp::CreateIrqHandler),
                                         dest_cptr,
                                         static_cast<std::uint64_t>(vector));
    }

    Result<IRQHandler> create_irq_handler(std::uint8_t vector) const {
        if (!is_valid()) return OzError::InvalidCptr;
        return detail::alloc_root_handle<IRQHandler>(
            [&](std::uint64_t dest) { return create_irq_handler(vector, dest); });
    }
};
static_assert(sizeof(CpuCoreHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// CpuControlHandle
// ============================================================================

class CpuControlHandle : public CapHandleMixin<CpuControlHandle> {
public:
    using CapHandleMixin<CpuControlHandle>::CapHandleMixin;

    static CpuControlHandle root() noexcept {
        return CpuControlHandle(encode_cptr(CAP_CPU_CONTROL, 12), false);
    }

    std::int64_t get_cpu_count(std::uint32_t* out_online_count,
                               std::uint32_t* out_bsp_cpu_id = nullptr) const {
        auto res = detail::invoke_call(cptr_, static_cast<std::uint64_t>(CpuControlOp::GetCpuCount));
        std::int64_t st = detail::unpack_status(res);
        if (st != 0) return st;
        if (out_online_count) *out_online_count = static_cast<std::uint32_t>(res.rdx);
        if (out_bsp_cpu_id) *out_bsp_cpu_id = static_cast<std::uint32_t>(res.r10);
        return 0;
    }

    std::int64_t create_core(std::uint32_t cpu_id, std::uint64_t dest_cptr) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(CpuControlOp::CreateCore),
                                         dest_cptr,
                                         static_cast<std::uint64_t>(cpu_id));
    }

    Result<CpuCoreHandle> create_core(std::uint32_t cpu_id) const {
        if (!is_valid()) return OzError::InvalidCptr;
        return detail::alloc_root_handle<CpuCoreHandle>(
            [&](std::uint64_t dest) { return create_core(cpu_id, dest); });
    }
};
static_assert(sizeof(CpuControlHandle) == sizeof(CapHandle), "Derived handle must not add members");

} // namespace oz
