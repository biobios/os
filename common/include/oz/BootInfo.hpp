#pragma once

#include <cstdint>

namespace oz {

struct BootInfo {
    std::uint64_t initrd_size;
    std::uint64_t initrd_offset;
    std::uint64_t fb_phys_addr;
    std::uint64_t fb_size;
    std::uint32_t fb_width;
    std::uint32_t fb_height;
    std::uint32_t ram_cap_start;     // First slot of Ram caps given to init
    std::uint32_t ram_cap_count;     // Number of Ram caps
};
static_assert(__is_trivially_copyable(BootInfo));
static_assert(sizeof(BootInfo) == 48);

} // namespace oz
