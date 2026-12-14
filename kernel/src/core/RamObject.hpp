#pragma once

#include "core/Capability.hpp"
#include "core/CNode.hpp"
#include "core/PageTableObject.hpp"
#include "core/IOPageTableObject.hpp"
#include "hardware/IOMMU.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/Baton.hpp"
#include "core/Thread.hpp"
#include "core/TCB.hpp"
#include "core/Kernel.hpp"
#include "memory/Address.hpp"
#include <cstdint>
#include <cstddef>
#include <new>

#ifndef SIZE_MAX
#define SIZE_MAX (~static_cast<std::size_t>(0))
#endif

namespace oz {

// Standard-layout TCB + Thread memory block (no per-thread kernel stack).
// Keeping tcb_storage at offset 0 guarantees block base == TCB*.
struct TcbBlockLayout {
    alignas(TCB)    std::uint8_t tcb_storage[sizeof(TCB)];
    alignas(Thread) std::uint8_t thread_storage[sizeof(Thread)];
};

inline constexpr std::size_t TCB_BLOCK_SIZE    = sizeof(TcbBlockLayout);
inline constexpr std::size_t TCB_BLOCK_ALIGN   = alignof(TcbBlockLayout);
inline constexpr std::size_t TCB_THREAD_OFFSET = __builtin_offsetof(TcbBlockLayout, thread_storage);

static_assert(__is_standard_layout(TcbBlockLayout));
static_assert(__builtin_offsetof(TcbBlockLayout, tcb_storage) == 0);
static_assert((TCB_BLOCK_ALIGN % alignof(TrapFrame)) == 0);
static_assert((TCB_THREAD_OFFSET % alignof(Thread)) == 0);
static_assert(TCB_BLOCK_ALIGN <= 4096, "TcbBlockLayout alignment must not exceed 4 KiB");

namespace detail {

inline TCB* construct_tcb_in_block(void* block_mem) {
    if (!block_mem) return nullptr;
    auto* base = reinterpret_cast<std::uint8_t*>(block_mem);
    void* tcb_mem = base;
    void* thread_mem = base + TCB_THREAD_OFFSET;

    Thread* thread = new (thread_mem) Thread(
        Kernel::instance().getScheduler().allocateThreadId()
    );

    return new (tcb_mem) TCB(thread);
}

} // namespace detail

// ===========================================================================
// RamObject (両端バンプ物理メモリ領域 & CDT コンテナ)
// ===========================================================================
class RamObject : public ObjectHeader {
private:
    CdtNode        children_root_{};  // 32B: CapType::RamRoot
    std::uintptr_t phys_base_{0};     //  8B: 4 KiB アライン済み開始物理アドレス
    std::size_t    total_bytes_{0};   //  8B: 総サイズ（4 KiB 倍数）
    std::size_t    front_offset_{0};  //  8B: 先頭側使用済みバイト数
    std::size_t    tail_offset_{0};   //  8B: 末尾側境界（初期値 = total_bytes_、4 KiB 倍数）

    static constexpr bool align_up_checked(std::size_t val, std::size_t align, std::size_t& out) {
        if (align == 0 || (align & (align - 1)) != 0) return false;
        std::size_t mask = align - 1;
        if (val > SIZE_MAX - mask) return false;
        out = (val + mask) & ~mask;
        return true;
    }

public:
    RamObject() : ObjectHeader(KernelObjectKind::RamObject) {
        children_root_.init_internal_node(CapType::RamRoot);
    }
    RamObject(std::uintptr_t phys_base, std::size_t page_count)
        : ObjectHeader(KernelObjectKind::RamObject),
          phys_base_(phys_base),
          total_bytes_(page_count * 4096ULL),
          front_offset_(0),
          tail_offset_(total_bytes_) {
        if ((phys_base & 0xFFFULL) != 0 || page_count > SIZE_MAX / 4096ULL) {
            kernel_panic("RamObject: invalid phys_base alignment or page_count overflow");
        }
        constexpr std::size_t MAX_SPAN = DIRECT_MAP_END - DIRECT_MAP_OFFSET;
        if (total_bytes_ > MAX_SPAN || phys_base_ > MAX_SPAN - total_bytes_) {
            kernel_panic("RamObject: physical span exceeds direct map");
        }
        children_root_.init_internal_node(CapType::RamRoot);
    }

    ~RamObject() {
        if (children_root_.is_ram_root()) {
            cdt_remove_and_reparent(&children_root_);
        }
    }

    void release() {
        if (release_ref()) {
            release_dead_object(this);
        }
    }

