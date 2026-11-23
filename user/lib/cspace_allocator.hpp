#pragma once

#include "spinlock.hpp"
#include <oz/CapabilityTypes.hpp>
#include <cstdint>
#include <cstddef>

namespace oz {

class CSpaceSlotAllocator {
public:
    static constexpr std::size_t MAX_SLOTS = 4096;
    static constexpr std::size_t DYNAMIC_START = 250;
    static constexpr std::uint32_t INVALID_SLOT = ~0U;
    static constexpr std::size_t WORDS = MAX_SLOTS / 64; // 64 words (512 bytes)

    constexpr CSpaceSlotAllocator() {
        bitmap_[0] = ~0ULL; // Word 0: 0..63 (Null, Initial Endpoints & Prewired 1..63)
        bitmap_[1] = ~0ULL; // Word 1: 64..127 (PT_CACHE delegation slots 64..127)
        bitmap_[2] = ~0ULL; // Word 2: 128..191 (System Expansion Reserved)
        bitmap_[3] = 0x03FFFFFFFFFFFFFFULL; // Word 3: bits 0..57 (slots 192..249: System Reserved)
    }

    static constexpr bool is_reserved_slot(std::size_t slot) {
        return slot < DYNAMIC_START;
    }

    void reset();
    void reserve_slot(std::uint32_t slot);
    void reserve_range(std::uint32_t start_slot, std::size_t count);
    std::uint32_t allocate_one();
    std::uint32_t allocate_contiguous(std::size_t count);
    void free(std::uint32_t slot, std::size_t count = 1);
    bool is_used(std::size_t slot) const;

private:
    void mark_used(std::size_t slot) {
        bitmap_[slot / 64] |= (1ULL << (slot % 64));
    }

    void clear_used(std::size_t slot) {
        bitmap_[slot / 64] &= ~(1ULL << (slot % 64));
    }

    UserSpinlock  lock_{};
    std::uint64_t bitmap_[WORDS]{
        ~0ULL, // Word 0: 0..63
        ~0ULL, // Word 1: 64..127
        ~0ULL, // Word 2: 128..191
        0x03FFFFFFFFFFFFFFULL, // Word 3: 192..249
        0
    };
};

extern CSpaceSlotAllocator g_slot_allocator;

} // namespace oz
