#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/Result.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/rt/root_cspace.hpp>
#include <oz/sys/cptr.hpp>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::rt {

template <typename T>
concept CSpaceSlotStrategy =
    requires(T strategy, sys::CPtr cnode_cptr, std::uint32_t local_slot, sys::CPtr local_cptr) {
        { strategy.allocate_slot() } -> std::same_as<std::uint32_t>;
        { strategy.free_slot(cnode_cptr, local_slot, local_cptr) } -> std::same_as<void>;
        { strategy.is_full() } -> std::same_as<bool>;
        { strategy.capacity() } -> std::same_as<std::size_t>;
    };

class ArenaSlotStrategy {
public:
    explicit constexpr ArenaSlotStrategy(std::uint32_t capacity) noexcept
        : capacity_(capacity) {}

    ArenaSlotStrategy(const ArenaSlotStrategy&) = delete;
    ArenaSlotStrategy& operator=(const ArenaSlotStrategy&) = delete;

    ArenaSlotStrategy(ArenaSlotStrategy&& other) noexcept
        : next_slot_(other.next_slot_.load(std::impl::memory_order_relaxed)),
          capacity_(other.capacity_) {
        other.next_slot_.store(0, std::impl::memory_order_relaxed);
        other.capacity_ = 0;
    }

    ArenaSlotStrategy& operator=(ArenaSlotStrategy&& other) noexcept {
        if (this != &other) {
            next_slot_.store(other.next_slot_.load(std::impl::memory_order_relaxed),
                             std::impl::memory_order_relaxed);
            capacity_ = other.capacity_;
            other.next_slot_.store(0, std::impl::memory_order_relaxed);
            other.capacity_ = 0;
        }
        return *this;
    }

    [[nodiscard]] std::uint32_t allocate_slot() noexcept {
        std::uint32_t cur = next_slot_.load(std::impl::memory_order_relaxed);
        while (cur < capacity_) {
            if (next_slot_.compare_exchange_weak(
                    cur, cur + 1,
                    std::impl::memory_order_acq_rel,
                    std::impl::memory_order_relaxed)) {
                return cur;
            }
        }
        return RootCSpace::INVALID_SLOT;
    }

    void free_slot(sys::CPtr /*cnode_cptr*/,
                   std::uint32_t /*local_slot*/,
                   sys::CPtr /*local_cptr*/) noexcept {
        // Arena slots are reclaimed in bulk on revoke/teardown.
    }

    void reset() noexcept {
        next_slot_.store(0, std::impl::memory_order_release);
    }

    [[nodiscard]] bool is_full() const noexcept {
        return next_slot_.load(std::impl::memory_order_acquire) >= capacity_;
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    std::atomic<std::uint32_t> next_slot_{0};
    std::uint32_t              capacity_{0};
};

template <std::size_t Slots = 64>
class BitmapSlotStrategy {
    static_assert(Slots > 0, "Slots must be positive");
    static constexpr std::size_t WORDS = (Slots + 63) / 64;
    static constexpr std::size_t TAIL_BITS = Slots % 64;
    static constexpr std::uint64_t TAIL_MASK =
        (TAIL_BITS == 0) ? std::uint64_t{0} : ~((std::uint64_t{1} << TAIL_BITS) - 1);

public:
    BitmapSlotStrategy() noexcept {
        init_empty();
    }

    BitmapSlotStrategy(const BitmapSlotStrategy&) = delete;
    BitmapSlotStrategy& operator=(const BitmapSlotStrategy&) = delete;

    BitmapSlotStrategy(BitmapSlotStrategy&& other) noexcept {
        for (std::size_t i = 0; i < WORDS; ++i) {
            bitmap_[i].store(other.bitmap_[i].load(std::impl::memory_order_relaxed),
                             std::impl::memory_order_relaxed);
        }
        other.init_empty();
    }

    BitmapSlotStrategy& operator=(BitmapSlotStrategy&& other) noexcept {
        if (this != &other) {
            for (std::size_t i = 0; i < WORDS; ++i) {
                bitmap_[i].store(other.bitmap_[i].load(std::impl::memory_order_relaxed),
                                 std::impl::memory_order_relaxed);
            }
            other.init_empty();
        }
        return *this;
    }

    [[nodiscard]] std::uint32_t allocate_slot() noexcept {
        for (std::size_t w = 0; w < WORDS; ++w) {
            std::uint64_t cur = bitmap_[w].load(std::impl::memory_order_relaxed);
            while (cur != ~std::uint64_t{0}) {
                const int bit = __builtin_ctzll(~cur);
                const std::size_t slot = w * 64 + static_cast<std::size_t>(bit);
                if (slot >= Slots) {
                    return RootCSpace::INVALID_SLOT;
                }
                const std::uint64_t desired = cur | (std::uint64_t{1} << bit);
                if (bitmap_[w].compare_exchange_weak(
                        cur, desired,
                        std::impl::memory_order_acq_rel,
                        std::impl::memory_order_relaxed)) {
                    return static_cast<std::uint32_t>(slot);
                }
            }
        }
        return RootCSpace::INVALID_SLOT;
    }

