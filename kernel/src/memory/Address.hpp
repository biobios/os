#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>

namespace oz {

[[noreturn]] void kernel_panic(const char* msg);

inline constexpr std::size_t    PAGE_SIZE        = 4096ULL;
inline constexpr std::uintptr_t PAGE_MASK        = 0xFFFULL;
inline constexpr std::uintptr_t MAX_PHYS_ADDR    = 0x000F'FFFF'FFFF'FFFFULL; // x86_64 52-bit physical limit
inline constexpr std::uintptr_t USER_SPACE_LIMIT = 0x0000'8000'0000'0000ULL; // 48-bit canonical lower half

namespace detail {
inline constexpr std::uintptr_t DIRECT_MAP_OFFSET  = 0xFFFF'8800'0000'0000ULL;
inline constexpr std::uintptr_t DIRECT_MAP_END     = 0xFFFF'C800'0000'0000ULL; // 64 TiB direct-map window
inline constexpr std::uintptr_t DIRECT_MAP_SPAN    = DIRECT_MAP_END - DIRECT_MAP_OFFSET;
inline constexpr std::uintptr_t KERNEL_VIRT_OFFSET = 0xFFFF'FFFF'8000'0000ULL;
} // namespace detail

// Temporary compatibility aliases (removed in Commit 3)
using detail::DIRECT_MAP_OFFSET;
using detail::DIRECT_MAP_END;
using detail::KERNEL_VIRT_OFFSET;

class PhysAddr {
private:
    std::uintptr_t value_{0};
    constexpr explicit PhysAddr(std::uintptr_t v) noexcept : value_(v) {}

public:
    constexpr PhysAddr() noexcept = default;

    static constexpr PhysAddr null() noexcept { return PhysAddr{0}; }
    static constexpr PhysAddr from_raw(std::uintptr_t v) noexcept { return PhysAddr{v}; }
    static constexpr bool try_from_raw(std::uintptr_t v, PhysAddr& out) noexcept {
        if (v > MAX_PHYS_ADDR) return false;
        out = PhysAddr{v};
        return true;
    }

    constexpr std::uintptr_t raw() const noexcept { return value_; }
    constexpr bool is_null() const noexcept { return value_ == 0; }
    constexpr explicit operator bool() const noexcept { return value_ != 0; }
    constexpr bool is_page_aligned() const noexcept { return (value_ & PAGE_MASK) == 0; }

    constexpr PhysAddr align_down(std::size_t align = PAGE_SIZE) const noexcept {
        return PhysAddr{value_ & ~(align - 1)};
    }
    constexpr PhysAddr add(std::size_t bytes) const noexcept {
        return PhysAddr{value_ + bytes};
    }

    constexpr auto operator<=>(const PhysAddr&) const noexcept = default;
};

static_assert(sizeof(PhysAddr) == 8);
static_assert(alignof(PhysAddr) == 8);
static_assert(__is_trivially_copyable(PhysAddr));
static_assert(!__is_polymorphic(PhysAddr));

class PhysFrame {
private:
    std::uintptr_t value_{0};
    constexpr explicit PhysFrame(std::uintptr_t v) noexcept : value_(v) {}

public:
    constexpr PhysFrame() noexcept = default;

    static constexpr PhysFrame null() noexcept { return PhysFrame{0}; }

    static constexpr bool try_from(PhysAddr addr, PhysFrame& out) noexcept {
        std::uintptr_t v = addr.raw();
        if ((v & PAGE_MASK) != 0 || v > MAX_PHYS_ADDR) return false;
        out = PhysFrame{v};
        return true;
    }
    static constexpr bool try_from_raw(std::uintptr_t v, PhysFrame& out) noexcept {
        return try_from(PhysAddr::from_raw(v), out);
    }
    static inline PhysFrame from_checked(PhysAddr addr) {
        PhysFrame out{};
        if (!try_from(addr, out)) {
            kernel_panic("PhysFrame: misaligned or exceeds MAX_PHYS_ADDR");
        }
        return out;
    }
    static inline PhysFrame from_raw_checked(std::uintptr_t v) {
        return from_checked(PhysAddr::from_raw(v));
    }

    constexpr PhysAddr addr() const noexcept { return PhysAddr::from_raw(value_); }
    constexpr std::uintptr_t raw() const noexcept { return value_; }
    constexpr std::uint64_t pfn() const noexcept { return value_ >> 12; }
    constexpr bool is_null() const noexcept { return value_ == 0; }
    constexpr explicit operator bool() const noexcept { return value_ != 0; }

