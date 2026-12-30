#pragma once

#include "core/cap/Capability.hpp"
#include "core/cap/CNode.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "hardware/IOMMU.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Thread.hpp"
#include "core/Kernel.hpp"
#include "memory/Address.hpp"
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <new>

#ifndef SIZE_MAX
#define SIZE_MAX (~static_cast<std::size_t>(0))
#endif

namespace oz {

// ===========================================================================
// RamObject (両端バンプ物理メモリ領域 & CDT コンテナ)
// ===========================================================================
class RamObject : public ObjectHeader {
private:
    CdtRoot                    children_root_{};     // 16B: 配下 Frame / RamMember の CDT ルート
    PhysFrame                  phys_base_{};         //  8B: 4 KiB アライン済み開始物理ページフレーム
    std::size_t                total_bytes_{0};      //  8B: 総サイズ（4 KiB 倍数）
    static constexpr std::uint8_t kResetFlagActive        = 1u << 0;
    static constexpr std::uint8_t kResetFlagParentRevoked = 1u << 1;

    std::atomic<std::uint32_t> live_child_count_{0}; //  4B: 配下生存オブジェクト数（Reset 回収待機用）
    std::uint8_t               slice_depth_{0};      //  1B: Rank 2 sub_rank (親 -> 子)
    std::uint8_t               reset_flags_ OZ_GUARDED_BY(state_lock_){0}; //  1B: reset() 実行中/親revoke済みフラグ
    mutable Spinlock<LockClass::Ram> state_lock_{"ram_state", 0};
    std::size_t                front_offset_ OZ_GUARDED_BY(state_lock_){0};  //  8B: 先頭側使用済みバイト数
    std::size_t                tail_offset_  OZ_GUARDED_BY(state_lock_){0};  //  8B: 末尾側境界（初期値 = total_bytes_）

    void reserve_child_slot_locked() noexcept OZ_REQUIRES(state_lock_) {
        std::uint32_t prev = live_child_count_.fetch_add(1, std::impl::memory_order::acq_rel);
        if (prev == 0xFFFFFFFFu) {
            kernel_panic("RamObject: live_child_count overflow");
        }
    }

    template <typename U>
        requires std::is_base_of_v<ObjectHeader, U>
    RefPtr<U> attach_child_object(RefPtr<U> obj) noexcept {
        if (!obj) {
            release_reserved_child_slot();
            return {};
        }
        this->add_ref();
        obj->set_owner_ram(this);
        obj->init_ram_member_link();
        {
            SpinlockGuard g_cdt(children_root_.cdt_lock(), "ram_children_cdt");
            detail::cdt_insert_child(children_root_.cdt_header(), obj->ram_member_link());
        }
        return obj;
    }

    [[nodiscard]] void* alloc_front_for_child(std::size_t bytes, std::size_t align) {
        if (bytes == 0 || align == 0 || (align & (align - 1)) != 0 || align > 4096) return nullptr;
        void* virt = nullptr;
        {
            SpinlockGuard g(state_lock_);
            if (reset_flags_ != 0) return nullptr;
            std::size_t aligned = 0;
            if (!align_up_checked(front_offset_, align, aligned)) return nullptr;
            if (aligned < front_offset_ || aligned > tail_offset_ || bytes > tail_offset_ - aligned) {
                return nullptr;
            }
            front_offset_ = aligned + bytes;
            reserve_child_slot_locked();
            virt = phys_to_virt(phys_base_.addr().add(aligned));
        }
        __builtin_memset(virt, 0, bytes);
        return virt;
    }

    static constexpr bool align_up_checked(std::size_t val, std::size_t align, std::size_t& out) {
        if (align == 0 || (align & (align - 1)) != 0) return false;
        std::size_t mask = align - 1;
        if (val > SIZE_MAX - mask) return false;
        out = (val + mask) & ~mask;
        return true;
    }

