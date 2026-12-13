#pragma once

#include "core/Capability.hpp"
#include "core/CNode.hpp"
#include "core/PageTableObject.hpp"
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
static_assert(TCB_BLOCK_SIZE <= SLAB_SLOT_SIZE_TCB, "TcbBlockLayout must fit inside 1920B ObjectSlab slot class");

namespace detail {

inline TCB* construct_tcb_in_block(void* block_mem, bool slab_backed) {
    if (!block_mem) return nullptr;
    auto* base = reinterpret_cast<std::uint8_t*>(block_mem);
    void* tcb_mem = base;
    void* thread_mem = base + TCB_THREAD_OFFSET;

    Thread* thread = new (thread_mem) Thread(
        Kernel::instance().getScheduler().allocateThreadId()
    );

    auto* tcb = new (tcb_mem) TCB(thread, true, true);
    tcb->setSlabBacked(slab_backed);
    return tcb;
}

} // namespace detail

// ===========================================================================
// ObjectSlab (4KB 1ページ固定長オブジェクトプール)
// ===========================================================================
class ObjectSlab : public KernelObject {
private:
    CdtNode        children_root_{};       // 32B: NODE_FLAG_SLAB_ROOT
    std::uint64_t  alloc_bitmap_{0};       //  8B: 1=in use, 0=free
    std::uintptr_t slots_base_addr_{0};    //  8B: VA of slot 0
    std::uint16_t  slot_size_{SLAB_SLOT_SIZE_SMALL}; //  2B: 256 / 1024 / 1920
    std::uint16_t  capacity_{15};                     //  2B: 15 / 3 / 2
    [[maybe_unused]] std::uint32_t  reserved_{0};           //  4B

public:
    static bool is_valid_slot_size(std::uint64_t sz) {
        return sz == SLAB_SLOT_SIZE_SMALL || sz == SLAB_SLOT_SIZE_LARGE || sz == SLAB_SLOT_SIZE_TCB;
    }

    explicit ObjectSlab(std::uint16_t slot_size)
        : KernelObject(ObjectType::ObjectSlab, true),
          alloc_bitmap_(0),
          slot_size_(slot_size) {
        children_root_.init_internal_node(NODE_FLAG_SLAB_ROOT);
        std::uintptr_t base = reinterpret_cast<std::uintptr_t>(this);
        if (slot_size_ == SLAB_SLOT_SIZE_LARGE) {
            slots_base_addr_ = base + 1024ULL;
            capacity_ = 3;
        } else if (slot_size_ == SLAB_SLOT_SIZE_TCB) {
            slots_base_addr_ = base + 256ULL;
            capacity_ = 2;
        } else {
            slot_size_ = SLAB_SLOT_SIZE_SMALL;
            slots_base_addr_ = base + 256ULL;
            capacity_ = 15;
        }
    }

    ~ObjectSlab() override = default;

    CdtNode* children_root_ptr() { return &children_root_; }
    std::uint64_t alloc_bitmap() const { return alloc_bitmap_; }
    std::uintptr_t slots_base_addr() const { return slots_base_addr_; }
    std::uint16_t slot_size() const { return slot_size_; }
    std::uint16_t capacity() const { return capacity_; }

    std::uint64_t valid_mask() const {
        return (capacity_ >= 64) ? ~0ULL : ((1ULL << capacity_) - 1ULL);
    }

    void* alloc_slot_mem(std::size_t bytes, std::size_t align, std::size_t& out_idx) {
        if (bytes > slot_size_ || align > 256) return nullptr;
        std::uint64_t avail = (~alloc_bitmap_) & valid_mask();
        if (avail == 0) return nullptr;
        out_idx = static_cast<std::size_t>(__builtin_ctzll(avail));
        alloc_bitmap_ |= (1ULL << out_idx);
        return reinterpret_cast<void*>(slots_base_addr_ + out_idx * slot_size_);
    }

    void free_slot(std::size_t idx) {
        if (idx >= capacity_) return;
        alloc_bitmap_ &= ~(1ULL << idx);
        if (ref_count_ == 0 && alloc_bitmap_ == 0) {
            if (children_root_.is_slab_root()) {
                cdt_remove_and_reparent(&children_root_);
            }
            this->~ObjectSlab();
        }
    }

    void destroy() override {
        if (alloc_bitmap_ != 0) {
            // Do not unlink children_root_ or tear down while slab-backed objects remain alive
            return;
        }
        if (children_root_.is_slab_root()) {
            cdt_remove_and_reparent(&children_root_);
        }
        this->~ObjectSlab();
    }

    void reset() {
        add_ref();
        cdt_revoke_children(&children_root_);
        alloc_bitmap_ = 0;
        release();
    }

    int create_object(ObjectType type, Capability* dest_slot, CapRights parent_rights = CapRights::ALL);
};
static_assert(sizeof(ObjectSlab) <= 256, "ObjectSlab header must fit in first 256 bytes");