    constexpr bool try_next(std::size_t pages, PhysFrame& out) const noexcept {
        if (pages > (MAX_PHYS_ADDR - value_) / PAGE_SIZE) return false;
        out = PhysFrame{value_ + pages * PAGE_SIZE};
        return true;
    }
    inline PhysFrame next(std::size_t pages = 1) const {
        PhysFrame out{};
        if (!try_next(pages, out)) {
            kernel_panic("PhysFrame::next: overflow or exceeds MAX_PHYS_ADDR");
        }
        return out;
    }

    constexpr auto operator<=>(const PhysFrame&) const noexcept = default;
};

static_assert(sizeof(PhysFrame) == 8);
static_assert(alignof(PhysFrame) == 8);
static_assert(__is_trivially_copyable(PhysFrame));
static_assert(!__is_polymorphic(PhysFrame));

class VirtAddr {
private:
    std::uintptr_t value_{0};
    constexpr explicit VirtAddr(std::uintptr_t v) noexcept : value_(v) {}

public:
    constexpr VirtAddr() noexcept = default;

    static constexpr VirtAddr null() noexcept { return VirtAddr{0}; }
    static constexpr VirtAddr from_raw(std::uintptr_t v) noexcept { return VirtAddr{v}; }
    static inline VirtAddr from_ptr(const void* p) noexcept {
        return VirtAddr{reinterpret_cast<std::uintptr_t>(p)};
    }

    constexpr std::uintptr_t raw() const noexcept { return value_; }
    constexpr bool is_null() const noexcept { return value_ == 0; }
    constexpr explicit operator bool() const noexcept { return value_ != 0; }
    constexpr bool is_user() const noexcept { return value_ < USER_SPACE_LIMIT; }
    constexpr bool is_page_aligned() const noexcept { return (value_ & PAGE_MASK) == 0; }
    constexpr bool is_canonical() const noexcept {
        std::uintptr_t top = value_ >> 47;
        return top == 0 || top == 0x1FFFFULL;
    }

    constexpr std::size_t pml4_index() const noexcept { return (value_ >> 39) & 0x1FFU; }
    constexpr std::size_t pdpt_index() const noexcept { return (value_ >> 30) & 0x1FFU; }
    constexpr std::size_t pd_index()   const noexcept { return (value_ >> 21) & 0x1FFU; }
    constexpr std::size_t pt_index()   const noexcept { return (value_ >> 12) & 0x1FFU; }
    constexpr std::size_t page_offset() const noexcept { return value_ & PAGE_MASK; }

    template <typename T>
    T* as_ptr() const noexcept {
        return reinterpret_cast<T*>(value_);
    }

    constexpr auto operator<=>(const VirtAddr&) const noexcept = default;
};

static_assert(sizeof(VirtAddr) == 8);
static_assert(alignof(VirtAddr) == 8);
static_assert(__is_trivially_copyable(VirtAddr));
static_assert(!__is_polymorphic(VirtAddr));

class UserVirtAddr {
private:
    std::uintptr_t value_{0};
    constexpr explicit UserVirtAddr(std::uintptr_t v) noexcept : value_(v) {}

public:
    constexpr UserVirtAddr() noexcept = default;

    static constexpr bool try_from(std::uintptr_t v, UserVirtAddr& out) noexcept {
        if (v >= USER_SPACE_LIMIT) return false;
        out = UserVirtAddr{v};
        return true;
    }
    static constexpr bool try_from_range(std::uintptr_t v, std::size_t len, UserVirtAddr& out) noexcept {
        if (v >= USER_SPACE_LIMIT || len > USER_SPACE_LIMIT - v) return false;
        out = UserVirtAddr{v};
        return true;
    }

