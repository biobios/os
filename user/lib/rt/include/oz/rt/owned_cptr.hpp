#pragma once

#include <oz/sys/cptr.hpp>
#include <type_traits>
#include <utility>

namespace oz::rt {

namespace detail {

void delete_root_cptr(sys::CPtr cptr) noexcept;

} // namespace detail

class RootCSpace;

// Single-owner, move-only 8-byte RAII handle for a root CNode slot.
class OwnedCPtr {
public:
    constexpr OwnedCPtr() noexcept = default;

    ~OwnedCPtr() noexcept { reset(); }

    OwnedCPtr(const OwnedCPtr&) = delete;
    OwnedCPtr& operator=(const OwnedCPtr&) = delete;

    constexpr OwnedCPtr(OwnedCPtr&& other) noexcept
        : cptr_(other.cptr_) {
        other.cptr_ = sys::CPTR_NULL;
    }

    OwnedCPtr& operator=(OwnedCPtr&& other) noexcept {
        if (this != &other) {
            reset();
            cptr_ = other.cptr_;
            other.cptr_ = sys::CPTR_NULL;
        }
        return *this;
    }

    [[nodiscard]] static OwnedCPtr adopt(sys::CPtr cptr) noexcept {
        return OwnedCPtr{cptr};
    }

    [[nodiscard]] constexpr sys::CPtr cptr() const noexcept { return cptr_; }
    [[nodiscard]] constexpr bool is_valid() const noexcept { return cptr_.is_valid(); }
    [[nodiscard]] constexpr bool is_null() const noexcept { return cptr_.is_null(); }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return is_valid(); }
    [[nodiscard]] constexpr explicit operator sys::CPtr() const noexcept { return cptr_; }

    [[nodiscard]] constexpr sys::CPtr release() noexcept {
        const sys::CPtr out = cptr_;
        cptr_ = sys::CPTR_NULL;
        return out;
    }

    void reset() noexcept {
        if (cptr_.is_valid()) {
            const sys::CPtr target = cptr_;
            cptr_ = sys::CPTR_NULL;
            detail::delete_root_cptr(target);
        }
    }

    constexpr void swap(OwnedCPtr& other) noexcept {
        const sys::CPtr tmp = cptr_;
        cptr_ = other.cptr_;
        other.cptr_ = tmp;
    }

    constexpr bool operator==(const OwnedCPtr& other) const noexcept = default;

private:
    friend class RootCSpace;

    constexpr explicit OwnedCPtr(sys::CPtr cptr) noexcept : cptr_(cptr) {}

    sys::CPtr cptr_{sys::CPTR_NULL};
};

static_assert(sizeof(OwnedCPtr) == 8);
static_assert(__is_standard_layout(OwnedCPtr));
static_assert(!__is_constructible(OwnedCPtr, const OwnedCPtr&));
static_assert(!__is_assignable(OwnedCPtr&, const OwnedCPtr&));
static_assert(__is_constructible(OwnedCPtr, OwnedCPtr&&));
static_assert(__is_assignable(OwnedCPtr&, OwnedCPtr&&));

} // namespace oz::rt
