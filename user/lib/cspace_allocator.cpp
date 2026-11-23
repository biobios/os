#include "cspace_allocator.hpp"

namespace oz {

constinit CSpaceSlotAllocator g_slot_allocator;

void CSpaceSlotAllocator::reset() {
    UserScopedLock guard(lock_);
    bitmap_[0] = ~0ULL;
    bitmap_[1] = ~0ULL;
    bitmap_[2] = ~0ULL;
    bitmap_[3] = 0x03FFFFFFFFFFFFFFULL;
    for (std::size_t i = 4; i < WORDS; ++i) {
        bitmap_[i] = 0;
    }
}

void CSpaceSlotAllocator::reserve_slot(std::uint32_t slot) {
    if (slot < MAX_SLOTS) {
        UserScopedLock guard(lock_);
        mark_used(slot);
    }
}

void CSpaceSlotAllocator::reserve_range(std::uint32_t start_slot, std::size_t count) {
    if (start_slot >= MAX_SLOTS || count == 0 || count > MAX_SLOTS - start_slot) return;
    UserScopedLock guard(lock_);
    for (std::size_t i = 0; i < count; ++i) {
        mark_used(start_slot + i);
    }
}

std::uint32_t CSpaceSlotAllocator::allocate_one() {
    UserScopedLock guard(lock_);
    // Word 3 の bits 58..63 から走査開始
    for (std::size_t w = 3; w < WORDS; ++w) {
        std::uint64_t inv = ~bitmap_[w];
        if (w == 3) {
            // Word 3 の 0..57 (DYNAMIC_START 未満) をマスクして除外
            inv &= ~((1ULL << (DYNAMIC_START % 64)) - 1);
        }
        if (inv == 0) continue;
        int bit = __builtin_ctzll(inv);
        std::size_t slot = w * 64 + bit;
        if (slot >= MAX_SLOTS) return INVALID_SLOT;
        bitmap_[w] |= (1ULL << bit);
        return static_cast<std::uint32_t>(slot);
    }
    return INVALID_SLOT;
}

std::uint32_t CSpaceSlotAllocator::allocate_contiguous(std::size_t count) {
    if (count == 0 || count > MAX_SLOTS) return INVALID_SLOT;
    if (count == 1) return allocate_one();

    UserScopedLock guard(lock_);

    std::size_t consecutive = 0;
    std::size_t start_idx = 0;

    for (std::size_t i = DYNAMIC_START; i < MAX_SLOTS; ++i) {
        if (!is_used(i)) {
            if (consecutive == 0) start_idx = i;
            consecutive++;
            if (consecutive == count) {
                for (std::size_t k = 0; k < count; ++k) {
                    mark_used(start_idx + k);
                }
                return static_cast<std::uint32_t>(start_idx);
            }
        } else {
            consecutive = 0;
        }
    }
    return INVALID_SLOT;
}

void CSpaceSlotAllocator::free(std::uint32_t slot, std::size_t count) {
    if (slot < DYNAMIC_START || count == 0 || slot >= MAX_SLOTS || count > MAX_SLOTS - slot) return;
    UserScopedLock guard(lock_);
    for (std::size_t k = 0; k < count; ++k) {
        std::uint32_t s = slot + static_cast<std::uint32_t>(k);
        clear_used(s);
    }
}

bool CSpaceSlotAllocator::is_used(std::size_t slot) const {
    if (slot >= MAX_SLOTS) return false;
    return (bitmap_[slot / 64] & (1ULL << (slot % 64))) != 0;
}

} // namespace oz
