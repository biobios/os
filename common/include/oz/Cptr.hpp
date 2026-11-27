#pragma once

#include <cstdint>

namespace oz {

constexpr std::uint64_t CPTR_NULL = 0x0ULL;
constexpr std::uint64_t CPTR_ROOT = 0x1ULL;


// 30-bit Compact cptr definitions (for 30-bit Hybrid Cap Transfer)
constexpr std::uint32_t COMPACT30_CPTR_NULL = 0x00000000U;
constexpr std::uint32_t COMPACT30_CPTR_ROOT = 0x00000001U;

inline constexpr std::uint32_t encode_compact30_cptr(std::uint32_t address, std::uint8_t depth) {
    if (depth == 0) return COMPACT30_CPTR_ROOT;
    if (depth > 29) return COMPACT30_CPTR_NULL;
    return (1U << depth) | (address & ((1U << depth) - 1U));
}

inline constexpr std::uint32_t normalize_to_compact30(std::uint32_t slot) {
    if (slot == 0) return encode_compact30_cptr(0, 12);
    if (slot == 1) return COMPACT30_CPTR_ROOT;
    if (slot < (1U << 12)) {
        return encode_compact30_cptr(slot, 12);
    }
    if (slot > 0x3FFFFFFFU) {
        return COMPACT30_CPTR_NULL;
    }
    return slot;
}

struct DecodedCptr {
    std::uint64_t address{0};
    std::uint8_t  depth{0};
    bool          is_root{false};
    bool          is_valid{false};
};

inline constexpr DecodedCptr decode_compact30_cptr(std::uint32_t packed_cptr) {
    if (packed_cptr == COMPACT30_CPTR_NULL) return {0, 0, false, false};
    if (packed_cptr == COMPACT30_CPTR_ROOT) return {0, 0, true, true};
    std::uint8_t depth = static_cast<std::uint8_t>(31 - __builtin_clz(packed_cptr));
    if (depth > 29) return {0, 0, false, false};
    std::uint32_t mask = (1U << depth) - 1U;
    return {packed_cptr & mask, depth, false, true};
}

// 16-bit Compact cptr definitions & backwards compatibility aliases
constexpr std::uint16_t COMPACT_CPTR_NULL = 0x0000;
constexpr std::uint16_t COMPACT_CPTR_ROOT = 0x0001;

inline constexpr std::uint16_t encode_compact_cptr(std::uint16_t address, std::uint8_t depth) {
    if (depth == 0) return COMPACT_CPTR_ROOT;
    if (depth > 15) return COMPACT_CPTR_NULL;
    return static_cast<std::uint16_t>((1U << depth) | (address & ((1U << depth) - 1U)));
}


inline constexpr DecodedCptr decode_cptr(std::uint64_t packed_cptr) {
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

/**
 * @brief Base CNode の CPtr と下位スロット番号から多段 CPtr を合成する。
 *
 * @param base_cptr 基底となる CNode の CPtr (raw slot index, CPTR_ROOT, または多段 CPtr)
 * @param slot 下位 CNode 内のスロット番号 (0 <= slot < (1 << child_size_bits))
 * @param child_size_bits 下位 CNode の radix bits (デフォルト 12, 有効範囲 1..62)
 * @param default_root_bits base_cptr が raw index の場合の基底 radix bits (デフォルト 12)
 * @return 合成された CPtr。base_cptr が無効、slot 範囲外、または深度が 63 を超える場合は CPTR_NULL。
 *
 * @note 本関数は下位 CNode にガードが設定されていない (guard_size == 0) 通常の階層 CNode を前提とする。
 */
inline constexpr std::uint64_t compose_cptr(std::uint64_t base_cptr, std::uint64_t slot,
                                            std::uint8_t child_size_bits = 12, std::uint8_t default_root_bits = 12) {
    if (base_cptr == CPTR_NULL) {
        return CPTR_NULL;
    }
    // ビットシフト未定義動作防止 (1..62)
    if (child_size_bits == 0 || child_size_bits > 62) {
        return CPTR_NULL;
    }
    if (default_root_bits == 0 || default_root_bits > 62) {
        return CPTR_NULL;
    }
    // slot 番号が下位 CNode の容量を超えている場合は即座にエラー (サイレント切り詰め防止)
    if (slot >= (1ULL << child_size_bits)) {
        return CPTR_NULL;
    }

    // raw slot index の場合は default_root_bits 深度に正規化
    std::uint64_t norm_base = to_root_cptr(base_cptr, default_root_bits);
    DecodedCptr dec = decode_cptr(norm_base);
    if (!dec.is_valid) {
        return CPTR_NULL;
    }

    if (dec.is_root) {
        return encode_cptr(slot, child_size_bits);
    }

    // 深度オーバーフロー防止 (Sentinel bit は最大 bit 63 まで)
    if (dec.depth + child_size_bits > 63) {
        return CPTR_NULL;
    }

    return encode_cptr((dec.address << child_size_bits) | slot,
                       dec.depth + child_size_bits);
}

} // namespace oz
