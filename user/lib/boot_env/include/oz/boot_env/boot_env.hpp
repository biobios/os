#pragma once

#include <oz/BootInfo.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Result.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/rt/rt.hpp>
#include <oz/sys/cptr.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::boot_env {

inline constexpr std::uint8_t ROOT_CNODE_SIZE_BITS = 12;
inline constexpr std::uint64_t BOOTINFO_TEMP_VADDR = 0x680000000000ULL;
inline constexpr std::uint64_t HEAP_VIRT_BASE = 0x008000000000ULL;

[[nodiscard]] const BootInfo* boot_info() noexcept;

[[nodiscard]] inline sys::CPtr self_vspace() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_SELF_VSPACE);
}

[[nodiscard]] inline sys::CPtr self_cnode() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_SELF_CNODE);
}

[[nodiscard]] inline sys::CPtr self_tcb() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_SELF_TCB);
}

[[nodiscard]] inline sys::CPtr ram_cap() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_RAM);
}

[[nodiscard]] inline sys::CPtr boot_info_cap() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_BOOTINFO);
}

[[nodiscard]] inline sys::CPtr initrd_cap() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_INITRD);
}

[[nodiscard]] inline sys::CPtr framebuffer_cap() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_FRAMEBUFFER);
}

[[nodiscard]] inline sys::CPtr device_control_cap() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_DEVICE_CONTROL);
}

[[nodiscard]] inline sys::CPtr cpu_control_cap() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_CPU_CONTROL);
}

[[nodiscard]] inline sys::CPtr root_ioport_cap() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_ROOT_IOPORT);
}

[[nodiscard]] inline sys::CPtr root_ioport_high_cap() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_ROOT_IOPORT_HIGH);
}

[[nodiscard]] inline sys::CPtr root_sched_node_cap() noexcept {
    return rt::RootCSpace::encode_root_slot(CAP_ROOT_SCHED_NODE);
}

void reserve_kernel_slots() noexcept;
void reserve_active_slots() noexcept;

[[nodiscard]] Result<void> map_frame(std::uint64_t vaddr,
                                     sys::CPtr frame,
                                     std::size_t page_count,
                                     std::uint64_t map_flags = MapFrameFlags::WRITABLE,
                                     sys::CPtr ram = sys::CPTR_NULL) noexcept;

[[noreturn]] void halt() noexcept;

} // namespace oz::boot_env

extern "C" int oz_boot_main(const oz::BootInfo* boot_info);
