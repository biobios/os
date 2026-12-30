#pragma once

#include <oz/Cptr.hpp>
#include <compare>
#include <cstdint>

namespace oz::sys {

struct CPtr {
    std::uint64_t raw{0};

    constexpr CPtr() noexcept = default;
    constexpr explicit CPtr(std::uint64_t raw_val) noexcept : raw(raw_val) {}

    [[nodiscard]] constexpr bool is_null() const noexcept { return raw == 0; }
    [[nodiscard]] constexpr bool is_valid() const noexcept { return raw != 0; }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return raw != 0; }

    constexpr bool operator==(const CPtr&) const noexcept = default;
    constexpr auto operator<=>(const CPtr&) const noexcept = default;
};

static_assert(sizeof(CPtr) == 8);
static_assert(__is_trivially_copyable(CPtr));
static_assert(__is_standard_layout(CPtr));

inline constexpr CPtr CPTR_NULL{oz::CPTR_NULL};
inline constexpr CPtr CPTR_ROOT{oz::CPTR_ROOT};

} // namespace oz::sys
