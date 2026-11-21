#pragma once

#include <cstdint>

namespace oz {

constexpr std::uint64_t CPTR_NULL = 0x0ULL;
constexpr std::uint64_t CPTR_ROOT = 0x1ULL;

// 16-bit Compact cptr definitions (for Hybrid Cap Transfer)
constexpr std::uint16_t COMPACT_CPTR_NULL = 0x0000;
constexpr std::uint16_t COMPACT_CPTR_ROOT = 0x0001;

inline constexpr std::uint16_t encode_compact_cptr(std::uint16_t address, std::uint8_t depth) {
    if (depth == 0) return COMPACT_CPTR_ROOT;
    if (depth > 15) return COMPACT_CPTR_NULL;
    return static_cast<std::uint16_t>((1U << depth) | (address & ((1U << depth) - 1U)));
}

struct DecodedCptr {
    std::uint64_t address{0};
    std::uint8_t  depth{0};
    bool          is_root{false};
    bool          is_valid{false};
};

inline DecodedCptr decode_cptr(std::uint64_t packed_cptr) {
    if (packed_cptr == CPTR_NULL) {
        return {0, 0, false, false}; // NullCap / Invalid
    }
    if (packed_cptr == CPTR_ROOT) {
        return {0, 0, true, true};   // Root CSlot 直接指定
    }

    // 63 - clz = 最上位の 1 が立っているビット位置 (depth: 1..63)
    std::uint8_t depth = static_cast<std::uint8_t>(63 - __builtin_clzll(packed_cptr));
    std::uint64_t mask = (depth == 64) ? ~0ULL : ((1ULL << depth) - 1);
    std::uint64_t address = packed_cptr & mask;

    return {address, depth, false, true};
}

inline constexpr std::uint64_t encode_cptr(std::uint64_t address, std::uint8_t depth) {
    if (depth == 0) return CPTR_ROOT; // depth = 0 は Root CSlot (0x1)
    if (depth > 63) return CPTR_NULL; // 無効深度
    return (1ULL << depth) | (address & ((1ULL << depth) - 1));
}

/**
 * @brief Convert a raw root CNode slot index or existing cptr to an encoded root cptr.
 *
 * If cap_or_cptr is already CPTR_ROOT or an encoded cptr (>= 1 << root_size_bits),
 * it is returned as-is. Raw slot indices in [0, (1 << root_size_bits) - 1] are encoded
 * at root_size_bits depth.
 * Note: slot 0 (e.g. CAP_SELF_VSPACE) is encoded as a valid slot 0 cptr. If 0 represents
 * an optional / null capability, callers should guard it (e.g. cap ? to_root_cptr(cap) : 0).
 */
inline constexpr std::uint64_t to_root_cptr(std::uint64_t cap_or_cptr, std::uint8_t root_size_bits = 12) {
    if (cap_or_cptr == CPTR_ROOT) return CPTR_ROOT;
    if (cap_or_cptr < (1ULL << root_size_bits)) {
        return encode_cptr(cap_or_cptr, root_size_bits);
    }
    return cap_or_cptr;
}

} // namespace oz
