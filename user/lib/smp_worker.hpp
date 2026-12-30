#pragma once

#include "cap_handle.hpp"
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz {

extern "C" [[noreturn]] void oz_smp_worker_trampoline();

// ============================================================================
// CoreSlotRange
// BSP 側で事前確保し、AP ワーカへ渡す連続 CNode スロット範囲。
// AP ワーカ内からは slot()/cptr() の参照のみ行い、g_slot_allocator を絶対に呼ばないこと。
// ============================================================================

class CoreSlotRange {
private:
    std::uint32_t base_{CSpaceSlotAllocator::INVALID_SLOT};
    std::uint32_t count_{0};

public:
    constexpr CoreSlotRange() = default;
    ~CoreSlotRange() { reset(); }

    CoreSlotRange(const CoreSlotRange&) = delete;
    CoreSlotRange& operator=(const CoreSlotRange&) = delete;

    CoreSlotRange(CoreSlotRange&& other) noexcept
        : base_(other.base_), count_(other.count_) {
        other.base_  = CSpaceSlotAllocator::INVALID_SLOT;
        other.count_ = 0;
    }

    CoreSlotRange& operator=(CoreSlotRange&& other) noexcept {
        if (this != &other) {
            reset();
            base_        = other.base_;
            count_       = other.count_;
            other.base_  = CSpaceSlotAllocator::INVALID_SLOT;
            other.count_ = 0;
        }
        return *this;
    }

    bool allocate(std::uint32_t count) {
        reset();
        if (count == 0) return false;
        std::uint32_t start = g_slot_allocator.allocate_contiguous(count);
        if (start == CSpaceSlotAllocator::INVALID_SLOT) return false;
        base_  = start;
        count_ = count;
        return true;
    }

    void reset() noexcept {
        if (base_ != CSpaceSlotAllocator::INVALID_SLOT && count_ > 0) {
            for (std::uint32_t i = 0; i < count_; ++i) {
                (void)sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Delete),
                                 encode_cptr(base_ + i, 12));
            }
            g_slot_allocator.free(base_, count_);
        }
        base_  = CSpaceSlotAllocator::INVALID_SLOT;
        count_ = 0;
    }

    bool is_valid() const noexcept {
        return base_ != CSpaceSlotAllocator::INVALID_SLOT && count_ > 0;
    }

    std::uint32_t count() const noexcept { return count_; }

    std::uint32_t slot(std::uint32_t idx) const noexcept {
        return (is_valid() && idx < count_) ? (base_ + idx) : INVALID_CAP_ID;
    }

    std::uint64_t cptr(std::uint32_t idx) const noexcept {
        std::uint32_t s = slot(idx);
        return (s != INVALID_CAP_ID) ? encode_cptr(s, 12) : CPTR_NULL;
    }
};

// ============================================================================
// SmpWorker
// BSP 側から AP 上へ軽量ワーカスレッドを起動・停止・回収するヘルパ。
// 並列実行中の AP ワーカ内では malloc / free / g_slot_allocator を呼び出さない規約。
// ============================================================================

class SmpWorker {
private:
    TCBHandle       tcb_{};
    SchedNodeHandle sched_{};
    FrameHandle     stack_frame_{};
    std::uint64_t   stack_va_{0};
    std::uint64_t   stack_size_{0};
    std::uint64_t   bound_core_cptr_{CPTR_NULL};

public:
    constexpr SmpWorker() = default;
    ~SmpWorker() { destroy(); }

    SmpWorker(const SmpWorker&) = delete;
    SmpWorker& operator=(const SmpWorker&) = delete;

    SmpWorker(SmpWorker&& other) noexcept
        : tcb_(std::move(other.tcb_)),
          sched_(std::move(other.sched_)),
          stack_frame_(std::move(other.stack_frame_)),
          stack_va_(other.stack_va_),
          stack_size_(other.stack_size_),
          bound_core_cptr_(other.bound_core_cptr_) {
        other.stack_va_        = 0;
        other.stack_size_      = 0;
        other.bound_core_cptr_ = CPTR_NULL;
    }

    SmpWorker& operator=(SmpWorker&& other) noexcept {
        if (this != &other) {
            destroy();
            tcb_                   = std::move(other.tcb_);
            sched_                 = std::move(other.sched_);
            stack_frame_           = std::move(other.stack_frame_);
            stack_va_              = other.stack_va_;
            stack_size_            = other.stack_size_;
            bound_core_cptr_       = other.bound_core_cptr_;
            other.stack_va_        = 0;
            other.stack_size_      = 0;
            other.bound_core_cptr_ = CPTR_NULL;
        }
        return *this;
    }