    template <typename PtObj>
    RefPtr<PtObj> retype_pt_object(std::uint8_t level, std::uint8_t max_level) {
        if (level < 1 || level > max_level) return {};
        void* hdr_virt = nullptr;
        void* body_virt = nullptr;
        PhysFrame body_phys{};
        std::size_t body_bytes = PtObj::HW_PAGES * 4096ULL;
        {
            SpinlockGuard g(state_lock_);
            if (reset_flags_ != 0) return {};
            std::size_t hdr_off = 0;
            if (!align_up_checked(front_offset_, alignof(PtObj), hdr_off)) return {};
            if (hdr_off > tail_offset_ || sizeof(PtObj) > tail_offset_ - hdr_off) return {};

            std::size_t new_front = hdr_off + sizeof(PtObj);
            std::size_t max_pages = (tail_offset_ - new_front) / 4096ULL;
            if (PtObj::HW_PAGES > max_pages) return {};

            front_offset_ = new_front;
            tail_offset_ -= body_bytes;
            reserve_child_slot_locked();

            body_phys = phys_base_.next(tail_offset_ / PAGE_SIZE);
            hdr_virt = phys_to_virt(phys_base_.addr().add(hdr_off));
            body_virt = phys_to_virt(body_phys);
        }
        __builtin_memset(hdr_virt, 0, sizeof(PtObj));
        __builtin_memset(body_virt, 0, body_bytes);
        return attach_child_object(make_ref_at<PtObj>(hdr_virt, body_phys, level));
    }

public:
    RamObject()
        : ObjectHeader(KernelObjectKind::RamObject) {}
    RamObject(PhysFrame phys_base, std::size_t page_count, std::uint8_t slice_depth = 0)
        : ObjectHeader(KernelObjectKind::RamObject),
          phys_base_(phys_base),
          total_bytes_((page_count <= SIZE_MAX / PAGE_SIZE) ? (page_count * PAGE_SIZE) : 0),
          slice_depth_(slice_depth),
          state_lock_("ram_state", slice_depth),
          front_offset_(0),
          tail_offset_(total_bytes_) {
        if (page_count > SIZE_MAX / PAGE_SIZE) {
            kernel_panic("RamObject: page_count overflow");
        }
        if (!is_direct_mappable_span(phys_base_.addr(), total_bytes_)) {
            kernel_panic("RamObject: physical span exceeds direct map");
        }
    }

    RamObject(const RamObject&) = delete;
    RamObject& operator=(const RamObject&) = delete;
    RamObject(RamObject&&) = delete;
    RamObject& operator=(RamObject&&) = delete;
    ~RamObject() = default;

    Spinlock<LockClass::Ram>& state_lock() const noexcept OZ_RETURN_CAPABILITY(state_lock_) {
        return state_lock_;
    }
    std::uint8_t slice_depth() const noexcept { return slice_depth_; }
    bool is_resetting_locked() const noexcept OZ_REQUIRES(state_lock_) {
        return reset_flags_ != 0;
    }
    bool is_resetting() const noexcept {
        SpinlockGuard g(state_lock_);
        return reset_flags_ != 0;
    }

    CdtRoot* children_root_ptr() { return &children_root_; }
    const CdtRoot* children_root_ptr() const { return &children_root_; }
    ByteSpinlockRef<LockClass::CdtRoot> children_cdt_lock() noexcept { return children_root_.cdt_lock(); }
    PhysFrame phys_base() const noexcept { return phys_base_; }
    std::size_t total_bytes() const { return total_bytes_; }
    std::size_t page_count() const { return total_bytes_ / 4096ULL; }
    std::size_t front_offset() const {
        SpinlockGuard g(state_lock_);
        return front_offset_;
    }
    std::size_t tail_offset() const {
        SpinlockGuard g(state_lock_);
        return tail_offset_;
    }
    std::uint32_t live_child_count() const noexcept {
        return live_child_count_.load(std::impl::memory_order::acquire);
    }
    void on_child_destroyed() noexcept {
        std::uint32_t prev = live_child_count_.fetch_sub(1, std::impl::memory_order::release);
        if (prev == 0) {
            kernel_panic("RamObject: live_child_count underflow");
        }
    }
    void release_reserved_child_slot() noexcept {
        on_child_destroyed();
    }

    std::size_t remaining_bytes() const {
        SpinlockGuard g(state_lock_);
        return (tail_offset_ > front_offset_) ? (tail_offset_ - front_offset_) : 0;
    }

    std::size_t remaining_pages() const {
        SpinlockGuard g(state_lock_);
        return (tail_offset_ > front_offset_) ? ((tail_offset_ - front_offset_) / 4096ULL) : 0;
    }

    [[nodiscard]] void* alloc_front(std::size_t bytes, std::size_t align, bool zero_mem = true) {
        if (bytes == 0 || align == 0 || (align & (align - 1)) != 0 || align > 4096) return nullptr;
        void* virt = nullptr;
        {
            SpinlockGuard g(state_lock_);
            if (reset_flags_ != 0) return nullptr;
            std::size_t aligned = 0;
            if (!align_up_checked(front_offset_, align, aligned)) return nullptr;
            if (aligned < front_offset_ || aligned > tail_offset_ || bytes > tail_offset_ - aligned) {
                return nullptr;
            }
            front_offset_ = aligned + bytes;
            virt = phys_to_virt(phys_base_.addr().add(aligned));
        }
        if (zero_mem) {
            __builtin_memset(virt, 0, bytes);
        }
        return virt;
    }