    constexpr std::uintptr_t raw() const noexcept { return value_; }
    constexpr VirtAddr to_virt() const noexcept { return VirtAddr::from_raw(value_); }
    constexpr bool is_non_null() const noexcept { return value_ != 0; }
    constexpr auto operator<=>(const UserVirtAddr&) const noexcept = default;
};

static_assert(sizeof(UserVirtAddr) == 8);
static_assert(alignof(UserVirtAddr) == 8);
static_assert(__is_trivially_copyable(UserVirtAddr));
static_assert(!__is_polymorphic(UserVirtAddr));

// Convert PhysAddr to direct-mapped virtual address (rejects null and out-of-range)
template <typename T = void>
inline T* phys_to_virt(PhysAddr pa) {
    std::uintptr_t raw = pa.raw();
    if (raw == 0 || raw >= detail::DIRECT_MAP_SPAN) {
        kernel_panic("phys_to_virt: null or out-of-range physical address");
    }
    return reinterpret_cast<T*>(raw + detail::DIRECT_MAP_OFFSET);
}

template <typename T = void>
inline T* phys_to_virt(PhysFrame pf) {
    return phys_to_virt<T>(pf.addr());
}

// Convert direct-mapped virtual address to PhysAddr (panics if outside direct map)
inline PhysAddr virt_to_phys_direct(const void* virt_ptr) {
    std::uintptr_t v = reinterpret_cast<std::uintptr_t>(virt_ptr);
    if (v < detail::DIRECT_MAP_OFFSET || v >= detail::DIRECT_MAP_END) {
        kernel_panic("virt_to_phys_direct: pointer outside direct map");
    }
    return PhysAddr::from_raw(v - detail::DIRECT_MAP_OFFSET);
}

inline PhysAddr virt_to_phys_direct(VirtAddr va) {
    return virt_to_phys_direct(va.as_ptr<const void>());
}

// Convert Higher-Half kernel image virtual address to PhysAddr
inline PhysAddr kernel_virt_to_phys(const void* virt_ptr) {
    std::uintptr_t v = reinterpret_cast<std::uintptr_t>(virt_ptr);
    if (v < detail::KERNEL_VIRT_OFFSET) {
        kernel_panic("kernel_virt_to_phys: pointer below KERNEL_VIRT_OFFSET");
    }
    return PhysAddr::from_raw(v - detail::KERNEL_VIRT_OFFSET);
}

inline PhysAddr kernel_virt_to_phys(VirtAddr va) {
    return kernel_virt_to_phys(va.as_ptr<const void>());
}

constexpr VirtAddr kernel_virt_base() noexcept {
    return VirtAddr::from_raw(detail::KERNEL_VIRT_OFFSET);
}

constexpr bool is_direct_mappable_span(PhysAddr base, std::size_t size) noexcept {
    return !base.is_null() && base.raw() < detail::DIRECT_MAP_SPAN &&
           size <= detail::DIRECT_MAP_SPAN - base.raw();
}

// ===========================================================================
// Temporary compatibility layer (removed in Commit 3)
// ===========================================================================
template <typename T = void>
class PhysicalAddress;

class PhysicalAddressProvider {
protected:
    template <typename T = void>
    static constexpr PhysicalAddress<T> createPhysicalAddress(std::uintptr_t v) {
        return PhysicalAddress<T>{v};
    }

    template <typename T = void>
    static constexpr PhysicalAddress<T> offsetPhysicalAddress(PhysicalAddress<T> p, std::ptrdiff_t offset) {
        return PhysicalAddress<T>{p.value + offset};
    }

    template <typename T = void>
    static constexpr PhysicalAddress<T> nullPhysicalAddress() {
        return PhysicalAddress<T>{0};
    }
};

template <typename T>
class PhysicalAddress {
private:
    std::uintptr_t value;

    constexpr explicit PhysicalAddress(std::uintptr_t v) : value{v} {}
    constexpr PhysicalAddress() : value{0} {}

public:
    constexpr PhysicalAddress(const PhysicalAddress&) = default;
    constexpr PhysicalAddress& operator=(const PhysicalAddress&) = default;

    constexpr std::uintptr_t get() const { return value; }
    constexpr explicit operator bool() const { return value != 0; }
    constexpr bool operator==(const PhysicalAddress& other) const { return value == other.value; }
    constexpr bool operator!=(const PhysicalAddress& other) const { return value != other.value; }
    constexpr bool operator<(const PhysicalAddress& other) const { return value < other.value; }
    constexpr bool operator<=(const PhysicalAddress& other) const { return value <= other.value; }
    constexpr bool operator>(const PhysicalAddress& other) const { return value > other.value; }
    constexpr bool operator>=(const PhysicalAddress& other) const { return value >= other.value; }

    constexpr std::ptrdiff_t operator-(const PhysicalAddress& other) const {
        return static_cast<std::ptrdiff_t>(value - other.value);
    }

    friend class PhysicalAddressProvider;

    template <typename U>
    friend inline U* phys_to_virt(PhysicalAddress<U> phys_addr);

    template <typename To, typename From>
    friend inline PhysicalAddress<To> physical_address_cast(PhysicalAddress<From> phys);
};

template <typename To, typename From>
inline PhysicalAddress<To> physical_address_cast(PhysicalAddress<From> phys) {
    return PhysicalAddress<To>{phys.value};
}

template <typename T>
inline T* phys_to_virt(PhysicalAddress<T> phys_addr) {
    return reinterpret_cast<T*>(phys_addr.get() + DIRECT_MAP_OFFSET);
}

} // namespace oz