    std::int64_t prepare(std::uint64_t stack_va, std::size_t stack_pages = 4,
                         std::uint32_t ram_cap = CAP_RAM) {
        destroy();
        if (stack_va == 0 || stack_pages == 0 || (stack_va & 0xFFFULL) != 0) {
            return SYS_ERR_INVALID;
        }

        tcb_ = TCBHandle::create(ram_cap);
        if (!tcb_.is_valid()) {
            return SYS_ERR_NO_MEMORY;
        }
        sched_ = SchedNodeHandle::create(ram_cap);
        if (!sched_.is_valid()) {
            destroy();
            return SYS_ERR_NO_MEMORY;
        }

        std::uint32_t stk_slot = sys_frame_alloc(ram_cap, stack_pages);
        if (stk_slot == INVALID_CAP_ID) {
            destroy();
            return SYS_ERR_NO_MEMORY;
        }
        stack_frame_ = FrameHandle::own_root_slot(stk_slot);

        std::uint64_t bytes = static_cast<std::uint64_t>(stack_pages) * 4096ULL;
        int map_rc = sys_vspace_map_with_pagetables(
            CAP_SELF_VSPACE, ram_cap, stk_slot, stack_va, MapFrameFlags::WRITABLE, bytes);
        if (map_rc != 0) {
            destroy();
            return map_rc;
        }
        stack_va_   = stack_va;
        stack_size_ = bytes;

        std::int64_t err = tcb_.set_cspace(CAP_SELF_CSPACE);
        if (err != 0) {
            destroy();
            return err;
        }
        err = tcb_.set_vspace(CAP_SELF_VSPACE);
        if (err != 0) {
            destroy();
            return err;
        }
        err = tcb_.bind_sched_node(sched_.cptr());
        if (err != 0) {
            destroy();
            return err;
        }
        return 0;
    }

    std::int64_t start(const CpuCoreHandle& core, void (*entry)(void*), void* arg = nullptr) {
        if (!tcb_.is_valid() || !sched_.is_valid() || !core.is_valid() ||
            !entry || stack_va_ == 0 || stack_size_ < 32) {
            return SYS_ERR_INVALID;
        }
        if (bound_core_cptr_ != CPTR_NULL) {
            return SYS_ERR_BUSY;
        }

        std::uint64_t stack_top = stack_va_ + stack_size_;
        auto* init_frame = reinterpret_cast<std::uint64_t*>(stack_top - 16);
        init_frame[0] = reinterpret_cast<std::uint64_t>(entry);
        init_frame[1] = reinterpret_cast<std::uint64_t>(arg);

        std::int64_t err = tcb_.set_context(
            reinterpret_cast<std::uint64_t>(&oz_smp_worker_trampoline),
            stack_top - 16);
        if (err != 0) {
            return err;
        }
        err = core.bind_base_sched(sched_.cptr());
        if (err != 0) {
            return err;
        }
        bound_core_cptr_ = core.cptr();
        return 0;
    }

    std::int64_t stop() {
        if (bound_core_cptr_ == CPTR_NULL) {
            return 0;
        }
        std::int64_t err = CpuCoreHandle::borrow(bound_core_cptr_).unbind_base_sched();
        bound_core_cptr_ = CPTR_NULL;
        return err;
    }

    void destroy() noexcept {
        (void)stop();
        if (stack_frame_.is_valid()) {
            (void)CNodeHandle::root().revoke(stack_frame_.cptr());
        }
        tcb_.reset();
        sched_.reset();
        stack_frame_.reset();
        stack_va_   = 0;
        stack_size_ = 0;
    }

    const TCBHandle& tcb() const noexcept { return tcb_; }
    const SchedNodeHandle& sched() const noexcept { return sched_; }
    const FrameHandle& stack_frame() const noexcept { return stack_frame_; }
    std::uint64_t stack_va() const noexcept { return stack_va_; }
    std::uint64_t stack_top() const noexcept { return stack_va_ + stack_size_; }
    bool is_running() const noexcept { return bound_core_cptr_ != CPTR_NULL; }
};

} // namespace oz
