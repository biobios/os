#pragma once

#include <oz/Result.hpp>
#include <cstddef>

namespace oz::rt {

// Link-time heap backing hooks implemented by the active startup environment
// (e.g. oz_boot_env, oz_proc_env, or a test backend).
// Non-reentrant contract: implementations must NOT call malloc / free.
[[nodiscard]] Result<void*> heap_acquire_pages(std::size_t pages) noexcept;
void heap_release_pages(void* ptr, std::size_t pages) noexcept;

} // namespace oz::rt

extern "C" {

[[nodiscard]] void* malloc(std::size_t size) noexcept;
void free(void* ptr) noexcept;
[[nodiscard]] void* calloc(std::size_t count, std::size_t size) noexcept;
[[nodiscard]] void* realloc(void* ptr, std::size_t size) noexcept;
[[nodiscard]] void* aligned_alloc(std::size_t alignment, std::size_t size) noexcept;

} // extern "C"
