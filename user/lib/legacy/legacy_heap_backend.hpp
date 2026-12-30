#pragma once

namespace oz {

struct ProcessStartupInfo;

// Configures the legacy link-time heap backend used by oz_syscall until
// oz_boot_env / oz_proc_env replace it.
void init_legacy_heap_backend(const ProcessStartupInfo* info) noexcept;

} // namespace oz
