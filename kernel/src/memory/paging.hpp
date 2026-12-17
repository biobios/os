#pragma once
#include <cstddef>

namespace oz::paging {
constexpr std::size_t uefi_page_size = 4uz * 1024;

namespace x86_64 {
constexpr std::size_t page_sizes[] = {4uz * 1024, 2uz * 1024 * 1024,
                                      1024uz * 1024 * 1024};
}
} // namespace oz::paging
