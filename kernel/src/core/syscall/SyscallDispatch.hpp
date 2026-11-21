#pragma once

#include <cstdint>
#include <cstddef>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <concepts>

#include <bits/integer_sequence.hpp>
#include <bits/fundamental_traits.hpp>

#include "core/syscall/SyscallCommon.hpp"
#include "core/CNode.hpp"

namespace oz {

// Alias from ozlib impl namespace if not in std
using std::impl::index_sequence;
using std::impl::index_sequence_for;
using std::impl::is_enum_v;


// ===========================================================================
// Concepts
// ===========================================================================

template <typename T>
concept KernelObjectCap = requires { CapTraits<T>::type; };

// ===========================================================================
// Argument Wrapper Types
// ===========================================================================

struct UserAddress {
    std::uintptr_t value{0};

    constexpr UserAddress() = default;
    constexpr explicit UserAddress(std::uintptr_t val) : value(val) {}
    constexpr operator std::uintptr_t() const { return value; }
};

template <typename T>
struct UserPtr {
    T* ptr{nullptr};

    constexpr UserPtr() = default;
    constexpr explicit UserPtr(std::uintptr_t addr) : ptr(reinterpret_cast<T*>(addr)) {}
    constexpr T* operator->() const { return ptr; }
    constexpr T& operator*() const { return *ptr; }
    constexpr explicit operator bool() const { return ptr != nullptr; }
    constexpr T* get() const { return ptr; }
};

template <typename T, CapRights Rights = CapRights::WRITE>
struct CapRef {
    T* ptr{nullptr};

    constexpr CapRef() = default;
    constexpr explicit CapRef(T* p) : ptr(p) {}
    constexpr T* operator->() const { return ptr; }
    constexpr T& operator*() const { return *ptr; }
    constexpr operator T*() const { return ptr; }
    constexpr T* get() const { return ptr; }
};

// ===========================================================================
// Extraction Result & Raw Register Access
// ===========================================================================

template <typename T>
struct ArgExtractResult {
    std::optional<T> value;
    int error = 0; // 0 on success, SYS_ERR_* on failure

    constexpr bool ok() const { return value.has_value() && error == 0; }

    static ArgExtractResult<T> success(T v) {
        return ArgExtractResult<T>{ std::optional<T>(std::move(v)), 0 };
    }

    static ArgExtractResult<T> failure(int err) {
        return ArgExtractResult<T>{ std::nullopt, err };
    }
};

inline std::uint64_t get_syscall_arg(const SyscallArgs& args, std::size_t idx) {
    switch (idx) {
        case 0: return args.rdi;
        case 1: return args.rsi;
        case 2: return args.rdx;
        case 3: return args.r10;
        case 4: return args.r8;
        case 5: return args.r9;
        default: return 0;
    }
}

// ===========================================================================
// SyscallArgExtractor: Type-safe argument decoding (Modern C++ Concepts / requires)
// ===========================================================================

template <typename T>
struct SyscallArgExtractor;

// 1. Integral types (uint64_t, int, size_t, etc.)
template <typename T>
    requires std::is_integral_v<T>
struct SyscallArgExtractor<T> {
    static ArgExtractResult<T> extract(std::uint64_t raw) {
        return ArgExtractResult<T>::success(static_cast<T>(raw));
    }
};

// 2. Enum types (Syscall, CapRights, etc.)
template <typename T>
    requires is_enum_v<T>
struct SyscallArgExtractor<T> {
    static ArgExtractResult<T> extract(std::uint64_t raw) {
        return ArgExtractResult<T>::success(static_cast<T>(raw));
    }
};

// 3. UserAddress (validated single user address)
template <>
struct SyscallArgExtractor<UserAddress> {
    static ArgExtractResult<UserAddress> extract(std::uint64_t raw) {
        if (!is_user_address(raw)) {
            return ArgExtractResult<UserAddress>::failure(SYS_ERR_INVALID);
        }
        return ArgExtractResult<UserAddress>::success(UserAddress{raw});
    }
};

// 4. UserPtr<T> (validated user pointer of sizeof(T) and aligned)
template <typename T>
struct SyscallArgExtractor<UserPtr<T>> {
    static ArgExtractResult<UserPtr<T>> extract(std::uint64_t raw) {
        if (!is_user_buffer(raw, sizeof(T)) || (raw % alignof(T) != 0)) {
            return ArgExtractResult<UserPtr<T>>::failure(SYS_ERR_INVALID);
        }
        return ArgExtractResult<UserPtr<T>>::success(UserPtr<T>{raw});
    }
};

// 5. SlotRef<SlotRights, ParentRights>
template <CapRights SlotRights, CapRights ParentRights>
struct SyscallArgExtractor<SlotRef<SlotRights, ParentRights>> {
    static ArgExtractResult<SlotRef<SlotRights, ParentRights>> extract(Capability& root_slot, std::uint64_t raw_cptr) {
        ResolvedSlot res = resolve_cslot(root_slot, raw_cptr);
        if (res.error != 0) {
            return ArgExtractResult<SlotRef<SlotRights, ParentRights>>::failure(res.error);
        }

        // 1. 親 CNode に対する権限チェック
        if constexpr (ParentRights != CapRights::NONE) {
            if (!has_rights(res.parent_rights, ParentRights)) {
                return ArgExtractResult<SlotRef<SlotRights, ParentRights>>::failure(SYS_ERR_PERM);
            }
        }

        // 2. 目的のスロット自体の権限チェック
        if constexpr (SlotRights != CapRights::NONE) {
            if (!res.slot || !res.slot->has_rights(SlotRights)) {
                return ArgExtractResult<SlotRef<SlotRights, ParentRights>>::failure(SYS_ERR_PERM);
            }
        }

        return ArgExtractResult<SlotRef<SlotRights, ParentRights>>::success(
            SlotRef<SlotRights, ParentRights>{res.parent_cnode, res.slot, res.parent_rights}
        );
    }

    static ArgExtractResult<SlotRef<SlotRights, ParentRights>> extract(ExecutionContext* ctx, std::uint64_t raw_cptr) {
        ResolvedSlot res = resolve_cslot(ctx, raw_cptr);
        if (res.error != 0) {
            return ArgExtractResult<SlotRef<SlotRights, ParentRights>>::failure(res.error);
        }

        if constexpr (ParentRights != CapRights::NONE) {
            if (!has_rights(res.parent_rights, ParentRights)) {
                return ArgExtractResult<SlotRef<SlotRights, ParentRights>>::failure(SYS_ERR_PERM);
            }
        }

        if constexpr (SlotRights != CapRights::NONE) {
            if (!res.slot || !res.slot->has_rights(SlotRights)) {
                return ArgExtractResult<SlotRef<SlotRights, ParentRights>>::failure(SYS_ERR_PERM);
            }
        }

        return ArgExtractResult<SlotRef<SlotRights, ParentRights>>::success(
            SlotRef<SlotRights, ParentRights>{res.parent_cnode, res.slot, res.parent_rights}
        );
    }
};
} // namespace oz
