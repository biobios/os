#pragma once

#include <oz/Result.hpp>
#include <oz/rt/sync.hpp>
#include <oz/sys/cptr.hpp>
#include <cstdint>

namespace oz::boot_env::detail {

extern rt::Spinlock g_vspace_lock;

void capture_boot_info() noexcept;
[[nodiscard]] Result<sys::CPtr> ensure_l1_pt_locked(sys::CPtr vspace,
                                                    sys::CPtr ram,
                                                    std::uint64_t vaddr) noexcept;

} // namespace oz::boot_env::detail
