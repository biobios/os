#include "vspace.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/vspace.hpp>
#include <oz/rt/root_cspace.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::vmm {
namespace {

constexpr std::uint64_t VSPACE_GEN_MASK = (std::uint64_t{1} << 48) - 1ULL;

[[nodiscard]] constexpr std::uint64_t make_vspace_id(std::uint64_t gen,
                                                     std::uint16_t idx) noexcept {
    return ((gen & VSPACE_GEN_MASK) << 16) | static_cast<std::uint64_t>(idx);
}

} // namespace

std::uint64_t VSpaceTable::next_gen() noexcept {
    const std::uint64_t gen = next_gen_;
    next_gen_ = (next_gen_ + 1ULL) & VSPACE_GEN_MASK;
    if (next_gen_ == 0) {
        next_gen_ = 1;
    }
    return gen;
}

std::uint16_t VSpaceTable::find_free_vspace_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_VSPACES; ++i) {
        if (vspaces_[i].active == 0) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_VSPACE_IDX;
}

std::uint16_t VSpaceTable::find_free_pt_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_PT_NODES; ++i) {
        if (pts_[i].active == 0) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_PT_IDX;
}

std::uint16_t VSpaceTable::find_pt(std::uint16_t vspace_idx,
                                   std::uint8_t level,
                                   std::uint64_t va_prefix) const noexcept {
    for (std::uint16_t cur = vspaces_[vspace_idx].pt_head;
         cur != INVALID_PT_IDX;
         cur = pts_[cur].next_in_vspace) {
        const PtNode& node = pts_[cur];
        if (node.level == level && node.va_prefix == va_prefix) {
            return cur;
        }
    }
    return INVALID_PT_IDX;
}

void VSpaceTable::link_pt(std::uint16_t vspace_idx, std::uint16_t pt_idx) noexcept {
    VSpaceObject& vs = vspaces_[vspace_idx];
    PtNode& node = pts_[pt_idx];
    node.vspace_idx = vspace_idx;
    node.prev_in_vspace = INVALID_PT_IDX;
    node.next_in_vspace = vs.pt_head;
    if (vs.pt_head != INVALID_PT_IDX) {
        pts_[vs.pt_head].prev_in_vspace = pt_idx;
    }
    vs.pt_head = pt_idx;
    ++vs.pt_count;
    ++active_pt_count_;
}

void VSpaceTable::unlink_pt(std::uint16_t vspace_idx, std::uint16_t pt_idx) noexcept {
    VSpaceObject& vs = vspaces_[vspace_idx];
    PtNode& node = pts_[pt_idx];
    const std::uint16_t prev = node.prev_in_vspace;
    const std::uint16_t next = node.next_in_vspace;
    if (prev != INVALID_PT_IDX) {
        pts_[prev].next_in_vspace = next;
    } else if (vs.pt_head == pt_idx) {
        vs.pt_head = next;
    }
    if (next != INVALID_PT_IDX) {
        pts_[next].prev_in_vspace = prev;
    }
    node.prev_in_vspace = INVALID_PT_IDX;
    node.next_in_vspace = INVALID_PT_IDX;
    if (vs.pt_count > 0) {
        --vs.pt_count;
    }
    if (active_pt_count_ > 0) {
        --active_pt_count_;
    }
}

Result<std::uint16_t> VSpaceTable::create_vspace(std::uint16_t domain_slot,
                                                 std::uint16_t& domain_chunk_head,
                                                 std::uint16_t& domain_chunk_count,
                                                 sys::CPtr memman_alloc_ep,
                                                 DomainChunkPool& chunk_pool,
                                                 rt::OwnedCPtr& out_bind_cap) noexcept {
    const std::uint16_t vs_idx = find_free_vspace_slot();
    if (vs_idx == INVALID_VSPACE_IDX) {
        return OzError::OutOfSlots;
    }

    auto bind_slot = rt::RootCSpace::alloc();
    if (!bind_slot.is_ok()) {
        return bind_slot.error();
    }
    rt::OwnedCPtr bind_cap = std::move(bind_slot.value());

    rt::OwnedCPtr root_pt{};
    std::uint16_t root_chunk_idx = INVALID_CHUNK_IDX;
    if (auto r = chunk_pool.alloc_pagetable(
            domain_slot, domain_chunk_head, domain_chunk_count,
            memman_alloc_ep, 4, root_pt, root_chunk_idx);
        !r.is_ok()) {
        return r.error();
    }

    // Use CNodeOp::Copy so kernel masks object rights down to PageTable::BIND_VSPACE only.
    if (auto r = kproto::cnode::copy(
            sys::CPTR_ROOT, bind_cap.cptr(), root_pt.cptr(), BIND_VSPACE_CLIENT_RIGHTS);
        !r.is_ok()) {
        root_pt.reset();
        chunk_pool.note_pagetable_freed(root_chunk_idx);
        return r.error();
    }

    VSpaceObject& vs = vspaces_[vs_idx];
    vs = VSpaceObject{};
    vs.root_pt_cap = std::move(root_pt);
    vs.generation = next_gen();
    vs.owner_domain_slot = domain_slot;
    vs.root_chunk_idx = root_chunk_idx;
    vs.pt_head = INVALID_PT_IDX;
    vs.vma_head = INVALID_VMA_IDX;
    vs.domain_prev = INVALID_VSPACE_IDX;
    vs.domain_next = INVALID_VSPACE_IDX;
    vs.pt_count = 1; // Counts L4 root page table owned by this domain.
    vs.active = 1;
    vs.is_adopted = 0;

    ++active_pt_count_;
    ++active_vspace_count_;
    out_bind_cap = std::move(bind_cap);
    return vs_idx;
}

