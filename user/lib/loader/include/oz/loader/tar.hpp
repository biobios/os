#pragma once

#include <cstddef>
#include <cstdint>

namespace oz::loader {

struct TarFile {
    const std::uint8_t* data{nullptr};
    std::size_t size{0};
};

[[nodiscard]] TarFile tar_find_file(const std::uint8_t* tar_ptr,
                                    std::size_t tar_size,
                                    const char* filename) noexcept;

} // namespace oz::loader