    void free_slot(sys::CPtr cnode_cptr,
                   std::uint32_t local_slot,
                   sys::CPtr local_cptr) noexcept {
        if (local_slot >= Slots) {
            return;
        }
        if (cnode_cptr.is_valid() && local_cptr.is_valid()) {
            auto res = kproto::cnode::delete_slot(cnode_cptr, local_cptr);
            if (!res.is_ok() && res.error() != OzError::InvalidArgument) {
                // Keep bit reserved if kernel slot may still be populated.
                return;
            }
        }
        const std::size_t word_idx = static_cast<std::size_t>(local_slot) / 64;
        const std::uint64_t bit_mask = std::uint64_t{1} << (local_slot % 64);
        (void)bitmap_[word_idx].fetch_and(~bit_mask, std::impl::memory_order_release);
    }

    [[nodiscard]] bool is_full() const noexcept {
        for (std::size_t w = 0; w < WORDS; ++w) {
            if (bitmap_[w].load(std::impl::memory_order_acquire) != ~std::uint64_t{0}) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool is_used(std::uint32_t slot) const noexcept {
        if (slot >= Slots) {
            return false;
        }
        const std::size_t word_idx = static_cast<std::size_t>(slot) / 64;
        const std::uint64_t word = bitmap_[word_idx].load(std::impl::memory_order_acquire);
        return (word & (std::uint64_t{1} << (slot % 64))) != 0;
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return Slots; }

private:
    void init_empty() noexcept {
        for (std::size_t i = 0; i < WORDS; ++i) {
            bitmap_[i].store(0, std::impl::memory_order_relaxed);
        }
        if constexpr (TAIL_MASK != 0) {
            bitmap_[WORDS - 1].store(TAIL_MASK, std::impl::memory_order_relaxed);
        }
    }

    std::atomic<std::uint64_t> bitmap_[WORDS]{};
};

template <CSpaceSlotStrategy Strategy = ArenaSlotStrategy>
class SubCSpace {
public:
    SubCSpace(OwnedCPtr cnode_cap,
              std::uint8_t sub_depth,
              Strategy strategy,
              std::uint64_t guard_val = 0,
              std::uint8_t guard_size = 0) noexcept
        : cnode_cap_(std::move(cnode_cap)),
          guard_val_(guard_val),
          strategy_(std::move(strategy)),
          guard_size_(guard_size),
          sub_depth_(sub_depth) {
        if (cnode_cap_.is_null()) {
            return;
        }
        const DecodedCptr dec = decode_cptr(cnode_cap_.cptr().raw);
        if (!dec.is_valid || dec.is_root) {
            return;
        }
        parent_addr_ = dec.address;
        parent_depth_ = dec.depth;
        valid_geometry_ = validate_geometry(parent_depth_, sub_depth_, guard_val_, guard_size_);
    }

    ~SubCSpace() noexcept = default;

    SubCSpace(const SubCSpace&) = delete;
    SubCSpace& operator=(const SubCSpace&) = delete;

    SubCSpace(SubCSpace&& other) noexcept
        : cnode_cap_(std::move(other.cnode_cap_)),
          parent_addr_(other.parent_addr_),
          guard_val_(other.guard_val_),
          strategy_(std::move(other.strategy_)),
          parent_depth_(other.parent_depth_),
          guard_size_(other.guard_size_),
          sub_depth_(other.sub_depth_),
          valid_geometry_(other.valid_geometry_) {
        other.parent_addr_ = 0;
        other.guard_val_ = 0;
        other.parent_depth_ = 0;
        other.guard_size_ = 0;
        other.sub_depth_ = 0;
        other.valid_geometry_ = false;
    }

    SubCSpace& operator=(SubCSpace&& other) noexcept {
        if (this != &other) {
            cnode_cap_ = std::move(other.cnode_cap_);
            parent_addr_ = other.parent_addr_;
            guard_val_ = other.guard_val_;
            strategy_ = std::move(other.strategy_);
            parent_depth_ = other.parent_depth_;
            guard_size_ = other.guard_size_;
            sub_depth_ = other.sub_depth_;
            valid_geometry_ = other.valid_geometry_;
            other.parent_addr_ = 0;
            other.guard_val_ = 0;
            other.parent_depth_ = 0;
            other.guard_size_ = 0;
            other.sub_depth_ = 0;
            other.valid_geometry_ = false;
        }
        return *this;
    }

    [[nodiscard]] Result<void> set_guard(std::uint64_t guard_val, std::uint8_t guard_size) noexcept {
        if (cnode_cap_.is_null()) {
            return OzError::InvalidCptr;
        }
        if (!validate_geometry(parent_depth_, sub_depth_, guard_val, guard_size)) {
            return OzError::InvalidArgument;
        }
        auto res = kproto::cnode::set_guard(sys::CPTR_ROOT, cnode_cap_.cptr(), guard_val, guard_size);
        if (!res.is_ok()) {
            return res.error();
        }
        guard_val_ = guard_val;
        guard_size_ = guard_size;
        valid_geometry_ = true;
        return {};
    }

    [[nodiscard]] sys::CPtr encode_local_cptr(std::uint32_t local_slot) const noexcept {
        if (!valid_geometry_ || local_slot >= (std::uint64_t{1} << sub_depth_)) {
            return sys::CPTR_NULL;
        }
        const std::uint8_t local_depth = static_cast<std::uint8_t>(guard_size_ + sub_depth_);
        const std::uint64_t addr = (guard_val_ << sub_depth_) | local_slot;
        return sys::CPtr{encode_cptr(addr, local_depth)};
    }

    [[nodiscard]] sys::CPtr encode_full_cptr(std::uint32_t local_slot) const noexcept {
        if (!valid_geometry_ || local_slot >= (std::uint64_t{1} << sub_depth_)) {
            return sys::CPTR_NULL;
        }
        const std::uint64_t prefix = (parent_addr_ << guard_size_) | guard_val_;
        const std::uint64_t full_addr = (prefix << sub_depth_) | local_slot;
        return sys::CPtr{encode_cptr(full_addr, total_depth())};
    }

    [[nodiscard]] bool decode_local_slot(sys::CPtr full_cptr, std::uint32_t& out_slot) const noexcept {
        if (!valid_geometry_ || full_cptr.is_null()) {
            return false;
        }
        const DecodedCptr dec = decode_cptr(full_cptr.raw);
        if (!dec.is_valid || dec.is_root || dec.depth != total_depth()) {
            return false;
        }
        const std::uint64_t expected_prefix = (parent_addr_ << guard_size_) | guard_val_;
        if ((dec.address >> sub_depth_) != expected_prefix) {
            return false;
        }
        const std::uint64_t slot_mask = (std::uint64_t{1} << sub_depth_) - 1;
        out_slot = static_cast<std::uint32_t>(dec.address & slot_mask);
        return true;
    }

    [[nodiscard]] Result<sys::CPtr> allocate_cptr() noexcept {
        if (!valid_geometry_) {
            return OzError::InvalidCptr;
        }
        const std::uint32_t local_slot = strategy_.allocate_slot();
        if (local_slot == RootCSpace::INVALID_SLOT) {
            return OzError::OutOfSlots;
        }
        const sys::CPtr full_cptr = encode_full_cptr(local_slot);
        if (full_cptr.is_null()) {
            strategy_.free_slot(sys::CPTR_NULL, local_slot, sys::CPTR_NULL);
            return OzError::OutOfSlots;
        }
        return full_cptr;
    }

    bool free_cptr(sys::CPtr full_cptr) noexcept {
        std::uint32_t local_slot = 0;
        if (!decode_local_slot(full_cptr, local_slot)) {
            return false;
        }
        strategy_.free_slot(cnode_cap_.cptr(), local_slot, encode_local_cptr(local_slot));
        return true;
    }

    [[nodiscard]] sys::CPtr cnode_cptr() const noexcept { return cnode_cap_.cptr(); }
    [[nodiscard]] bool is_valid() const noexcept { return valid_geometry_ && cnode_cap_.is_valid(); }
    [[nodiscard]] std::uint8_t parent_depth() const noexcept { return parent_depth_; }
    [[nodiscard]] std::uint8_t sub_depth() const noexcept { return sub_depth_; }
    [[nodiscard]] std::uint64_t guard_val() const noexcept { return guard_val_; }
    [[nodiscard]] std::uint8_t guard_size() const noexcept { return guard_size_; }
    [[nodiscard]] std::uint8_t total_depth() const noexcept {
        return static_cast<std::uint8_t>(parent_depth_ + guard_size_ + sub_depth_);
    }

    [[nodiscard]] Strategy& strategy() noexcept { return strategy_; }
    [[nodiscard]] const Strategy& strategy() const noexcept { return strategy_; }

private:
    static constexpr bool validate_geometry(std::uint8_t parent_depth,
                                            std::uint8_t sub_depth,
                                            std::uint64_t guard_val,
                                            std::uint8_t guard_size) noexcept {
        if (parent_depth == 0 || sub_depth == 0 || sub_depth > MAX_CNODE_SIZE_BITS) {
            return false;
        }
        if (guard_size >= 64) {
            return false;
        }
        if (guard_size == 0) {
            if (guard_val != 0) {
                return false;
            }
        } else if ((guard_val >> guard_size) != 0) {
            return false;
        }
        return static_cast<std::size_t>(parent_depth) + guard_size + sub_depth <= 63;
    }

    OwnedCPtr     cnode_cap_{};
    std::uint64_t parent_addr_{0};
    std::uint64_t guard_val_{0};
    Strategy      strategy_;
    std::uint8_t  parent_depth_{0};
    std::uint8_t  guard_size_{0};
    std::uint8_t  sub_depth_{0};
    bool          valid_geometry_{false};
};

} // namespace oz::rt
