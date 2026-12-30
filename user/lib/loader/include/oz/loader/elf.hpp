#pragma once

#include <oz/proc_env/manifest.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::loader {

[[nodiscard]] bool parse_manifest(const std::uint8_t* elf_data,
                                  std::size_t elf_size,
                                  proc_env::Manifest& out_manifest) noexcept;

} // namespace oz::loader