// ===========================================================================
// RamObject (任意ページ数の物理メモリ領域 & CDT コンテナ)
// ===========================================================================
class RamObject : public KernelObject {
private:
    CdtNode        children_root_{};       // 32B: NODE_FLAG_RAM_ROOT
    std::uintptr_t phys_base_{0};          //  8B: 4KB aligned base physical address
    std::size_t    page_count_{0};         //  8B: total 4KB pages
    std::size_t    watermark_pages_{0};    //  8B: allocated 4KB pages
    std::uintptr_t meta_page_phys_{0};     //  8B: active 4KB metadata page phys addr
    std::uint16_t  meta_offset_{4096};     //  2B: used bytes in current metadata page
    [[maybe_unused]] std::uint16_t  reserved_[3]{0};        //  6B

public:
    RamObject() = default;
    RamObject(std::uintptr_t phys_base, std::size_t page_count)
        : KernelObject(ObjectType::Ram, true),
          phys_base_(phys_base & ~0xFFFULL),
          page_count_(page_count),
          watermark_pages_(0),
          meta_page_phys_(0),
          meta_offset_(4096) {
        children_root_.init_internal_node(NODE_FLAG_RAM_ROOT);
    }

    ~RamObject() override {
        if (children_root_.is_ram_root()) {
            cdt_remove_and_reparent(&children_root_);
        }
    }

    CdtNode* children_root_ptr() { return &children_root_; }
    std::uintptr_t phys_base() const { return phys_base_; }
    std::size_t page_count() const { return page_count_; }
    std::size_t watermark_pages() const { return watermark_pages_; }
    std::size_t remaining_pages() const {
        return (watermark_pages_ < page_count_) ? (page_count_ - watermark_pages_) : 0;
    }

    bool meta_needs_new_page(std::size_t bytes, std::size_t align) const {
        if (align == 0 || (align & (align - 1)) != 0 || bytes > 4096) return true;
        if (meta_page_phys_ == 0 || meta_offset_ >= 4096) return true;
        std::size_t mask = align - 1;
        std::size_t aligned = (static_cast<std::size_t>(meta_offset_) + mask) & ~mask;
        return aligned + bytes > 4096;
    }

    bool can_alloc_pages(std::size_t count, std::size_t align_pages = 1) const {
        if (count == 0 || align_pages == 0 || (align_pages & (align_pages - 1)) != 0) return false;
        std::uintptr_t cur_phys = phys_base_ + watermark_pages_ * 4096ULL;
        std::uintptr_t align_bytes = align_pages * 4096ULL;
        std::uintptr_t aligned_phys = (cur_phys + (align_bytes - 1)) & ~(align_bytes - 1);
        std::size_t pad_pages = (aligned_phys - cur_phys) / 4096ULL;
        if (pad_pages > page_count_ || watermark_pages_ > page_count_ - pad_pages) return false;
        return count <= (page_count_ - watermark_pages_ - pad_pages);
    }

    bool can_alloc_with_meta(std::size_t body_pages, std::size_t body_align_pages,
                             std::size_t meta_bytes, std::size_t meta_align) const {
        if (body_pages == 0 || body_align_pages == 0 || (body_align_pages & (body_align_pages - 1)) != 0) {
            return false;
        }
        std::size_t wm = watermark_pages_;
        if (meta_needs_new_page(meta_bytes, meta_align)) {
            if (wm >= page_count_) return false;
            wm += 1;
        }
        std::uintptr_t cur_phys = phys_base_ + wm * 4096ULL;
        std::uintptr_t align_bytes = body_align_pages * 4096ULL;
        std::uintptr_t aligned_phys = (cur_phys + (align_bytes - 1)) & ~(align_bytes - 1);
        std::size_t pad_pages = (aligned_phys - cur_phys) / 4096ULL;
        if (pad_pages > page_count_ || wm > page_count_ - pad_pages) return false;
        return body_pages <= (page_count_ - wm - pad_pages);
    }

    void* alloc_pages(std::size_t count, std::size_t align_pages, std::uintptr_t& out_phys, bool zero_mem = true) {
        if (!can_alloc_pages(count, align_pages)) return nullptr;
        std::uintptr_t cur_phys = phys_base_ + watermark_pages_ * 4096ULL;
        std::uintptr_t align_bytes = align_pages * 4096ULL;
        std::uintptr_t aligned_phys = (cur_phys + (align_bytes - 1)) & ~(align_bytes - 1);
        std::size_t pad_pages = (aligned_phys - cur_phys) / 4096ULL;
        watermark_pages_ = watermark_pages_ + pad_pages + count;
        out_phys = aligned_phys;
        void* virt = reinterpret_cast<void*>(out_phys + DIRECT_MAP_OFFSET);
        if (zero_mem) {
            __builtin_memset(virt, 0, count * 4096ULL);
        }
        return virt;
    }