    CdtNode* children_root_ptr() { return &children_root_; }
    std::uintptr_t phys_base() const { return phys_base_; }
    std::size_t total_bytes() const { return total_bytes_; }
    std::size_t page_count() const { return total_bytes_ / 4096ULL; }
    std::size_t front_offset() const { return front_offset_; }
    std::size_t tail_offset() const { return tail_offset_; }

    std::size_t remaining_bytes() const {
        return (tail_offset_ > front_offset_) ? (tail_offset_ - front_offset_) : 0;
    }

    std::size_t remaining_pages() const {
        return (tail_offset_ > front_offset_) ? ((tail_offset_ - front_offset_) / 4096ULL) : 0;
    }

    void* alloc_front(std::size_t bytes, std::size_t align, bool zero_mem = true) {
        if (bytes == 0 || align == 0 || (align & (align - 1)) != 0 || align > 4096) return nullptr;
        std::size_t aligned = 0;
        if (!align_up_checked(front_offset_, align, aligned)) return nullptr;
        if (aligned < front_offset_ || aligned > tail_offset_ || bytes > tail_offset_ - aligned) {
            return nullptr;
        }
        front_offset_ = aligned + bytes;
        void* virt = reinterpret_cast<void*>(phys_base_ + DIRECT_MAP_OFFSET + aligned);
        if (zero_mem) {
            __builtin_memset(virt, 0, bytes);
        }
        return virt;
    }

    void* alloc_back_pages(std::size_t pages, std::uintptr_t& out_phys, bool zero_mem = true) {
        if (pages == 0 || pages > remaining_pages()) return nullptr;
        std::size_t req_bytes = pages * 4096ULL;
        tail_offset_ -= req_bytes;
        out_phys = phys_base_ + tail_offset_;
        void* virt = reinterpret_cast<void*>(out_phys + DIRECT_MAP_OFFSET);
        if (zero_mem) {
            __builtin_memset(virt, 0, req_bytes);
        }
        return virt;
    }

    PageTableObject* retype_pagetable(std::uint8_t level) {
        if (level < 1 || level > 4) return nullptr;
        std::size_t hdr_off = 0;
        if (!align_up_checked(front_offset_, alignof(PageTableObject), hdr_off)) return nullptr;
        if (hdr_off > tail_offset_ || sizeof(PageTableObject) > tail_offset_ - hdr_off) return nullptr;

        std::size_t new_front = hdr_off + sizeof(PageTableObject);
        std::size_t max_pages = (tail_offset_ - new_front) / 4096ULL;
        if (PageTableObject::BODY_PAGES > max_pages) return nullptr;

        front_offset_ = new_front;
        std::size_t body_bytes = PageTableObject::BODY_PAGES * 4096ULL;
        tail_offset_ -= body_bytes;

        std::uintptr_t body_phys = phys_base_ + tail_offset_;
        void* hdr_virt = reinterpret_cast<void*>(phys_base_ + DIRECT_MAP_OFFSET + hdr_off);
        void* body_virt = reinterpret_cast<void*>(body_phys + DIRECT_MAP_OFFSET);
        __builtin_memset(hdr_virt, 0, sizeof(PageTableObject));
        __builtin_memset(body_virt, 0, body_bytes);
        return new (hdr_virt) PageTableObject(body_phys, level);
    }

    IOPageTableObject* retype_io_pagetable(std::uint8_t level) {
        if (level < 1 || level > iommu::pt_levels()) return nullptr;
        std::size_t hdr_off = 0;
        if (!align_up_checked(front_offset_, alignof(IOPageTableObject), hdr_off)) return nullptr;
        if (hdr_off > tail_offset_ || sizeof(IOPageTableObject) > tail_offset_ - hdr_off) return nullptr;

        std::size_t new_front = hdr_off + sizeof(IOPageTableObject);
        std::size_t max_pages = (tail_offset_ - new_front) / 4096ULL;
        if (IOPageTableObject::BODY_PAGES > max_pages) return nullptr;

        front_offset_ = new_front;
        std::size_t body_bytes = IOPageTableObject::BODY_PAGES * 4096ULL;
        tail_offset_ -= body_bytes;

        std::uintptr_t body_phys = phys_base_ + tail_offset_;
        void* hdr_virt = reinterpret_cast<void*>(phys_base_ + DIRECT_MAP_OFFSET + hdr_off);
        void* body_virt = reinterpret_cast<void*>(body_phys + DIRECT_MAP_OFFSET);
        __builtin_memset(hdr_virt, 0, sizeof(IOPageTableObject));
        __builtin_memset(body_virt, 0, body_bytes);
        return new (hdr_virt) IOPageTableObject(body_phys, level);
    }