    [[nodiscard]] void* alloc_back_pages(std::size_t pages, PhysFrame& out_phys, bool zero_mem = true) {
        if (pages == 0) return nullptr;
        void* virt = nullptr;
        std::size_t req_bytes = 0;
        {
            SpinlockGuard g(state_lock_);
            if (reset_flags_ != 0) return nullptr;
            std::size_t rem_pages = (tail_offset_ > front_offset_) ? ((tail_offset_ - front_offset_) / 4096ULL) : 0;
            if (pages > rem_pages) return nullptr;
            req_bytes = pages * PAGE_SIZE;
            tail_offset_ -= req_bytes;
            out_phys = phys_base_.next(tail_offset_ / PAGE_SIZE);
            virt = phys_to_virt(out_phys);
        }
        if (zero_mem) {
            __builtin_memset(virt, 0, req_bytes);
        }
        return virt;
    }

    [[nodiscard]] void* alloc_back_pages_reserved(std::size_t pages, PhysFrame& out_phys, bool zero_mem = true) {
        if (pages == 0) return nullptr;
        void* virt = nullptr;
        std::size_t req_bytes = 0;
        {
            SpinlockGuard g(state_lock_);
            if (reset_flags_ != 0) return nullptr;
            std::size_t rem_pages = (tail_offset_ > front_offset_) ? ((tail_offset_ - front_offset_) / 4096ULL) : 0;
            if (pages > rem_pages) return nullptr;
            req_bytes = pages * PAGE_SIZE;
            tail_offset_ -= req_bytes;
            reserve_child_slot_locked();
            out_phys = phys_base_.next(tail_offset_ / PAGE_SIZE);
            virt = phys_to_virt(out_phys);
        }
        if (zero_mem) {
            __builtin_memset(virt, 0, req_bytes);
        }
        return virt;
    }

    [[nodiscard]] RefPtr<PageTableObject> retype_pagetable(std::uint8_t level) {
        return retype_pt_object<PageTableObject>(level, 4);
    }

    [[nodiscard]] RefPtr<IOPageTableObject> retype_io_pagetable(std::uint8_t level) {
        return retype_pt_object<IOPageTableObject>(level, iommu::pt_levels());
    }

    [[nodiscard]] RefPtr<CNode> retype_cnode(std::uint8_t size_bits) {
        if (size_bits == 0 || size_bits > MAX_CNODE_SIZE_BITS) return {};
        std::size_t slot_count = 1ULL << size_bits;
        if (slot_count > (SIZE_MAX / sizeof(CapSlot))) return {};
        std::size_t slots_bytes = slot_count * sizeof(CapSlot);
        void* hdr_virt = nullptr;
        void* arr_virt = nullptr;
        {
            SpinlockGuard g(state_lock_);
            if (reset_flags_ != 0) return {};
            std::size_t hdr_off = 0;
            if (!align_up_checked(front_offset_, alignof(CNode), hdr_off)) return {};
            if (hdr_off > tail_offset_ || sizeof(CNode) > tail_offset_ - hdr_off) return {};

            std::size_t arr_off = 0;
            if (!align_up_checked(hdr_off + sizeof(CNode), alignof(CapSlot), arr_off)) return {};
            if (arr_off > tail_offset_ || slots_bytes > tail_offset_ - arr_off) return {};

            front_offset_ = arr_off + slots_bytes;
            reserve_child_slot_locked();

            hdr_virt = phys_to_virt(phys_base_.addr().add(hdr_off));
            arr_virt = phys_to_virt(phys_base_.addr().add(arr_off));
        }
        __builtin_memset(hdr_virt, 0, sizeof(CNode));
        __builtin_memset(arr_virt, 0, slots_bytes);
        return attach_child_object(make_ref_at<CNode>(hdr_virt, size_bits, reinterpret_cast<CapSlot*>(arr_virt)));
    }

    [[nodiscard]] RefPtr<Endpoint> retype_endpoint() {
        void* mem = alloc_front_for_child(sizeof(Endpoint), alignof(Endpoint));
        if (!mem) return {};
        return attach_child_object(make_ref_at<Endpoint>(mem));
    }

