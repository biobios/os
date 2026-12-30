#include <oz/rt/cxx_rt.hpp>
#include <oz/rt/sync.hpp>
#include <cstddef>
#include <cstdint>

namespace {

using InitFn = void (*)();

// Clang checks byte 0 == 0 on the fast path before calling __cxa_guard_acquire,
// so the in-progress bit must live in byte 1 (leaving byte 0 as 0).
constexpr std::uint64_t GUARD_UNINIT = 0x0000ULL;
constexpr std::uint64_t GUARD_INITIALIZED = 0x0001ULL;
constexpr std::uint64_t GUARD_IN_PROGRESS = 0x0100ULL;

constinit oz::rt::Once g_init_array_once{};

} // namespace

extern "C" {
extern InitFn __init_array_start[];
extern InitFn __init_array_end[];
}

namespace oz::rt {

void run_init_array() noexcept {
    g_init_array_once.call_once([] {
        const auto start = reinterpret_cast<std::uintptr_t>(__init_array_start);
        const auto end = reinterpret_cast<std::uintptr_t>(__init_array_end);
        for (std::uintptr_t addr = start; addr + sizeof(InitFn) <= end; addr += sizeof(InitFn)) {
            const InitFn fn = *reinterpret_cast<const InitFn*>(addr);
            if (fn != nullptr) {
                fn();
            }
        }
    });
}

} // namespace oz::rt

extern "C" {

void* __dso_handle = nullptr;

int __cxa_atexit(void (*)(void*), void*, void*) noexcept {
    return 0;
}

int __cxa_guard_acquire(long long* guard_object) noexcept {
    auto* raw = reinterpret_cast<std::uint64_t*>(guard_object);
    while (true) {
        std::uint64_t cur = __atomic_load_n(raw, __ATOMIC_ACQUIRE);
        if ((cur & 0xFFULL) != 0) {
            return 0;
        }
        if (cur == GUARD_UNINIT) {
            if (__atomic_compare_exchange_n(
                    raw,
                    &cur,
                    GUARD_IN_PROGRESS,
                    false,
                    __ATOMIC_ACQ_REL,
                    __ATOMIC_ACQUIRE)) {
                return 1;
            }
            continue;
        }
        __asm__ volatile("pause" ::: "memory");
    }
}

void __cxa_guard_release(long long* guard_object) noexcept {
    auto* raw = reinterpret_cast<std::uint64_t*>(guard_object);
    __atomic_store_n(raw, GUARD_INITIALIZED, __ATOMIC_RELEASE);
}

void __cxa_guard_abort(long long* guard_object) noexcept {
    auto* raw = reinterpret_cast<std::uint64_t*>(guard_object);
    __atomic_store_n(raw, GUARD_UNINIT, __ATOMIC_RELEASE);
}

void __cxa_pure_virtual() noexcept {
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}

void* memset(void* dest, int val, std::size_t count) {
    auto* d = static_cast<std::uint8_t*>(dest);
    const auto byte_val = static_cast<std::uint8_t>(val);
    while (count-- != 0) {
        *d++ = byte_val;
    }
    return dest;
}

void* memcpy(void* dest, const void* src, std::size_t count) {
    auto* d = static_cast<std::uint8_t*>(dest);
    const auto* s = static_cast<const std::uint8_t*>(src);
    while (count-- != 0) {
        *d++ = *s++;
    }
    return dest;
}

void* memmove(void* dest, const void* src, std::size_t count) {
    auto* d = static_cast<std::uint8_t*>(dest);
    const auto* s = static_cast<const std::uint8_t*>(src);
    if (d == s || count == 0) {
        return dest;
    }
    const auto d_addr = reinterpret_cast<std::uintptr_t>(d);
    const auto s_addr = reinterpret_cast<std::uintptr_t>(s);
    if (d_addr < s_addr) {
        while (count-- != 0) {
            *d++ = *s++;
        }
    } else {
        d += count;
        s += count;
        while (count-- != 0) {
            *--d = *--s;
        }
    }
    return dest;
}

int memcmp(const void* lhs, const void* rhs, std::size_t count) {
    const auto* p1 = static_cast<const unsigned char*>(lhs);
    const auto* p2 = static_cast<const unsigned char*>(rhs);
    while (count-- != 0) {
        if (*p1 != *p2) {
            return (*p1 < *p2) ? -1 : 1;
        }
        ++p1;
        ++p2;
    }
    return 0;
}

} // extern "C"
