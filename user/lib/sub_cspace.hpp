#pragma once

#include <oz/Result.hpp>
#include <oz/Cptr.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/CapabilityTypes.hpp>
#include "cap_handle_base.hpp"
#include "cspace_allocator.hpp"
#include <cstdint>
#include <cstddef>
#include <concepts>
#include <utility>

namespace oz {

template <typename T>
concept CSpaceSlotStrategy = requires(T strategy, const CapHandle& cnode, std::uint32_t slot, std::uint8_t sub_depth) {
    { strategy.allocate_slot() } -> std::same_as<std::uint32_t>;
    { strategy.free_slot(cnode, slot, sub_depth) } -> std::same_as<void>;
    { strategy.is_full() } -> std::same_as<bool>;
    { strategy.capacity() } -> std::same_as<std::size_t>;
};

class ArenaSlotStrategy {
public:
    explicit constexpr ArenaSlotStrategy(std::uint16_t capacity)
        : capacity_(capacity) {}

    std::uint32_t allocate_slot() noexcept {
        if (next_slot_ >= capacity_) return CSpaceSlotAllocator::INVALID_SLOT;
        return next_slot_++;
    }

    void free_slot(const CapHandle& /*cnode*/, std::uint32_t /*slot*/, std::uint8_t /*sub_depth*/) noexcept {
        // 一括破棄に委ねる
    }

    bool is_full() const noexcept { return next_slot_ >= capacity_; }
    std::size_t capacity() const noexcept { return capacity_; }

private:
    std::uint16_t next_slot_{0};
    std::uint16_t capacity_{0};
};

template <std::size_t Slots = 64>
class BitmapSlotStrategy {
    static_assert(Slots > 0 && Slots % 64 == 0, "Slots must be a multiple of 64");
    static constexpr std::size_t WORDS = Slots / 64;

public:
    constexpr BitmapSlotStrategy() = default;

    std::uint32_t allocate_slot() noexcept {
        for (std::size_t i = 0; i < WORDS; ++i) {
            if (bitmap_[i] != ~0ULL) {
                int bit = __builtin_ctzll(~bitmap_[i]);
                bitmap_[i] |= (1ULL << bit);
                return static_cast<std::uint32_t>(i * 64 + bit);
            }
        }
        return CSpaceSlotAllocator::INVALID_SLOT;
    }

    void free_slot(const CapHandle& cnode, std::uint32_t slot, std::uint8_t sub_depth) noexcept {
        if (slot < Slots) {
            if (cnode.is_valid()) {
                sys_invoke(cnode.cptr(), static_cast<std::uint64_t>(CNodeOp::Delete), encode_cptr(slot, sub_depth));
            }
            bitmap_[slot / 64] &= ~(1ULL << (slot % 64));
        }
    }

    bool is_full() const noexcept {
        for (std::size_t i = 0; i < WORDS; ++i) {
            if (bitmap_[i] != ~0ULL) return false;
        }
        return true;
    }

    std::size_t capacity() const noexcept { return Slots; }

private:
    std::uint64_t bitmap_[WORDS]{0};
};

template <CSpaceSlotStrategy Strategy = ArenaSlotStrategy>
class SubCSpace {
public:
    SubCSpace(CapHandle cnode_cap, std::uint8_t root_depth, std::uint8_t sub_depth, Strategy strategy)
        : cnode_cap_(std::move(cnode_cap)),
          root_depth_(root_depth),
          sub_depth_(sub_depth),
          strategy_(std::move(strategy)) {}

    ~SubCSpace() {
        cnode_cap_.reset();
    }

    SubCSpace(const SubCSpace&) = delete;
    SubCSpace& operator=(const SubCSpace&) = delete;
    SubCSpace(SubCSpace&&) noexcept = default;
    SubCSpace& operator=(SubCSpace&&) noexcept = default;

    Result<std::uint64_t> allocate_cptr() {
        std::uint32_t local_slot = strategy_.allocate_slot();
        if (local_slot == CSpaceSlotAllocator::INVALID_SLOT) {
            return OzError::OutOfSlots;
        }
        DecodedCptr root_dec = decode_cptr(cnode_cap_.cptr());
        std::uint64_t combined_addr = (root_dec.address << sub_depth_) | (local_slot & ((1ULL << sub_depth_) - 1));
        std::uint8_t  total_depth   = static_cast<std::uint8_t>(root_depth_ + sub_depth_);
        return encode_cptr(combined_addr, total_depth);
    }

    void free_cptr(std::uint64_t cptr) {
        DecodedCptr dec = decode_cptr(cptr);
        if (dec.is_valid) {
            std::uint32_t local_slot = static_cast<std::uint32_t>(dec.address & ((1ULL << sub_depth_) - 1));
            strategy_.free_slot(cnode_cap_, local_slot, sub_depth_);
        }
    }

    class ScopedHandle {
    private:
        SubCSpace*    parent_{nullptr};
        std::uint64_t cptr_{CPTR_NULL};

    public:
        ScopedHandle() = default;
        ScopedHandle(SubCSpace* parent, std::uint64_t cptr) : parent_(parent), cptr_(cptr) {}
        ~ScopedHandle() { reset(); }

        ScopedHandle(const ScopedHandle&) = delete;
        ScopedHandle& operator=(const ScopedHandle&) = delete;
        ScopedHandle(ScopedHandle&& other) noexcept : parent_(other.parent_), cptr_(other.cptr_) {
            other.parent_ = nullptr;
            other.cptr_ = CPTR_NULL;
        }
        ScopedHandle& operator=(ScopedHandle&& other) noexcept {
            if (this != &other) {
                reset();
                parent_ = other.parent_;
                cptr_ = other.cptr_;
                other.parent_ = nullptr;
                other.cptr_ = CPTR_NULL;
            }
            return *this;
        }

        void reset() noexcept {
            if (parent_ && cptr_ != CPTR_NULL) {
                parent_->free_cptr(cptr_);
                cptr_ = CPTR_NULL;
                parent_ = nullptr;
            }
        }

        std::uint64_t cptr() const noexcept { return cptr_; }
        bool is_valid() const noexcept { return cptr_ != CPTR_NULL; }
    };

    Result<ScopedHandle> allocate_scoped() {
        auto res = allocate_cptr();
        if (!res.is_ok()) return res.error();
        return ScopedHandle(this, res.value());
    }

    const CapHandle& cnode_cap() const noexcept { return cnode_cap_; }
    Strategy& strategy() noexcept { return strategy_; }

private:
    CapHandle     cnode_cap_;
    std::uint8_t  root_depth_{12};
    std::uint8_t  sub_depth_{0};
    Strategy      strategy_;
};

} // namespace oz
