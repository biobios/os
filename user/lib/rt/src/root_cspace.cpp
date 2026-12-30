#include <oz/rt/root_cspace.hpp>
#include <oz/Cptr.hpp>
#include <oz/kproto/cnode.hpp>

namespace oz::rt {
namespace {

struct RootCSpaceState {
    std::atomic<std::uint64_t>* bitmap{nullptr};
    std::size_t                 capacity{0};
    std::size_t                 active_words{0};
    std::atomic<std::size_t>    alloc_hint{0};
    std::uint8_t                root_size_bits{0};
    std::uint8_t                static_size_bits{0};
    bool                        initialized{false};
};

constinit RootCSpaceState g_state{};

constexpr std::uint64_t make_word_mask(std::size_t first_bit, std::size_t bit_count) noexcept {
    if (bit_count == 0 || first_bit >= 64) {
        return 0;
    }
    const std::size_t clamped = (bit_count > 64 - first_bit) ? (64 - first_bit) : bit_count;
    const std::uint64_t low_mask = (clamped == 64) ? ~std::uint64_t{0}
                                                   : ((std::uint64_t{1} << clamped) - 1);
    return low_mask << first_bit;
}

void release_range_bits(std::atomic<std::uint64_t>* bitmap,
                        std::size_t start_slot,
                        std::size_t count) noexcept {
    std::size_t remaining = count;
    std::size_t slot = start_slot;
    while (remaining > 0) {
        const std::size_t word_idx = slot / 64;
        const std::size_t bit_idx = slot % 64;
        const std::size_t bits = ((64 - bit_idx) < remaining) ? (64 - bit_idx) : remaining;
        const std::uint64_t mask = make_word_mask(bit_idx, bits);
        (void)bitmap[word_idx].fetch_and(~mask, std::impl::memory_order_release);
        slot += bits;
        remaining -= bits;
    }
}

bool try_claim_range(std::atomic<std::uint64_t>* bitmap,
                     std::size_t start_slot,
                     std::size_t count) noexcept {
    std::size_t claimed = 0;
    std::size_t slot = start_slot;
    while (claimed < count) {
        const std::size_t word_idx = slot / 64;
        const std::size_t bit_idx = slot % 64;
        const std::size_t remaining = count - claimed;
        const std::size_t bits = ((64 - bit_idx) < remaining) ? (64 - bit_idx) : remaining;
        const std::uint64_t mask = make_word_mask(bit_idx, bits);

        std::uint64_t cur = bitmap[word_idx].load(std::impl::memory_order_relaxed);
        while (true) {
            if ((cur & mask) != 0) {
                if (claimed > 0) {
                    release_range_bits(bitmap, start_slot, claimed);
                }
                return false;
            }
            if (bitmap[word_idx].compare_exchange_weak(
                    cur, cur | mask,
                    std::impl::memory_order_acq_rel,
                    std::impl::memory_order_relaxed)) {
                break;
            }
        }

        claimed += bits;
        slot += bits;
    }
    return true;
}

} // namespace

namespace detail {

void delete_root_cptr(sys::CPtr cptr) noexcept {
    (void)RootCSpace::delete_cptr(cptr);
}

} // namespace detail

const RootCNodeConfig& RootCSpace::default_config() noexcept {
    return oz_rt_root_cnode_config;
}

bool RootCSpace::init(std::uint8_t actual_size_bits) noexcept {
    return init(actual_size_bits, oz_rt_root_cnode_config);
}

bool RootCSpace::init(std::uint8_t actual_size_bits, const RootCNodeConfig& config) noexcept {
    if (actual_size_bits == 0 || actual_size_bits > MAX_CNODE_SIZE_BITS) {
        return false;
    }
    if (!config.bitmap || config.word_count == 0) {
        return false;
    }
    if (config.static_size_bits == 0 || config.static_size_bits > MAX_CNODE_SIZE_BITS) {
        return false;
    }

    const std::size_t actual_cap = std::size_t{1} << actual_size_bits;
    const std::size_t static_cap = std::size_t{1} << config.static_size_bits;
    const std::size_t buf_cap = config.word_count * 64;

    std::size_t cap = (actual_cap < static_cap) ? actual_cap : static_cap;
    if (buf_cap < cap) {
        cap = buf_cap;
    }
    if (cap == 0) {
        return false;
    }

    const std::size_t active_words = (cap + 63) / 64;
    for (std::size_t i = 0; i < active_words; ++i) {
        config.bitmap[i].store(0, std::impl::memory_order_relaxed);
    }

    // Reserve only slot 0 (NULL-equivalent slot).
    config.bitmap[0].store(std::uint64_t{1}, std::impl::memory_order_relaxed);

    // Pre-mark trailing bits beyond capacity in the final word.
    const std::size_t rem_bits = cap % 64;
    if (rem_bits != 0) {
        const std::uint64_t tail_mask = ~((std::uint64_t{1} << rem_bits) - 1);
        (void)config.bitmap[active_words - 1].fetch_or(tail_mask, std::impl::memory_order_relaxed);
    }

    g_state.bitmap = config.bitmap;
    g_state.capacity = cap;
    g_state.active_words = active_words;
    g_state.alloc_hint.store(0, std::impl::memory_order_relaxed);
    g_state.root_size_bits = actual_size_bits;
    g_state.static_size_bits = config.static_size_bits;
    g_state.initialized = true;
    std::atomic_thread_fence(std::impl::memory_order_release);
    return true;
}

void RootCSpace::reserve_slot(std::uint32_t slot) noexcept {
    if (!g_state.initialized || slot >= g_state.capacity) {
        return;
    }
    const std::size_t word_idx = static_cast<std::size_t>(slot) / 64;
    const std::uint64_t bit_mask = std::uint64_t{1} << (slot % 64);
    (void)g_state.bitmap[word_idx].fetch_or(bit_mask, std::impl::memory_order_acq_rel);
}

void RootCSpace::reserve_range(std::uint32_t start_slot, std::size_t count) noexcept {
    if (!g_state.initialized || start_slot >= g_state.capacity || count == 0) {
        return;
    }
    const std::size_t max_count = g_state.capacity - start_slot;
    std::size_t remaining = (count > max_count) ? max_count : count;
    std::size_t slot = start_slot;
    while (remaining > 0) {
        const std::size_t word_idx = slot / 64;
        const std::size_t bit_idx = slot % 64;
        const std::size_t bits = ((64 - bit_idx) < remaining) ? (64 - bit_idx) : remaining;
        const std::uint64_t mask = make_word_mask(bit_idx, bits);
        (void)g_state.bitmap[word_idx].fetch_or(mask, std::impl::memory_order_acq_rel);
        slot += bits;
        remaining -= bits;
    }
}

std::uint32_t RootCSpace::allocate_one() noexcept {
    if (!g_state.initialized || g_state.active_words == 0) {
        return INVALID_SLOT;
    }

    const std::size_t words = g_state.active_words;
    const std::size_t start_word = g_state.alloc_hint.load(std::impl::memory_order_relaxed) % words;

    for (std::size_t offset = 0; offset < words; ++offset) {
        const std::size_t w = (start_word + offset) % words;
        std::uint64_t cur = g_state.bitmap[w].load(std::impl::memory_order_relaxed);
        while (true) {
            const std::uint64_t inv = (w == 0) ? (~cur & ~std::uint64_t{1}) : ~cur;
            if (inv == 0) {
                break;
            }
            const int bit = __builtin_ctzll(inv);
            const std::size_t slot = w * 64 + static_cast<std::size_t>(bit);
            if (slot >= g_state.capacity) {
                break;
            }
            const std::uint64_t desired = cur | (std::uint64_t{1} << bit);
            if (g_state.bitmap[w].compare_exchange_weak(
                    cur, desired,
                    std::impl::memory_order_acq_rel,
                    std::impl::memory_order_relaxed)) {
                g_state.alloc_hint.store(w, std::impl::memory_order_relaxed);
                return static_cast<std::uint32_t>(slot);
            }
        }
    }
    return INVALID_SLOT;
}

std::uint32_t RootCSpace::allocate_contiguous(std::size_t count) noexcept {
    if (!g_state.initialized || count == 0 || count >= g_state.capacity) {
        return INVALID_SLOT;
    }
    if (count == 1) {
        return allocate_one();
    }

    const std::size_t cap = g_state.capacity;
    constexpr int MAX_PASSES = 4;

    for (int pass = 0; pass < MAX_PASSES; ++pass) {
        bool saw_contention = false;
        std::size_t run_start = 1;
        std::size_t run_len = 0;

        for (std::size_t slot = 1; slot < cap; ) {
            const std::size_t word_idx = slot / 64;
            const std::size_t bit_idx = slot % 64;
            std::uint64_t word = g_state.bitmap[word_idx].load(std::impl::memory_order_relaxed);
            if (word_idx == 0) {
                word |= std::uint64_t{1};
            }

            // Skip full words quickly.
            if (bit_idx == 0 && word == ~std::uint64_t{0}) {
                run_len = 0;
                slot += 64;
                continue;
            }

            const std::size_t word_end = ((word_idx + 1) * 64 < cap) ? ((word_idx + 1) * 64) : cap;
            while (slot < word_end) {
                const std::size_t b = slot % 64;
                if ((word & (std::uint64_t{1} << b)) != 0) {
                    run_len = 0;
                    ++slot;
                    continue;
                }
                if (run_len == 0) {
                    run_start = slot;
                }
                ++run_len;
                ++slot;
                if (run_len == count) {
                    if (try_claim_range(g_state.bitmap, run_start, count)) {
                        g_state.alloc_hint.store(run_start / 64, std::impl::memory_order_relaxed);
                        return static_cast<std::uint32_t>(run_start);
                    }
                    saw_contention = true;
                    run_len = 0;
                    break;
                }
            }
        }

        if (!saw_contention) {
            break;
        }
    }

    return INVALID_SLOT;
}

Result<OwnedCPtr> RootCSpace::alloc() noexcept {
    const std::uint32_t slot = allocate_one();
    if (slot == INVALID_SLOT) {
        return OzError::OutOfSlots;
    }
    return OwnedCPtr{encode_root_slot(slot)};
}

Result<void> RootCSpace::delete_slot(std::uint32_t slot) noexcept {
    if (!g_state.initialized || slot == 0) {
        return OzError::InvalidArgument;
    }
    const sys::CPtr cptr = encode_root_slot(slot);
    if (cptr.is_null()) {
        return OzError::InvalidCptr;
    }

    // 1. Delete in kernel without holding any lock.
    auto res = kproto::cnode::delete_slot(sys::CPTR_ROOT, cptr);
    if (!res.is_ok() && res.error() != OzError::InvalidArgument) {
        // Do not release bitmap bit if the kernel slot may still be occupied.
        return res.error();
    }

    // 2. Release bitmap bit only after kernel confirmed empty/deleted.
    if (slot < g_state.capacity) {
        const std::size_t word_idx = static_cast<std::size_t>(slot) / 64;
        const std::uint64_t bit_mask = std::uint64_t{1} << (slot % 64);
        (void)g_state.bitmap[word_idx].fetch_and(~bit_mask, std::impl::memory_order_release);
    }
    return {};
}

Result<void> RootCSpace::delete_range(std::uint32_t start_slot, std::size_t count) noexcept {
    if (!g_state.initialized || start_slot == 0 || count == 0 ||
        start_slot >= g_state.capacity || count > g_state.capacity - start_slot) {
        return OzError::InvalidArgument;
    }

    OzError first_err = OzError::Success;
    for (std::size_t i = 0; i < count; ++i) {
        auto res = delete_slot(start_slot + static_cast<std::uint32_t>(i));
        if (!res.is_ok() && first_err == OzError::Success) {
            first_err = res.error();
        }
    }
    if (first_err != OzError::Success) {
        return first_err;
    }
    return {};
}

Result<void> RootCSpace::delete_cptr(sys::CPtr cptr) noexcept {
    const std::uint32_t slot = decode_root_cptr(cptr);
    if (slot == INVALID_SLOT) {
        return OzError::InvalidCptr;
    }
    return delete_slot(slot);
}

sys::CPtr RootCSpace::encode_root_slot(std::uint32_t slot) noexcept {
    if (!g_state.initialized) {
        return sys::CPTR_NULL;
    }
    return sys::CPtr{oz::encode_root_slot(slot, g_state.root_size_bits)};
}

std::uint32_t RootCSpace::decode_root_cptr(sys::CPtr cptr) noexcept {
    if (!g_state.initialized || cptr.is_null()) {
        return INVALID_SLOT;
    }
    const DecodedCptr dec = decode_cptr(cptr.raw);
    if (!dec.is_valid || dec.is_root || dec.depth != g_state.root_size_bits) {
        return INVALID_SLOT;
    }
    if (dec.address >= (std::uint64_t{1} << g_state.root_size_bits)) {
        return INVALID_SLOT;
    }
    return static_cast<std::uint32_t>(dec.address);
}

bool RootCSpace::is_used(std::uint32_t slot) noexcept {
    if (!g_state.initialized || slot >= g_state.capacity) {
        return false;
    }
    const std::size_t word_idx = static_cast<std::size_t>(slot) / 64;
    const std::uint64_t word = g_state.bitmap[word_idx].load(std::impl::memory_order_acquire);
    return (word & (std::uint64_t{1} << (slot % 64))) != 0;
}

std::uint8_t RootCSpace::root_size_bits() noexcept {
    return g_state.root_size_bits;
}

std::uint8_t RootCSpace::static_size_bits() noexcept {
    return g_state.static_size_bits;
}

std::size_t RootCSpace::capacity() noexcept {
    return g_state.capacity;
}

} // namespace oz::rt