Result<std::uint16_t> VSpaceTable::adopt_vspace(std::uint16_t domain_slot,
                                                rt::OwnedCPtr root_pt_cap) noexcept {
    const std::uint16_t vs_idx = find_free_vspace_slot();
    if (vs_idx == INVALID_VSPACE_IDX) {
        return OzError::OutOfSlots;
    }

    VSpaceObject& vs = vspaces_[vs_idx];
    vs = VSpaceObject{};
    vs.root_pt_cap = std::move(root_pt_cap);
    vs.generation = next_gen();
    vs.owner_domain_slot = domain_slot;
    vs.root_chunk_idx = INVALID_CHUNK_IDX;
    vs.pt_head = INVALID_PT_IDX;
    vs.vma_head = INVALID_VMA_IDX;
    vs.domain_prev = INVALID_VSPACE_IDX;
    vs.domain_next = INVALID_VSPACE_IDX;
    vs.pt_count = 0;
    vs.active = 1;
    vs.is_adopted = 1;

    ++active_vspace_count_;
    return vs_idx;
}

void VSpaceTable::sweep_level(std::uint16_t vspace_idx,
                              std::uint8_t level,
                              DomainChunkPool& chunk_pool) noexcept {
    std::uint16_t cur = vspaces_[vspace_idx].pt_head;
    while (cur != INVALID_PT_IDX) {
        const std::uint16_t next = pts_[cur].next_in_vspace;
        if (pts_[cur].level == level) {
            const std::uint16_t parent_pt_idx = pts_[cur].parent_pt_idx;
            const std::uint16_t parent_entry_idx = pts_[cur].parent_entry_idx;
            const sys::CPtr parent_cap = (parent_pt_idx == INVALID_PT_IDX)
                                             ? vspaces_[vspace_idx].root_pt_cap.cptr()
                                             : pts_[parent_pt_idx].cap.cptr();
            if (parent_cap.is_valid()) {
                (void)kproto::vspace::unmap(parent_cap, parent_entry_idx);
            }
            if (parent_pt_idx != INVALID_PT_IDX && pts_[parent_pt_idx].entry_count > 0) {
                --pts_[parent_pt_idx].entry_count;
            }
            chunk_pool.note_pagetable_freed(pts_[cur].chunk_idx);
            unlink_pt(vspace_idx, cur);
            pts_[cur].cap.reset();
            pts_[cur] = PtNode{};
        }
        cur = next;
    }
}

void VSpaceTable::destroy_vspace(std::uint16_t vspace_idx, DomainChunkPool& chunk_pool) noexcept {
    if (vspace_idx >= MAX_VSPACES || vspaces_[vspace_idx].active == 0) {
        return;
    }
    sweep_level(vspace_idx, 1, chunk_pool);
    sweep_level(vspace_idx, 2, chunk_pool);
    sweep_level(vspace_idx, 3, chunk_pool);

    VSpaceObject& vs = vspaces_[vspace_idx];
    if (vs.is_adopted == 0) {
        chunk_pool.note_pagetable_freed(vs.root_chunk_idx);
        if (active_pt_count_ > 0) {
            --active_pt_count_;
        }
    }
    vs.root_pt_cap.reset();
    vs = VSpaceObject{};
    if (active_vspace_count_ > 0) {
        --active_vspace_count_;
    }
}

