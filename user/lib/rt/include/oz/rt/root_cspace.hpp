#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/Result.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace oz::rt {

namespace detail {

[[nodiscard]] constexpr std::size_t cnode_bitmap_words(std::uint8_t size_bits) noexcept {
    if (size_bits == 0 || size_bits > MAX_CNODE_SIZE_BITS) {
        return 1;
    }
    const std::size_t slots = std::size_t{1} << size_bits;
    const std::size_t words = slots / 64;
    return (words == 0) ? 1 : words;
}

} // namespace detail

struct RootCNodeConfig {
    std::atomic<std::uint64_t>* bitmap{nullptr};
    std::size_t                 word_count{0};
    std::uint8_t                static_size_bits{0};
};

class RootCSpace {
public:
    static constexpr std::uint32_t INVALID_SLOT = ~0U;
    static constexpr std::uint8_t  DEFAULT_SIZE_BITS = 12;

    static bool init(std::uint8_t actual_size_bits) noexcept;
    static bool init(std::uint8_t actual_size_bits, const RootCNodeConfig& config) noexcept;
    [[nodiscard]] static const RootCNodeConfig& default_config() noexcept;

    static void reserve_slot(std::uint32_t slot) noexcept;
    static void reserve_range(std::uint32_t start_slot, std::size_t count) noexcept;

    [[nodiscard]] static std::uint32_t allocate_one() noexcept;
    [[nodiscard]] static std::uint32_t allocate_contiguous(std::size_t count) noexcept;
    [[nodiscard]] static Result<OwnedCPtr> alloc() noexcept;

    static Result<void> delete_slot(std::uint32_t slot) noexcept;
    static Result<void> delete_range(std::uint32_t start_slot, std::size_t count) noexcept;
    static Result<void> delete_cptr(sys::CPtr cptr) noexcept;

    [[nodiscard]] static sys::CPtr encode_root_slot(std::uint32_t slot) noexcept;
    [[nodiscard]] static std::uint32_t decode_root_cptr(sys::CPtr cptr) noexcept;

    [[nodiscard]] static bool is_used(std::uint32_t slot) noexcept;
    [[nodiscard]] static std::uint8_t root_size_bits() noexcept;
    [[nodiscard]] static std::uint8_t static_size_bits() noexcept;
    [[nodiscard]] static std::size_t capacity() noexcept;
};

} // namespace oz::rt

extern "C" const oz::rt::RootCNodeConfig oz_rt_root_cnode_config;

#define OZ_ROOT_CNODE_BITS(N)                                                                   \
    static_assert((N) >= 1 && (N) <= ::oz::MAX_CNODE_SIZE_BITS,                                 \
                  "OZ_ROOT_CNODE_BITS must be in [1, MAX_CNODE_SIZE_BITS]");                    \
    alignas(64) static ::std::atomic<::std::uint64_t> oz_rt_custom_root_cnode_bitmap_           \
        [::oz::rt::detail::cnode_bitmap_words(static_cast<::std::uint8_t>(N))]{};               \
    extern "C" constinit const ::oz::rt::RootCNodeConfig oz_rt_root_cnode_config{               \
        oz_rt_custom_root_cnode_bitmap_,                                                        \
        ::oz::rt::detail::cnode_bitmap_words(static_cast<::std::uint8_t>(N)),                   \
        static_cast<::std::uint8_t>(N),                                                         \
    }
