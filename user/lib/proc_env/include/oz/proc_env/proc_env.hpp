#pragma once

#include <oz/proc_env/manifest.hpp>
#include <oz/proc_env/startup_info.hpp>
#include <oz/rt/rt.hpp>
#include <oz/sys/cptr.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::proc_env {

[[nodiscard]] const StartupInfo* startup_info() noexcept;
[[nodiscard]] const CapEntry* find_entry(const char* name) noexcept;
[[nodiscard]] sys::CPtr find(const char* name) noexcept;
[[nodiscard]] bool has(const char* name) noexcept;
[[nodiscard]] std::uint32_t argc() noexcept;
[[nodiscard]] const char* argv(std::size_t index) noexcept;
[[noreturn]] void exit(int status) noexcept;

} // namespace oz::proc_env

extern "C" int oz_main(int argc, const char* const* argv);
