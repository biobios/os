#pragma once

#include <cstdint>

namespace oz {

constexpr std::uint64_t CPTR_NULL = 0x0ULL;
constexpr std::uint64_t CPTR_ROOT = 0x1ULL;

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

} // namespace oz