    CNode* retype_cnode(std::uint8_t size_bits) {
        if (size_bits == 0 || size_bits > MAX_CNODE_SIZE_BITS) return nullptr;
        std::size_t slot_count = 1ULL << size_bits;
        if (slot_count > (SIZE_MAX / sizeof(Capability))) return nullptr;
        std::size_t slots_bytes = slot_count * sizeof(Capability);

        std::size_t hdr_off = 0;
        if (!align_up_checked(front_offset_, alignof(CNode), hdr_off)) return nullptr;
        if (hdr_off > tail_offset_ || sizeof(CNode) > tail_offset_ - hdr_off) return nullptr;

        std::size_t arr_off = 0;
        if (!align_up_checked(hdr_off + sizeof(CNode), alignof(Capability), arr_off)) return nullptr;
        if (arr_off > tail_offset_ || slots_bytes > tail_offset_ - arr_off) return nullptr;

        front_offset_ = arr_off + slots_bytes;

        void* hdr_virt = reinterpret_cast<void*>(phys_base_ + DIRECT_MAP_OFFSET + hdr_off);
        void* arr_virt = reinterpret_cast<void*>(phys_base_ + DIRECT_MAP_OFFSET + arr_off);
        __builtin_memset(hdr_virt, 0, sizeof(CNode));
        __builtin_memset(arr_virt, 0, slots_bytes);
        return new (hdr_virt) CNode(size_bits, reinterpret_cast<Capability*>(arr_virt));
    }

    Endpoint* retype_endpoint() {
        void* mem = alloc_front(sizeof(Endpoint), alignof(Endpoint), true);
        if (!mem) return nullptr;
        return new (mem) Endpoint();
    }

    Notification* retype_notification() {
        void* mem = alloc_front(sizeof(Notification), alignof(Notification), true);
        if (!mem) return nullptr;
        return new (mem) Notification();
    }

    Baton* retype_baton() {
        void* mem = alloc_front(sizeof(Baton), alignof(Baton), true);
        if (!mem) return nullptr;
        return new (mem) Baton();
    }

    TCB* retype_tcb() {
        void* mem = alloc_front(TCB_BLOCK_SIZE, TCB_BLOCK_ALIGN, true);
        if (!mem) return nullptr;
        return detail::construct_tcb_in_block(mem);
    }

    RamObject* slice(std::size_t req_pages, Capability* dest_slot,
                     CapRights rights = CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL)) {
        if (!dest_slot || !dest_slot->is_null()) return nullptr;

        std::size_t hdr_off = 0;
        if (!align_up_checked(front_offset_, alignof(RamObject), hdr_off)) return nullptr;
        if (hdr_off > tail_offset_ || sizeof(RamObject) > tail_offset_ - hdr_off) return nullptr;

        std::size_t new_front = hdr_off + sizeof(RamObject);
        std::size_t max_pages = (tail_offset_ - new_front) / 4096ULL;
        std::size_t actual_pages = (req_pages == 0) ? max_pages : req_pages;
        if (actual_pages == 0 || actual_pages > max_pages) return nullptr;

        front_offset_ = new_front;
        tail_offset_ -= actual_pages * 4096ULL;

        std::uintptr_t child_phys = phys_base_ + tail_offset_;
        void* hdr_virt = reinterpret_cast<void*>(phys_base_ + DIRECT_MAP_OFFSET + hdr_off);
        __builtin_memset(hdr_virt, 0, sizeof(RamObject));
        auto* child = new (hdr_virt) RamObject(child_phys, actual_pages);
        init_ram_slot(dest_slot, child, rights);
        cdt_insert_child(&children_root_, child->children_root_ptr());
        cdt_insert_child(&children_root_, dest_slot);
        return child;
    }

    void reset() {
        if (is_in_destruction_drain()) {
            kernel_panic("RamObject::reset called during drain");
        }
        add_ref();
        cdt_revoke_children(&children_root_);
        front_offset_ = 0;
        tail_offset_  = total_bytes_;
        release();
    }
};
static_assert(sizeof(RamObject) == 80, "RamObject must be exactly 80 bytes");
static_assert(alignof(RamObject) >= 8, "RamObject must be at least 8-byte aligned");
static_assert(!__is_polymorphic(RamObject), "RamObject must be non-polymorphic");

} // namespace oz