    void* alloc_meta(std::size_t bytes, std::size_t align) {
        if (align == 0 || (align & (align - 1)) != 0 || bytes > 4096) return nullptr;
        if (meta_needs_new_page(bytes, align)) {
            std::uintptr_t new_phys = 0;
            if (!alloc_pages(1, 1, new_phys, true)) return nullptr;
            meta_page_phys_ = new_phys;
            meta_offset_ = 0;
        }
        std::size_t mask = align - 1;
        std::size_t aligned = (static_cast<std::size_t>(meta_offset_) + mask) & ~mask;
        meta_offset_ = static_cast<std::uint16_t>(aligned + bytes);
        return reinterpret_cast<void*>(meta_page_phys_ + DIRECT_MAP_OFFSET + aligned);
    }

    // カーネル内部 / ブート用ヘルパ
    PageTableObject* retype_pagetable(std::uint8_t level) {
        if (level < 1 || level > 4) return nullptr;
        if (!can_alloc_with_meta(PageTableObject::BODY_PAGES, 1, sizeof(PageTableObject), alignof(PageTableObject))) {
            return nullptr;
        }
        void* meta = alloc_meta(sizeof(PageTableObject), alignof(PageTableObject));
        if (!meta) return nullptr;
        std::uintptr_t body_phys = 0;
        if (!alloc_pages(PageTableObject::BODY_PAGES, 1, body_phys, true)) return nullptr;
        return new (meta) PageTableObject(body_phys, level, true);
    }

    CNode* retype_cnode(std::uint8_t size_bits) {
        if (size_bits == 0 || size_bits > MAX_CNODE_SIZE_BITS) return nullptr;
        std::size_t slot_count = 1ULL << size_bits;
        if (slot_count > (SIZE_MAX / sizeof(Capability))) return nullptr;
        std::size_t slots_bytes = slot_count * sizeof(Capability);
        std::size_t body_pages = (slots_bytes + 4095) / 4096;
        if (!can_alloc_with_meta(body_pages, 1, sizeof(CNode), alignof(CNode))) return nullptr;
        void* meta = alloc_meta(sizeof(CNode), alignof(CNode));
        if (!meta) return nullptr;
        std::uintptr_t slots_phys = 0;
        void* slots_mem = alloc_pages(body_pages, 1, slots_phys, true);
        if (!slots_mem) return nullptr;
        return new (meta) CNode(size_bits, reinterpret_cast<Capability*>(slots_mem));
    }

    ObjectSlab* retype_slab(std::uint16_t slot_size) {
        if (!ObjectSlab::is_valid_slot_size(slot_size)) return nullptr;
        std::uintptr_t phys = 0;
        void* mem = alloc_pages(1, 1, phys, true);
        if (!mem) return nullptr;
        return new (mem) ObjectSlab(slot_size);
    }

    TCB* retype_boot_tcb() {
        // ブート専用の初期スレッド向け (Init)。ユーザー生成 TCB は ObjectSlab を使う。
        std::uintptr_t phys = 0;
        void* mem = alloc_pages(1, 1, phys, true);
        return detail::construct_tcb_in_block(mem, false);
    }

    Baton* retype_boot_baton() {
        std::uintptr_t phys = 0;
        void* mem = alloc_pages(1, 1, phys, true);
        if (!mem) return nullptr;
        return new (mem) Baton(true);
    }

    RamObject* slice(std::size_t req_pages, Capability* dest_slot,
                     CapRights rights = CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL)) {
        if (!dest_slot || !dest_slot->is_null()) return nullptr;
        std::size_t actual_pages = req_pages;
        if (req_pages == 0) {
            std::size_t need = meta_needs_new_page(sizeof(RamObject), alignof(RamObject)) ? 2 : 1;
            if (remaining_pages() < need) return nullptr;
            void* meta = alloc_meta(sizeof(RamObject), alignof(RamObject));
            if (!meta) return nullptr;
            actual_pages = remaining_pages();
            if (actual_pages == 0) return nullptr;
            std::uintptr_t child_phys = 0;
            if (!alloc_pages(actual_pages, 1, child_phys, false)) return nullptr;
            auto* child = new (meta) RamObject(child_phys, actual_pages);
            init_ram_slot(dest_slot, child, rights);
            cdt_insert_child(&children_root_, child->children_root_ptr());
            cdt_insert_child(&children_root_, dest_slot);
            return child;
        }
        if (!can_alloc_with_meta(req_pages, 1, sizeof(RamObject), alignof(RamObject))) return nullptr;
        void* meta = alloc_meta(sizeof(RamObject), alignof(RamObject));
        if (!meta) return nullptr;
        std::uintptr_t child_phys = 0;
        if (!alloc_pages(req_pages, 1, child_phys, false)) return nullptr;
        auto* child = new (meta) RamObject(child_phys, req_pages);
        init_ram_slot(dest_slot, child, rights);
        cdt_insert_child(&children_root_, child->children_root_ptr());
        cdt_insert_child(&children_root_, dest_slot);
        return child;
    }

    void reset() {
        add_ref();
        cdt_revoke_children(&children_root_);
        watermark_pages_ = 0;
        meta_page_phys_  = 0;
        meta_offset_     = 4096;
        release();
    }
};

} // namespace oz
