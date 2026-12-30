#pragma once

#include <oz/proc_env/startup_info.hpp>

namespace oz::proc_env::detail {

void init_env(const StartupInfo* info) noexcept;
void init_heap(const StartupInfo* info) noexcept;
[[nodiscard]] const char* const* argv_ptr() noexcept;

} // namespace oz::proc_env::detail