Result<std::uint16_t> VSpaceTable::ensure_level(std::uint16_t vspace_idx,
                                                std::uint16_t domain_slot,
                                                std::uint16_t& domain_chunk_head,
                                                std::uint16_t& domain_chunk_count,
                                                sys::CPtr memman_alloc_ep,
                                                DomainChunkPool& chunk_pool,
                                                std::uint8_t level,
                                                std::uint64_t va_prefix,
                                                std::uint16_t parent_pt_idx,
                                                std::uint16_t parent_entry_idx) noexcept {
    if (const std::uint16_t existing = find_pt(vspace_idx, level, va_prefix);
        existing != INVALID_PT_IDX) {
        return existing;
    }

    const std::uint16_t pt_idx = find_free_pt_slot();
    if (pt_idx == INVALID_PT_IDX) {
        return OzError::OutOfSlots;
    }

    rt::OwnedCPtr pt_cap{};
    std::uint16_t chunk_idx = INVALID_CHUNK_IDX;
    if (auto r = chunk_pool.alloc_pagetable(
            domain_slot, domain_chunk_head, domain_chunk_count,
            memman_alloc_ep, level, pt_cap, chunk_idx);
        !r.is_ok()) {
        return r.error();
    }

    const sys::CPtr parent_cap = (parent_pt_idx == INVALID_PT_IDX)
                                     ? vspaces_[vspace_idx].root_pt_cap.cptr()
                                     : pts_[parent_pt_idx].cap.cptr();
    if (auto r = kproto::vspace::map_table(parent_cap, parent_entry_idx, pt_cap.cptr());
        !r.is_ok()) {
        pt_cap.reset();
        chunk_pool.note_pagetable_freed(chunk_idx);
        return r.error();
    }

    PtNode& node = pts_[pt_idx];
    node = PtNode{};
    node.cap = std::move(pt_cap);
    node.va_prefix = va_prefix;
    node.chunk_idx = chunk_idx;
    node.parent_pt_idx = parent_pt_idx;
    node.parent_entry_idx = parent_entry_idx;
    node.entry_count = 0;
    node.level = level;
    node.active = 1;
    link_pt(vspace_idx, pt_idx);

    if (parent_pt_idx != INVALID_PT_IDX) {
        ++pts_[parent_pt_idx].entry_count;
    }
    return pt_idx;
}

Result<std::uint16_t> VSpaceTable::ensure_l1(std::uint16_t vspace_idx,
                                             std::uint16_t domain_slot,
                                             std::uint16_t& domain_chunk_head,
                                             std::uint16_t& domain_chunk_count,
                                             sys::CPtr memman_alloc_ep,
                                             DomainChunkPool& chunk_pool,
                                             std::uint64_t vaddr) noexcept {
    const std::uint64_t pml4_idx = (vaddr >> 39) & 0x1FFULL;
    const std::uint64_t pdpt_idx = (vaddr >> 30) & 0x1FFULL;
    const std::uint64_t pd_idx = (vaddr >> 21) & 0x1FFULL;

    auto l3_res = ensure_level(
        vspace_idx, domain_slot, domain_chunk_head, domain_chunk_count,
        memman_alloc_ep, chunk_pool, 3, pml4_idx,
        INVALID_PT_IDX, static_cast<std::uint16_t>(pml4_idx));
    if (!l3_res.is_ok()) {
        return l3_res.error();
    }
    const std::uint16_t l3_idx = l3_res.value();

    const std::uint64_t l2_prefix = (pml4_idx << 9) | pdpt_idx;
    auto l2_res = ensure_level(
        vspace_idx, domain_slot, domain_chunk_head, domain_chunk_count,
        memman_alloc_ep, chunk_pool, 2, l2_prefix,
        l3_idx, static_cast<std::uint16_t>(pdpt_idx));
    if (!l2_res.is_ok()) {
        prune_if_empty(vspace_idx, l3_idx, chunk_pool);
        return l2_res.error();
    }
    const std::uint16_t l2_idx = l2_res.value();

    const std::uint64_t l1_prefix = (l2_prefix << 9) | pd_idx;
    auto l1_res = ensure_level(
        vspace_idx, domain_slot, domain_chunk_head, domain_chunk_count,
        memman_alloc_ep, chunk_pool, 1, l1_prefix,
        l2_idx, static_cast<std::uint16_t>(pd_idx));
    if (!l1_res.is_ok()) {
        prune_if_empty(vspace_idx, l2_idx, chunk_pool);
        return l1_res.error();
    }
    return l1_res.value();
}

