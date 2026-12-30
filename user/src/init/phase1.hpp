#pragma once

#include <oz/BootInfo.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::init {

struct Phase1Handoff {
    const BootInfo* boot_info{nullptr};
    const std::uint8_t* initrd_ptr{nullptr};
    std::size_t initrd_size{0};
    rt::OwnedCPtr sched_admin_ep{};
    rt::OwnedCPtr memman_admin_ep{};
    rt::OwnedCPtr hwman_admin_ep{};
    std::uint32_t cpu_count{0};
    std::uint32_t bsp_cpu_id{0};
};

[[nodiscard]] bool run_phase1(const BootInfo* boot_info, Phase1Handoff& out) noexcept;

} // namespace oz::init