    [[nodiscard]] RefPtr<Notification> retype_notification() {
        void* mem = alloc_front_for_child(sizeof(Notification), alignof(Notification));
        if (!mem) return {};
        return attach_child_object(make_ref_at<Notification>(mem));
    }

    [[nodiscard]] RefPtr<SchedNode> retype_sched_node() {
        void* mem = alloc_front_for_child(sizeof(SchedNode), alignof(SchedNode));
        if (!mem) return {};
        return attach_child_object(make_ref_at<SchedNode>(mem));
    }

    [[nodiscard]] RefPtr<Thread> retype_tcb() {
        void* mem = alloc_front_for_child(sizeof(Thread), alignof(Thread));
        if (!mem) return {};
        return attach_child_object(make_ref_at<Thread>(mem, Kernel::instance().getScheduler().allocateThreadId()));
    }

    [[nodiscard]] RefPtr<RamObject> slice(std::size_t req_pages) {
        if (slice_depth_ == 0xFF) return {};
        void* hdr_virt = nullptr;
        PhysFrame child_phys{};
        std::size_t actual_pages = 0;
        {
            SpinlockGuard g(state_lock_);
            if (reset_flags_ != 0) return {};
            std::size_t hdr_off = 0;
            if (!align_up_checked(front_offset_, alignof(RamObject), hdr_off)) return {};
            if (hdr_off > tail_offset_ || sizeof(RamObject) > tail_offset_ - hdr_off) return {};

            std::size_t new_front = hdr_off + sizeof(RamObject);
            std::size_t max_pages = (tail_offset_ - new_front) / 4096ULL;
            actual_pages = (req_pages == 0) ? max_pages : req_pages;
            if (actual_pages == 0 || actual_pages > max_pages) return {};

            front_offset_ = new_front;
            tail_offset_ -= actual_pages * 4096ULL;
            reserve_child_slot_locked();

            child_phys = phys_base_.next(tail_offset_ / PAGE_SIZE);
            hdr_virt = phys_to_virt(phys_base_.addr().add(hdr_off));
        }
        __builtin_memset(hdr_virt, 0, sizeof(RamObject));
        RefPtr<RamObject> child = make_ref_at<RamObject>(hdr_virt, child_phys, actual_pages, static_cast<std::uint8_t>(slice_depth_ + 1));
        return attach_child_object(std::move(child));
    }

    void mark_resetting_on_parent_revoke() noexcept {
        SpinlockGuard g(state_lock_);
        reset_flags_ |= kResetFlagParentRevoked;
    }
    [[nodiscard]] bool try_begin_reset() noexcept {
        SpinlockGuard g(state_lock_);
        if (reset_flags_ != 0) return false;
        reset_flags_ |= kResetFlagActive;
        return true;
    }

    int reset() {
        if (is_in_destruction_drain()) {
            kernel_panic("RamObject::reset called during drain");
        }
        ASSERT_NO_LOCKS_HELD();
        auto self_pin = ref_from_this(this);
        if (!try_begin_reset()) {
            return SYS_ERR_BUSY;
        }
        while (true) {
            children_root_.revoke_children();
            ASSERT_NO_LOCKS_HELD();
            bool children_empty = false;
            {
                SpinlockGuard g_cdt(children_root_.cdt_lock(), "ram_reset_check_empty");
                children_empty = (children_root_.first_child() == nullptr);
            }
            if (children_empty &&
                live_child_count_.load(std::impl::memory_order::acquire) == 0 &&
                inflight_frame_shootdown_count() == 0) {
                break;
            }
            poll_remote_ipis();
            __asm__ volatile("pause");
        }
        {
            SpinlockGuard g(state_lock_);
            front_offset_ = 0;
            tail_offset_  = total_bytes_;
            reset_flags_ &= static_cast<std::uint8_t>(~kResetFlagActive);
        }
        ASSERT_NO_LOCKS_HELD();
        return 0;
    }
};
#ifndef OZ_LOCKDEP
static_assert(sizeof(RamObject) == 120, "RamObject must be exactly 120 bytes without OZ_LOCKDEP");
#else
static_assert(sizeof(RamObject) == 136, "RamObject must be exactly 136 bytes with OZ_LOCKDEP");
#endif
static_assert(alignof(RamObject) >= 8, "RamObject must be at least 8-byte aligned");
static_assert(!__is_polymorphic(RamObject), "RamObject must be non-polymorphic");

} // namespace oz