void VSpaceTable::prune_if_empty(std::uint16_t vspace_idx,
                                 std::uint16_t pt_idx,
                                 DomainChunkPool& chunk_pool) noexcept {
    std::uint16_t cur = pt_idx;
    while (cur != INVALID_PT_IDX) {
        PtNode& node = pts_[cur];
        if (node.active == 0 || node.entry_count != 0) {
            break;
        }
        const std::uint16_t parent_pt_idx = node.parent_pt_idx;
        const std::uint16_t parent_entry_idx = node.parent_entry_idx;
        const std::uint16_t chunk_idx = node.chunk_idx;
        const sys::CPtr parent_cap = (parent_pt_idx == INVALID_PT_IDX)
                                         ? vspaces_[vspace_idx].root_pt_cap.cptr()
                                         : pts_[parent_pt_idx].cap.cptr();
        if (parent_cap.is_valid()) {
            (void)kproto::vspace::unmap(parent_cap, parent_entry_idx);
        }
        unlink_pt(vspace_idx, cur);
        node.cap.reset();
        chunk_pool.note_pagetable_freed(chunk_idx);
        node = PtNode{};

        if (parent_pt_idx == INVALID_PT_IDX) {
            break;
        }
        if (pts_[parent_pt_idx].entry_count > 0) {
            --pts_[parent_pt_idx].entry_count;
        }
        cur = parent_pt_idx;
    }
}

Result<void> VSpaceTable::map_page(std::uint16_t vspace_idx,
                                   std::uint16_t domain_slot,
                                   std::uint16_t& domain_chunk_head,
                                   std::uint16_t& domain_chunk_count,
                                   sys::CPtr memman_alloc_ep,
                                   DomainChunkPool& chunk_pool,
                                   std::uint64_t vaddr,
                                   sys::CPtr frame_cptr,
                                   std::uint64_t page_offset,
                                   std::uint64_t hw_flags) noexcept {
    auto l1_res = ensure_l1(
        vspace_idx, domain_slot, domain_chunk_head, domain_chunk_count,
        memman_alloc_ep, chunk_pool, vaddr);
    if (!l1_res.is_ok()) {
        return l1_res.error();
    }
    const std::uint16_t l1_idx = l1_res.value();
    const std::uint64_t pt_idx = (vaddr >> 12) & 0x1FFULL;

    if (auto r = kproto::vspace::map_frame(
            pts_[l1_idx].cap.cptr(), pt_idx, frame_cptr, hw_flags, page_offset);
        !r.is_ok()) {
        prune_if_empty(vspace_idx, l1_idx, chunk_pool);
        return r.error();
    }
    ++pts_[l1_idx].entry_count;
    return {};
}

void VSpaceTable::unmap_page(std::uint16_t vspace_idx,
                             DomainChunkPool& chunk_pool,
                             std::uint64_t vaddr) noexcept {
    if (vspace_idx >= MAX_VSPACES || vspaces_[vspace_idx].active == 0) {
        return;
    }
    const std::uint64_t pml4_idx = (vaddr >> 39) & 0x1FFULL;
    const std::uint64_t pdpt_idx = (vaddr >> 30) & 0x1FFULL;
    const std::uint64_t pd_idx = (vaddr >> 21) & 0x1FFULL;
    const std::uint64_t l1_prefix = (pml4_idx << 18) | (pdpt_idx << 9) | pd_idx;
    const std::uint16_t l1_idx = find_pt(vspace_idx, 1, l1_prefix);
    if (l1_idx == INVALID_PT_IDX) {
        return;
    }
    const std::uint64_t pt_idx = (vaddr >> 12) & 0x1FFULL;
    if (kproto::vspace::unmap(pts_[l1_idx].cap.cptr(), pt_idx).is_ok()) {
        if (pts_[l1_idx].entry_count > 0) {
            --pts_[l1_idx].entry_count;
        }
        prune_if_empty(vspace_idx, l1_idx, chunk_pool);
    }
}

std::uint16_t VSpaceTable::resolve(std::uint64_t vspace_id) const noexcept {
    if (vspace_id == INVALID_VSPACE_ID) {
        return INVALID_VSPACE_IDX;
    }
    const std::uint64_t idx = vspace_id & 0xFFFFULL;
    const std::uint64_t gen = vspace_id >> 16;
    if (idx >= MAX_VSPACES || gen == 0 || gen > VSPACE_GEN_MASK) {
        return INVALID_VSPACE_IDX;
    }
    const VSpaceObject& vs = vspaces_[idx];
    if (vs.active == 0 || vs.generation != gen) {
        return INVALID_VSPACE_IDX;
    }
    return static_cast<std::uint16_t>(idx);
}

std::uint64_t VSpaceTable::id_of(std::uint16_t vspace_idx) const noexcept {
    if (vspace_idx >= MAX_VSPACES || vspaces_[vspace_idx].active == 0) {
        return INVALID_VSPACE_ID;
    }
    return make_vspace_id(vspaces_[vspace_idx].generation, vspace_idx);
}

} // namespace oz::vmm
