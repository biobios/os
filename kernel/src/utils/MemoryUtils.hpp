#pragma once

#include <new>

namespace oz {

template <typename T, typename... Args>
constexpr T* construct_at(T* p, Args&&... args) {
    return ::new (static_cast<void*>(p)) T(static_cast<Args&&>(args)...);
}

template <typename T>
constexpr void destroy_at(T* p) {
    p->~T();
}

} // namespace oz
