#include "vmm.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/frame.hpp>
#include <oz/kproto/ipc.hpp>
#include <oz/rt/root_cspace.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::vmm {
namespace {

constexpr std::uint64_t DOMAIN_GEN_MASK = (std::uint64_t{1} << 47) - 1ULL;
constexpr std::uint64_t HANDLE_GEN_MASK = (std::uint64_t{1} << 47) - 1ULL;

[[nodiscard]] constexpr std::uint64_t make_domain_id(std::uint64_t gen,
                                                     std::uint16_t slot) noexcept {
    return ((gen & DOMAIN_GEN_MASK) << 16) | static_cast<std::uint64_t>(slot);
}

[[nodiscard]] constexpr std::uint64_t make_vmo_id(std::uint64_t gen,
                                                  std::uint16_t idx) noexcept {
    return ((gen & HANDLE_GEN_MASK) << 16) | static_cast<std::uint64_t>(idx);
}

[[nodiscard]] constexpr std::uint64_t make_view_id(std::uint64_t gen,
                                                   std::uint16_t idx) noexcept {
    return VIEW_ID_FLAG | ((gen & HANDLE_GEN_MASK) << 16) | static_cast<std::uint64_t>(idx);
}

[[nodiscard]] constexpr bool is_page_aligned(std::uint64_t val) noexcept {
    return (val & (PAGE_SIZE_BYTES - 1ULL)) == 0;
}

[[nodiscard]] constexpr std::uint64_t vmo_rights_to_hw_flags(std::uint32_t rights) noexcept {
    std::uint64_t flags = MapFrameFlags::NONE;
    if ((rights & VmoRights::WRITE) != 0) {
        flags |= MapFrameFlags::WRITABLE;
    }
    if ((rights & VmoRights::EXECUTE) != 0) {
        flags |= MapFrameFlags::EXECUTABLE;
    }
    if ((rights & VmoRights::NO_CACHE) != 0) {
        flags |= MapFrameFlags::NO_CACHE;
    }
    return flags;
}

[[nodiscard]] constexpr CapRights vmo_rights_to_frame_rights(std::uint32_t rights,
                                                             bool keep_cached) noexcept {
    ObjectRights::Memory mem = ObjectRights::Memory::READ;
    if ((rights & VmoRights::WRITE) != 0) {
        mem = mem | ObjectRights::Memory::WRITE;
    }
    if ((rights & VmoRights::EXECUTE) != 0) {
        mem = mem | ObjectRights::Memory::EXECUTE;
    }
    if ((rights & VmoRights::NO_CACHE) != 0) {
        mem = mem | ObjectRights::Memory::NOCACHE;
    } else if (keep_cached) {
        mem = mem | ObjectRights::Memory::CACHED;
    }
    return CapRights::for_frame(SlotRights::DUPLICATE, CommRights::GRANT, mem);
}

[[nodiscard]] ipc::ReplyMessage status_reply(OzError err) noexcept {
    const StatusResp resp{
        .status = static_cast<std::int32_t>(err),
        .reserved = 0,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

} // namespace

bool VmmServer::init() noexcept {
    return zeroer_.init(self_vspace_, self_ram_, self_alloc_ep_);
}

std::uint64_t VmmServer::next_domain_gen() noexcept {
    const std::uint64_t gen = next_domain_gen_;
    next_domain_gen_ = (next_domain_gen_ + 1ULL) & DOMAIN_GEN_MASK;
    if (next_domain_gen_ == 0) {
        next_domain_gen_ = 1;
    }
    return gen;
}

std::uint64_t VmmServer::next_vmo_gen() noexcept {
    const std::uint64_t gen = next_vmo_gen_;
    next_vmo_gen_ = (next_vmo_gen_ + 1ULL) & HANDLE_GEN_MASK;
    if (next_vmo_gen_ == 0) {
        next_vmo_gen_ = 1;
    }
    return gen;
}

std::uint64_t VmmServer::next_view_gen() noexcept {
    const std::uint64_t gen = next_view_gen_;
    next_view_gen_ = (next_view_gen_ + 1ULL) & HANDLE_GEN_MASK;
    if (next_view_gen_ == 0) {
        next_view_gen_ = 1;
    }
    return gen;
}

std::uint16_t VmmServer::find_free_domain_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_DOMAINS; ++i) {
        if (domains_[i].active == 0) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_DOMAIN_SLOT;
}

std::uint16_t VmmServer::find_free_vmo_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_VMOS; ++i) {
        if (vmos_[i].active == 0) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_VMO_IDX;
}

std::uint16_t VmmServer::find_free_block_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_VMO_PAGE_BLOCKS; ++i) {
        if (page_blocks_[i].active == 0) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_BLOCK_IDX;
}

std::uint16_t VmmServer::find_free_view_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_VIEWS; ++i) {
        if (views_[i].active == 0) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_VIEW_IDX;
}

std::uint16_t VmmServer::find_free_vma_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_VMAS; ++i) {
        if (vmas_[i].active == 0) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_VMA_IDX;
}

std::uint16_t VmmServer::resolve_domain(std::uint64_t domain_id) const noexcept {
    if (domain_id == INVALID_DOMAIN_ID) {
        return INVALID_DOMAIN_SLOT;
    }
    const std::uint64_t slot = domain_id & 0xFFFFULL;
    const std::uint64_t gen = domain_id >> 16;
    if (slot >= MAX_DOMAINS || gen == 0 || gen > DOMAIN_GEN_MASK) {
        return INVALID_DOMAIN_SLOT;
    }
    const DomainVmContext& dom = domains_[slot];
    if (dom.active == 0 || dom.generation != gen) {
        return INVALID_DOMAIN_SLOT;
    }
    return static_cast<std::uint16_t>(slot);
}

std::uint16_t VmmServer::resolve_vmo(std::uint64_t vmo_id) const noexcept {
    if (!is_vmo_id(vmo_id)) {
        return INVALID_VMO_IDX;
    }
    const std::uint64_t idx = vmo_id & 0xFFFFULL;
    const std::uint64_t gen = vmo_id >> 16;
    if (idx >= MAX_VMOS || gen == 0 || gen > HANDLE_GEN_MASK) {
        return INVALID_VMO_IDX;
    }
    const VmoObject& vmo = vmos_[idx];
    if (vmo.active == 0 || vmo.generation != gen) {
        return INVALID_VMO_IDX;
    }
    return static_cast<std::uint16_t>(idx);
}

std::uint16_t VmmServer::resolve_view(std::uint64_t view_id) const noexcept {
    if (!is_view_id(view_id)) {
        return INVALID_VIEW_IDX;
    }
    const std::uint64_t raw = view_id & ~VIEW_ID_FLAG;
    const std::uint64_t idx = raw & 0xFFFFULL;
    const std::uint64_t gen = raw >> 16;
    if (idx >= MAX_VIEWS || gen == 0 || gen > HANDLE_GEN_MASK) {
        return INVALID_VIEW_IDX;
    }
    const VmoView& view = views_[idx];
    if (view.active == 0 || view.generation != gen) {
        return INVALID_VIEW_IDX;
    }
    return static_cast<std::uint16_t>(idx);
}

void VmmServer::link_vmo_to_domain(std::uint16_t domain_slot, std::uint16_t vmo_idx) noexcept {
    DomainVmContext& dom = domains_[domain_slot];
    VmoObject& vmo = vmos_[vmo_idx];
    vmo.owner_domain_slot = domain_slot;
    vmo.domain_prev = INVALID_VMO_IDX;
    vmo.domain_next = dom.vmo_head;
    if (dom.vmo_head != INVALID_VMO_IDX) {
        vmos_[dom.vmo_head].domain_prev = vmo_idx;
    }
    dom.vmo_head = vmo_idx;
    ++dom.vmo_count;
}

void VmmServer::unlink_vmo_from_domain(std::uint16_t domain_slot, std::uint16_t vmo_idx) noexcept {
    DomainVmContext& dom = domains_[domain_slot];
    VmoObject& vmo = vmos_[vmo_idx];
    const std::uint16_t prev = vmo.domain_prev;
    const std::uint16_t next = vmo.domain_next;
    if (prev != INVALID_VMO_IDX) {
        vmos_[prev].domain_next = next;
    } else if (dom.vmo_head == vmo_idx) {
        dom.vmo_head = next;
    }
    if (next != INVALID_VMO_IDX) {
        vmos_[next].domain_prev = prev;
    }
    vmo.domain_prev = INVALID_VMO_IDX;
    vmo.domain_next = INVALID_VMO_IDX;
    if (dom.vmo_count > 0) {
        --dom.vmo_count;
    }
}

void VmmServer::link_vspace_to_domain(std::uint16_t domain_slot, std::uint16_t vs_idx) noexcept {
    DomainVmContext& dom = domains_[domain_slot];
    VSpaceObject& vs = vspaces_.at(vs_idx);
    vs.domain_prev = INVALID_VSPACE_IDX;
    vs.domain_next = dom.vspace_head;
    if (dom.vspace_head != INVALID_VSPACE_IDX) {
        vspaces_.at(dom.vspace_head).domain_prev = vs_idx;
    }
    dom.vspace_head = vs_idx;
    ++dom.vspace_count;
}

void VmmServer::unlink_vspace_from_domain(std::uint16_t domain_slot, std::uint16_t vs_idx) noexcept {
    DomainVmContext& dom = domains_[domain_slot];
    VSpaceObject& vs = vspaces_.at(vs_idx);
    const std::uint16_t prev = vs.domain_prev;
    const std::uint16_t next = vs.domain_next;
    if (prev != INVALID_VSPACE_IDX) {
        vspaces_.at(prev).domain_next = next;
    } else if (dom.vspace_head == vs_idx) {
        dom.vspace_head = next;
    }
    if (next != INVALID_VSPACE_IDX) {
        vspaces_.at(next).domain_prev = prev;
    }
    vs.domain_prev = INVALID_VSPACE_IDX;
    vs.domain_next = INVALID_VSPACE_IDX;
    if (dom.vspace_count > 0) {
        --dom.vspace_count;
    }
}

void VmmServer::link_view_to_vmo(std::uint16_t vmo_idx, std::uint16_t view_idx) noexcept {
    VmoObject& vmo = vmos_[vmo_idx];
    VmoView& view = views_[view_idx];
    view.vmo_idx = vmo_idx;
    view.vmo_prev = INVALID_VIEW_IDX;
    view.vmo_next = vmo.view_head;
    if (vmo.view_head != INVALID_VIEW_IDX) {
        views_[vmo.view_head].vmo_prev = view_idx;
    }
    vmo.view_head = view_idx;
    ++vmo.view_count;
}

void VmmServer::unlink_view_from_vmo(std::uint16_t vmo_idx, std::uint16_t view_idx) noexcept {
    VmoObject& vmo = vmos_[vmo_idx];
    VmoView& view = views_[view_idx];
    const std::uint16_t prev = view.vmo_prev;
    const std::uint16_t next = view.vmo_next;
    if (prev != INVALID_VIEW_IDX) {
        views_[prev].vmo_next = next;
    } else if (vmo.view_head == view_idx) {
        vmo.view_head = next;
    }
    if (next != INVALID_VIEW_IDX) {
        views_[next].vmo_prev = prev;
    }
    view.vmo_prev = INVALID_VIEW_IDX;
    view.vmo_next = INVALID_VIEW_IDX;
    if (vmo.view_count > 0) {
        --vmo.view_count;
    }
}

void VmmServer::link_vma_into_vspace(std::uint16_t vs_idx, std::uint16_t vma_idx) noexcept {
    VSpaceObject& vs = vspaces_.at(vs_idx);
    VmaEntry& entry = vmas_[vma_idx];
    entry.vspace_idx = vs_idx;

    std::uint16_t prev = INVALID_VMA_IDX;
    std::uint16_t cur = vs.vma_head;
    while (cur != INVALID_VMA_IDX && vmas_[cur].vaddr < entry.vaddr) {
        prev = cur;
        cur = vmas_[cur].vspace_next;
    }
    entry.vspace_prev = prev;
    entry.vspace_next = cur;
    if (prev != INVALID_VMA_IDX) {
        vmas_[prev].vspace_next = vma_idx;
    } else {
        vs.vma_head = vma_idx;
    }
    if (cur != INVALID_VMA_IDX) {
        vmas_[cur].vspace_prev = vma_idx;
    }
}

void VmmServer::unlink_vma_from_vspace(std::uint16_t vs_idx, std::uint16_t vma_idx) noexcept {
    VSpaceObject& vs = vspaces_.at(vs_idx);
    VmaEntry& entry = vmas_[vma_idx];
    const std::uint16_t prev = entry.vspace_prev;
    const std::uint16_t next = entry.vspace_next;
    if (prev != INVALID_VMA_IDX) {
        vmas_[prev].vspace_next = next;
    } else if (vs.vma_head == vma_idx) {
        vs.vma_head = next;
    }
    if (next != INVALID_VMA_IDX) {
        vmas_[next].vspace_prev = prev;
    }
    entry.vspace_prev = INVALID_VMA_IDX;
    entry.vspace_next = INVALID_VMA_IDX;
}

void VmmServer::link_vma_into_vmo(std::uint16_t vmo_idx, std::uint16_t vma_idx) noexcept {
    VmoObject& vmo = vmos_[vmo_idx];
    VmaEntry& entry = vmas_[vma_idx];
    entry.vmo_idx = vmo_idx;
    entry.vmo_prev = INVALID_VMA_IDX;
    entry.vmo_next = vmo.vma_head;
    if (vmo.vma_head != INVALID_VMA_IDX) {
        vmas_[vmo.vma_head].vmo_prev = vma_idx;
    }
    vmo.vma_head = vma_idx;
    ++vmo.mapping_count;
}

void VmmServer::unlink_vma_from_vmo(std::uint16_t vmo_idx, std::uint16_t vma_idx) noexcept {
    VmoObject& vmo = vmos_[vmo_idx];
    VmaEntry& entry = vmas_[vma_idx];
    const std::uint16_t prev = entry.vmo_prev;
    const std::uint16_t next = entry.vmo_next;
    if (prev != INVALID_VMA_IDX) {
        vmas_[prev].vmo_next = next;
    } else if (vmo.vma_head == vma_idx) {
        vmo.vma_head = next;
    }
    if (next != INVALID_VMA_IDX) {
        vmas_[next].vmo_prev = prev;
    }
    entry.vmo_prev = INVALID_VMA_IDX;
    entry.vmo_next = INVALID_VMA_IDX;
    if (vmo.mapping_count > 0) {
        --vmo.mapping_count;
    }
}

void VmmServer::link_vma_into_view(std::uint16_t view_idx, std::uint16_t vma_idx) noexcept {
    VmoView& view = views_[view_idx];
    VmaEntry& entry = vmas_[vma_idx];
    entry.view_idx = view_idx;
    entry.view_prev = INVALID_VMA_IDX;
    entry.view_next = view.vma_head;
    if (view.vma_head != INVALID_VMA_IDX) {
        vmas_[view.vma_head].view_prev = vma_idx;
    }
    view.vma_head = vma_idx;
    ++view.mapping_count;
}

void VmmServer::unlink_vma_from_view(std::uint16_t view_idx, std::uint16_t vma_idx) noexcept {
    VmoView& view = views_[view_idx];
    VmaEntry& entry = vmas_[vma_idx];
    const std::uint16_t prev = entry.view_prev;
    const std::uint16_t next = entry.view_next;
    if (prev != INVALID_VMA_IDX) {
        vmas_[prev].view_next = next;
    } else if (view.vma_head == vma_idx) {
        view.vma_head = next;
    }
    if (next != INVALID_VMA_IDX) {
        vmas_[next].view_prev = prev;
    }
    entry.view_prev = INVALID_VMA_IDX;
    entry.view_next = INVALID_VMA_IDX;
    if (view.mapping_count > 0) {
        --view.mapping_count;
    }
}

void VmmServer::free_vmo_blocks_and_frames(std::uint16_t vmo_idx) noexcept {
    VmoObject& vmo = vmos_[vmo_idx];
    std::uint16_t blk = vmo.page_block_head;
    while (blk != INVALID_BLOCK_IDX) {
        VmoPageBlock& block = page_blocks_[blk];
        const std::uint16_t next = block.next_block;
        for (const FrameRef& ref : block.refs) {
            if (ref.is_valid()) {
                chunk_pool_.free_frame(ref);
            }
        }
        block = VmoPageBlock{};
        blk = next;
    }
    vmo.page_block_head = INVALID_BLOCK_IDX;
    vmo.page_count = 0;
}

FrameRef VmmServer::vmo_page_ref(std::uint16_t vmo_idx, std::uint32_t page_idx) const noexcept {
    std::uint32_t block_num = page_idx / static_cast<std::uint32_t>(VMO_PAGES_PER_BLOCK);
    const std::uint32_t offset = page_idx % static_cast<std::uint32_t>(VMO_PAGES_PER_BLOCK);
    std::uint16_t blk = vmos_[vmo_idx].page_block_head;
    while (blk != INVALID_BLOCK_IDX && block_num > 0) {
        blk = page_blocks_[blk].next_block;
        --block_num;
    }
    if (blk == INVALID_BLOCK_IDX) {
        return FrameRef{};
    }
    return page_blocks_[blk].refs[offset];
}

void VmmServer::unmap_vma_pages(std::uint16_t vs_idx,
                                std::uint64_t start_va,
                                std::uint64_t size_bytes) noexcept {
    const std::uint64_t pages = size_bytes / PAGE_SIZE_BYTES;
    for (std::uint64_t p = 0; p < pages; ++p) {
        vspaces_.unmap_page(vs_idx, chunk_pool_, start_va + (p * PAGE_SIZE_BYTES));
    }
}

void VmmServer::remove_vma_completely(std::uint16_t vma_idx) noexcept {
    VmaEntry& entry = vmas_[vma_idx];
    if (entry.active == 0) {
        return;
    }
    unmap_vma_pages(entry.vspace_idx, entry.vaddr, entry.size_bytes);
    unlink_vma_from_vspace(entry.vspace_idx, vma_idx);
    unlink_vma_from_vmo(entry.vmo_idx, vma_idx);
    if (entry.view_idx != INVALID_VIEW_IDX) {
        unlink_vma_from_view(entry.view_idx, vma_idx);
    }
    entry = VmaEntry{};
    if (active_vma_count_ > 0) {
        --active_vma_count_;
    }
}

void VmmServer::destroy_view_internal(std::uint16_t view_idx) noexcept {
    VmoView& view = views_[view_idx];
    if (view.active == 0) {
        return;
    }
    while (view.vma_head != INVALID_VMA_IDX) {
        remove_vma_completely(view.vma_head);
    }
    const std::uint16_t vmo_idx = view.vmo_idx;
    if (vmo_idx != INVALID_VMO_IDX && vmos_[vmo_idx].active != 0) {
        unlink_view_from_vmo(vmo_idx, view_idx);
    }
    view.subframe_cap.reset();
    view = VmoView{};
    if (active_view_count_ > 0) {
        --active_view_count_;
    }
}

void VmmServer::rollback_created_domain(std::uint16_t domain_slot) noexcept {
    DomainVmContext& dom = domains_[domain_slot];
    if (dom.active == 0) {
        return;
    }
    if (dom.vm_ep_parent.is_valid()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, dom.vm_ep_parent.cptr());
        dom.vm_ep_parent.reset();
    }
    chunk_pool_.destroy_domain_chunks(
        dom.chunk_head, dom.chunk_count, dom.memman_alloc_ep.cptr());
    dom.memman_alloc_ep.reset();
    dom = DomainVmContext{};
    if (active_domain_count_ > 0) {
        --active_domain_count_;
    }
}

void VmmServer::rollback_created_vspace(std::uint16_t domain_slot,
                                        std::uint16_t vs_idx) noexcept {
    if (domain_slot >= MAX_DOMAINS || vs_idx >= MAX_VSPACES) {
        return;
    }
    if (vspaces_.at(vs_idx).active == 0) {
        return;
    }
    unlink_vspace_from_domain(domain_slot, vs_idx);
    vspaces_.destroy_vspace(vs_idx, chunk_pool_);
}

bool VmmServer::has_vspace_overlap(std::uint16_t vs_idx,
                                   std::uint64_t start_va,
                                   std::uint64_t end_va) const noexcept {
    for (std::uint16_t cur = vspaces_.at(vs_idx).vma_head;
         cur != INVALID_VMA_IDX;
         cur = vmas_[cur].vspace_next) {
        const VmaEntry& vma = vmas_[cur];
        const std::uint64_t vma_end = vma.vaddr + vma.size_bytes;
        if (vma.vaddr >= end_va) {
            break;
        }
        if (vma_end > start_va) {
            return true;
        }
    }
    return false;
}

Result<void> VmmServer::map_single_backing_page(std::uint16_t vs_idx,
                                                std::uint16_t domain_slot,
                                                const VmoObject& vmo,
                                                const VmoView* view,
                                                std::uint64_t cur_va,
                                                std::uint64_t backing_off_bytes,
                                                std::uint32_t eff_rights) noexcept {
    DomainVmContext& dom = domains_[domain_slot];
    const std::uint64_t hw_flags = vmo_rights_to_hw_flags(eff_rights);
    const auto page_idx = static_cast<std::uint32_t>(backing_off_bytes / PAGE_SIZE_BYTES);

    if (static_cast<VmoKind>(vmo.kind) == VmoKind::ImmutableInitRd) {
        if (view != nullptr && view->subframe_cap.is_valid()) {
            const std::uint64_t rel_page = (backing_off_bytes - view->offset_bytes) / PAGE_SIZE_BYTES;
            return vspaces_.map_page(
                vs_idx, domain_slot, dom.chunk_head, dom.chunk_count,
                dom.memman_alloc_ep.cptr(), chunk_pool_,
                cur_va, view->subframe_cap.cptr(), rel_page, MapFrameFlags::NONE);
        }
        return vspaces_.map_page(
            vs_idx, domain_slot, dom.chunk_head, dom.chunk_count,
            dom.memman_alloc_ep.cptr(), chunk_pool_,
            cur_va, vmo.backing_frame_cap.cptr(), page_idx, MapFrameFlags::NONE);
    }

    const FrameRef fref = vmo_page_ref(
        static_cast<std::uint16_t>(&vmo - vmos_), page_idx);
    const sys::CPtr raw_frame = chunk_pool_.frame_cptr(fref);
    if (raw_frame.is_null()) {
        return OzError::SystemError;
    }

    if (view == nullptr) {
        return vspaces_.map_page(
            vs_idx, domain_slot, dom.chunk_head, dom.chunk_count,
            dom.memman_alloc_ep.cptr(), chunk_pool_,
            cur_va, raw_frame, 0, hw_flags);
    }

    // For cross-domain views on Normal VMOs, derive a temporary restricted Frame Cap
    // so kernel CDT enforces the view's maximum rights even after the temporary slot is dropped.
    auto tmp_slot = rt::RootCSpace::alloc();
    if (!tmp_slot.is_ok()) {
        return tmp_slot.error();
    }
    rt::OwnedCPtr restricted = std::move(tmp_slot.value());
    const CapRights view_frame_rights = vmo_rights_to_frame_rights(view->rights, /*keep_cached=*/true);
    if (auto r = kproto::frame::derive_subframe(raw_frame, restricted.cptr(), 0, 1, view_frame_rights);
        !r.is_ok()) {
        return r.error();
    }
    return vspaces_.map_page(
        vs_idx, domain_slot, dom.chunk_head, dom.chunk_count,
        dom.memman_alloc_ep.cptr(), chunk_pool_,
        cur_va, restricted.cptr(), 0, hw_flags);
}

ipc::ReplyMessage VmmServer::handle_create_domain(std::uint64_t perms,
                                                  ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_CREATE_DOMAIN) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (!req.has_cap()) {
        return status_reply(OzError::InvalidArgument);
    }
    auto id_res = kproto::cnode::identify(sys::CPTR_ROOT, req.received_cap.cptr());
    if (!id_res.is_ok()) {
        return status_reply(id_res.error());
    }
    if (static_cast<CapType>(id_res.value().type) != CapType::SendEndpoint) {
        return status_reply(OzError::InvalidArgument);
    }
    const CapRights ep_rights = CapRights::from_raw(id_res.value().rights);
    if (!MEMMAN_ALLOC_EP_REQUIRED_RIGHTS.is_subset_of(ep_rights)) {
        return status_reply(OzError::PermissionDenied);
    }

    const std::uint16_t slot = find_free_domain_slot();
    if (slot == INVALID_DOMAIN_SLOT) {
        return status_reply(OzError::OutOfSlots);
    }

    auto parent_slot = rt::RootCSpace::alloc();
    auto client_slot = rt::RootCSpace::alloc();
    if (!parent_slot.is_ok() || !client_slot.is_ok()) {
        return status_reply(OzError::OutOfSlots);
    }
    rt::OwnedCPtr parent_ep = std::move(parent_slot.value());
    rt::OwnedCPtr client_ep = std::move(client_slot.value());

    const std::uint64_t gen = next_domain_gen();
    const std::uint64_t domain_id = make_domain_id(gen, slot);
    const std::uint64_t ep_badge = badge::make_domain_vm_badge(domain_id);

    if (auto r = kproto::ipc::create_send_endpoint(
            ctrl_ep_, parent_ep.cptr(), DOMAIN_VM_EP_PARENT_RIGHTS, ep_badge);
        !r.is_ok()) {
        return status_reply(r.error());
    }
    if (auto r = kproto::cnode::copy(
            sys::CPTR_ROOT, client_ep.cptr(), parent_ep.cptr(), DOMAIN_VM_EP_CLIENT_RIGHTS);
        !r.is_ok()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, parent_ep.cptr());
        return status_reply(r.error());
    }

    DomainVmContext& dom = domains_[slot];
    dom = DomainVmContext{};
    dom.memman_alloc_ep = std::move(req.received_cap);
    dom.vm_ep_parent = std::move(parent_ep);
    dom.generation = gen;
    dom.active = 1;
    ++active_domain_count_;

    pending_rollback_ = PendingRollback{
        .kind = RollbackKind::CreatedDomain,
        .pad = 0,
        .domain_slot = slot,
        .vspace_idx = INVALID_VSPACE_IDX,
        .pad2 = 0,
    };

    const CreateDomainResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .reserved = 0,
        .domain_id = domain_id,
    };
    return ipc::ReplyMessage::with_owned_cap(resp, std::move(client_ep), IpcSendCapMode::COPY_DELETE);
}

ipc::ReplyMessage VmmServer::handle_register_initrd(std::uint64_t perms,
                                                    ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_REGISTER_INITRD) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (initrd_vmo_idx_ != INVALID_VMO_IDX) {
        return status_reply(OzError::AlreadyExists);
    }
    if (!req.has_cap()) {
        return status_reply(OzError::InvalidArgument);
    }
    auto payload = req.try_unpack<RegisterInitRdVmoReq>();
    if (!payload.is_ok()) {
        return status_reply(payload.error());
    }
    const RegisterInitRdVmoReq& r = payload.value();

    auto id_res = kproto::cnode::identify(sys::CPTR_ROOT, req.received_cap.cptr());
    if (!id_res.is_ok()) {
        return status_reply(id_res.error());
    }
    const CapInfo& info = id_res.value();
    if (static_cast<CapType>(info.type) != CapType::Frame || info.size == 0 || !is_page_aligned(info.size)) {
        return status_reply(OzError::InvalidArgument);
    }
    const CapRights src_rights = CapRights::from_raw(info.rights);
    if (!INITRD_FRAME_REQUIRED_RIGHTS.is_subset_of(src_rights)) {
        return status_reply(OzError::PermissionDenied);
    }
    if (r.data_offset >= info.size) {
        return status_reply(OzError::InvalidArgument);
    }
    const std::uint64_t effective_size =
        (r.data_size == 0) ? (info.size - r.data_offset) : r.data_size;
    if (effective_size > info.size - r.data_offset) {
        return status_reply(OzError::InvalidArgument);
    }

    const std::uint16_t vmo_idx = find_free_vmo_slot();
    if (vmo_idx == INVALID_VMO_IDX) {
        return status_reply(OzError::OutOfSlots);
    }

    auto copy_slot = rt::RootCSpace::alloc();
    if (!copy_slot.is_ok()) {
        return status_reply(copy_slot.error());
    }
    rt::OwnedCPtr ro_frame = std::move(copy_slot.value());

    const bool has_cached = src_rights.has_object(ObjectRights::Memory::CACHED);
    const bool has_sub = src_rights.has_object(ObjectRights::Memory::SUB_FRAME);
    ObjectRights::Memory ro_mem = ObjectRights::Memory::READ;
    if (has_cached) {
        ro_mem = ro_mem | ObjectRights::Memory::CACHED;
    }
    if (has_sub) {
        ro_mem = ro_mem | ObjectRights::Memory::SUB_FRAME;
    }
    const CapRights ro_rights = CapRights::for_frame(SlotRights::DUPLICATE, CommRights::GRANT, ro_mem);

    if (auto cp = kproto::cnode::copy(
            sys::CPTR_ROOT, ro_frame.cptr(), req.received_cap.cptr(), ro_rights);
        !cp.is_ok()) {
        return status_reply(cp.error());
    }

    VmoObject& vmo = vmos_[vmo_idx];
    vmo = VmoObject{};
    vmo.generation = next_vmo_gen();
    vmo.size_bytes = info.size;
    vmo.backing_frame_cap = std::move(ro_frame);
    vmo.page_count = static_cast<std::uint32_t>(info.size / PAGE_SIZE_BYTES);
    vmo.kind = static_cast<std::uint32_t>(VmoKind::ImmutableInitRd);
    vmo.owner_domain_slot = INVALID_DOMAIN_SLOT;
    vmo.active = 1;
    vmo.has_sub_frame_right = has_sub ? 1U : 0U;
    vmo.has_cached_right = has_cached ? 1U : 0U;

    initrd_vmo_idx_ = vmo_idx;
    initrd_data_offset_ = r.data_offset;
    initrd_data_size_ = effective_size;
    ++active_vmo_count_;

    const RegisterInitRdVmoResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .reserved = 0,
        .vmo_id = make_vmo_id(vmo.generation, vmo_idx),
        .frame_size_bytes = info.size,
        .data_offset = r.data_offset,
        .data_size = effective_size,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage VmmServer::handle_adopt_vspace(std::uint64_t perms,
                                                 ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_CREATE_DOMAIN) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (!req.has_cap()) {
        return status_reply(OzError::InvalidArgument);
    }
    auto payload = req.try_unpack<AdoptVSpaceReq>();
    if (!payload.is_ok()) {
        return status_reply(payload.error());
    }
    const std::uint16_t dom_slot = resolve_domain(payload.value().domain_id);
    if (dom_slot == INVALID_DOMAIN_SLOT) {
        return status_reply(OzError::NotFound);
    }

    auto id_res = kproto::cnode::identify(sys::CPTR_ROOT, req.received_cap.cptr());
    if (!id_res.is_ok()) {
        return status_reply(id_res.error());
    }
    const CapInfo& info = id_res.value();
    if (static_cast<CapType>(info.type) != CapType::VSpace || info.level != 4) {
        return status_reply(OzError::InvalidArgument);
    }
    if (!ADOPT_VSPACE_REQUIRED_RIGHTS.is_subset_of(CapRights::from_raw(info.rights))) {
        return status_reply(OzError::PermissionDenied);
    }

    auto vs_res = vspaces_.adopt_vspace(dom_slot, std::move(req.received_cap));
    if (!vs_res.is_ok()) {
        return status_reply(vs_res.error());
    }
    const std::uint16_t vs_idx = vs_res.value();
    link_vspace_to_domain(dom_slot, vs_idx);

    const CreateVSpaceResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .reserved = 0,
        .vspace_id = vspaces_.id_of(vs_idx),
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage VmmServer::handle_query_stats(std::uint64_t perms) const noexcept {
    if ((perms & badge::PERM_QUERY_STATS) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const QueryStatsResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .active_domain_count = active_domain_count_,
        .active_chunk_count = chunk_pool_.active_chunk_count(),
        .active_vmo_count = active_vmo_count_,
        .active_vspace_count = vspaces_.active_vspace_count(),
        .active_view_count = active_view_count_,
        .active_vma_count = active_vma_count_,
        .active_pt_count = vspaces_.active_pt_count(),
        .initrd_registered = (initrd_vmo_idx_ != INVALID_VMO_IDX) ? 1U : 0U,
        .reserved = 0,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage VmmServer::handle_query_domain_stats(
    bool is_admin,
    std::uint64_t perms,
    std::uint16_t caller_domain,
    const ipc::IncomingMessage& req) const noexcept {
    const auto payload = req.unpack<QueryDomainStatsReq>();
    std::uint16_t target_slot = INVALID_DOMAIN_SLOT;
    if (is_admin) {
        if ((perms & badge::PERM_QUERY_STATS) == 0) {
            return status_reply(OzError::PermissionDenied);
        }
        target_slot = resolve_domain(payload.domain_id);
        if (target_slot == INVALID_DOMAIN_SLOT) {
            return status_reply(OzError::NotFound);
        }
    } else {
        if (payload.domain_id != INVALID_DOMAIN_ID &&
            resolve_domain(payload.domain_id) != caller_domain) {
            return status_reply(OzError::PermissionDenied);
        }
        target_slot = caller_domain;
    }

    const DomainVmContext& dom = domains_[target_slot];
    std::uint32_t pt_count = 0;
    for (std::uint16_t vs_idx = dom.vspace_head;
         vs_idx != INVALID_VSPACE_IDX;
         vs_idx = vspaces_.at(vs_idx).domain_next) {
        pt_count += vspaces_.at(vs_idx).pt_count;
    }

    std::uint32_t retyped = 0;
    std::uint32_t in_use = 0;
    std::uint32_t free_frames = 0;
    chunk_pool_.accumulate_domain_stats(dom.chunk_head, retyped, in_use, free_frames);

    const QueryDomainStatsResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .chunk_count = dom.chunk_count,
        .domain_id = make_domain_id(dom.generation, target_slot),
        .vmo_count = dom.vmo_count,
        .vspace_count = dom.vspace_count,
        .pt_count = pt_count,
        .retyped_frame_count = retyped,
        .in_use_frame_count = in_use,
        .free_frame_count = free_frames,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage VmmServer::handle_query_initrd_info(std::uint64_t perms) const noexcept {
    if ((perms & (badge::PERM_QUERY_STATS | badge::PERM_GRANT_INITRD_VIEW)) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (initrd_vmo_idx_ == INVALID_VMO_IDX) {
        return status_reply(OzError::NotFound);
    }
    const VmoObject& vmo = vmos_[initrd_vmo_idx_];
    const RegisterInitRdVmoResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .reserved = 0,
        .vmo_id = make_vmo_id(vmo.generation, initrd_vmo_idx_),
        .frame_size_bytes = vmo.size_bytes,
        .data_offset = initrd_data_offset_,
        .data_size = initrd_data_size_,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage VmmServer::handle_create_vmo(std::uint16_t domain_slot,
                                               const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<CreateVmoReq>();
    const auto kind = static_cast<VmoKind>(payload.kind);
    if (kind == VmoKind::DemandZero || kind == VmoKind::DmaPinned) {
        return status_reply(OzError::NotSupported);
    }
    if (kind != VmoKind::Normal) {
        return status_reply(OzError::InvalidArgument);
    }
    if (payload.size_bytes == 0) {
        return status_reply(OzError::InvalidArgument);
    }
    std::uint64_t aligned_size = 0;
    if (!align_up_page(payload.size_bytes, aligned_size)) {
        return status_reply(OzError::InvalidArgument);
    }
    const std::uint64_t num_pages = aligned_size / PAGE_SIZE_BYTES;
    if (num_pages == 0 || num_pages > static_cast<std::uint64_t>(MAX_VMO_PAGE_BLOCKS) * VMO_PAGES_PER_BLOCK) {
        return status_reply(OzError::OutOfMemory);
    }

    const std::uint16_t vmo_idx = find_free_vmo_slot();
    if (vmo_idx == INVALID_VMO_IDX) {
        return status_reply(OzError::OutOfSlots);
    }

    VmoObject& vmo = vmos_[vmo_idx];
    vmo = VmoObject{};
    vmo.generation = next_vmo_gen();
    vmo.size_bytes = aligned_size;
    vmo.kind = static_cast<std::uint32_t>(VmoKind::Normal);
    vmo.active = 1;

    DomainVmContext& dom = domains_[domain_slot];
    std::uint16_t tail_blk = INVALID_BLOCK_IDX;

    for (std::uint64_t p = 0; p < num_pages; ++p) {
        const std::uint64_t slot_in_blk = p % VMO_PAGES_PER_BLOCK;
        if (slot_in_blk == 0) {
            const std::uint16_t blk_idx = find_free_block_slot();
            if (blk_idx == INVALID_BLOCK_IDX) {
                free_vmo_blocks_and_frames(vmo_idx);
                vmo = VmoObject{};
                return status_reply(OzError::OutOfSlots);
            }
            page_blocks_[blk_idx] = VmoPageBlock{};
            page_blocks_[blk_idx].active = 1;
            if (tail_blk == INVALID_BLOCK_IDX) {
                vmo.page_block_head = blk_idx;
            } else {
                page_blocks_[tail_blk].next_block = blk_idx;
            }
            tail_blk = blk_idx;
        }

        auto frame_res = chunk_pool_.alloc_frame(
            domain_slot, dom.chunk_head, dom.chunk_count,
            dom.memman_alloc_ep.cptr(), zeroer_);
        if (!frame_res.is_ok()) {
            free_vmo_blocks_and_frames(vmo_idx);
            vmo = VmoObject{};
            return status_reply(frame_res.error());
        }
        page_blocks_[tail_blk].refs[slot_in_blk] = frame_res.value();
        ++vmo.page_count;
    }

    link_vmo_to_domain(domain_slot, vmo_idx);
    ++active_vmo_count_;

    const CreateVmoResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .reserved = 0,
        .vmo_id = make_vmo_id(vmo.generation, vmo_idx),
        .actual_size_bytes = aligned_size,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage VmmServer::handle_destroy_vmo(std::uint16_t domain_slot,
                                                const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<DestroyVmoReq>();
    if (!is_vmo_id(payload.vmo_id)) {
        return status_reply(OzError::InvalidArgument);
    }
    const std::uint16_t vmo_idx = resolve_vmo(payload.vmo_id);
    if (vmo_idx == INVALID_VMO_IDX) {
        return status_reply(OzError::NotFound);
    }
    VmoObject& vmo = vmos_[vmo_idx];
    if (static_cast<VmoKind>(vmo.kind) == VmoKind::ImmutableInitRd) {
        return status_reply(OzError::PermissionDenied);
    }
    if (vmo.owner_domain_slot != domain_slot) {
        return status_reply(OzError::PermissionDenied);
    }

    // Revoke all shared views first so remote VSpace PTEs are cleared before recycling frames.
    while (vmo.view_head != INVALID_VIEW_IDX) {
        destroy_view_internal(vmo.view_head);
    }
    while (vmo.vma_head != INVALID_VMA_IDX) {
        remove_vma_completely(vmo.vma_head);
    }
    free_vmo_blocks_and_frames(vmo_idx);
    unlink_vmo_from_domain(domain_slot, vmo_idx);
    vmo = VmoObject{};
    if (active_vmo_count_ > 0) {
        --active_vmo_count_;
    }
    return status_reply(OzError::Success);
}

ipc::ReplyMessage VmmServer::handle_create_vspace(std::uint16_t domain_slot) noexcept {
    DomainVmContext& dom = domains_[domain_slot];
    rt::OwnedCPtr bind_cap{};
    auto vs_res = vspaces_.create_vspace(
        domain_slot, dom.chunk_head, dom.chunk_count,
        dom.memman_alloc_ep.cptr(), chunk_pool_, bind_cap);
    if (!vs_res.is_ok()) {
        return status_reply(vs_res.error());
    }
    const std::uint16_t vs_idx = vs_res.value();
    link_vspace_to_domain(domain_slot, vs_idx);

    pending_rollback_ = PendingRollback{
        .kind = RollbackKind::CreatedVSpace,
        .pad = 0,
        .domain_slot = domain_slot,
        .vspace_idx = vs_idx,
        .pad2 = 0,
    };

    const CreateVSpaceResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .reserved = 0,
        .vspace_id = vspaces_.id_of(vs_idx),
    };
    return ipc::ReplyMessage::with_owned_cap(resp, std::move(bind_cap), IpcSendCapMode::COPY_DELETE);
}

ipc::ReplyMessage VmmServer::handle_destroy_vspace(std::uint16_t domain_slot,
                                                   const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<DestroyVSpaceReq>();
    const std::uint16_t vs_idx = vspaces_.resolve(payload.vspace_id);
    if (vs_idx == INVALID_VSPACE_IDX) {
        return status_reply(OzError::NotFound);
    }
    if (vspaces_.at(vs_idx).owner_domain_slot != domain_slot) {
        return status_reply(OzError::PermissionDenied);
    }

    while (vspaces_.at(vs_idx).vma_head != INVALID_VMA_IDX) {
        remove_vma_completely(vspaces_.at(vs_idx).vma_head);
    }
    unlink_vspace_from_domain(domain_slot, vs_idx);
    vspaces_.destroy_vspace(vs_idx, chunk_pool_);
    return status_reply(OzError::Success);
}

ipc::ReplyMessage VmmServer::handle_map_vmo(std::uint16_t domain_slot,
                                            const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<MapVmoReq>();
    if (payload.size == 0 || !is_page_aligned(payload.vaddr) ||
        !is_page_aligned(payload.offset) || !is_page_aligned(payload.size)) {
        return status_reply(OzError::InvalidArgument);
    }
    if (payload.vaddr < PAGE_SIZE_BYTES || payload.vaddr >= USER_VA_LIMIT ||
        payload.size > USER_VA_LIMIT - payload.vaddr) {
        return status_reply(OzError::InvalidArgument);
    }
    if ((payload.rights & ~VmoRights::ALL) != 0 || (payload.rights & VmoRights::READ) == 0) {
        return status_reply(OzError::InvalidArgument);
    }

    const std::uint16_t vs_idx = vspaces_.resolve(payload.vspace_id);
    if (vs_idx == INVALID_VSPACE_IDX) {
        return status_reply(OzError::NotFound);
    }
    if (vspaces_.at(vs_idx).owner_domain_slot != domain_slot) {
        return status_reply(OzError::PermissionDenied);
    }

    std::uint16_t vmo_idx = INVALID_VMO_IDX;
    std::uint16_t view_idx = INVALID_VIEW_IDX;
    std::uint64_t backing_offset = payload.offset;

    if (is_view_id(payload.vmo_id)) {
        view_idx = resolve_view(payload.vmo_id);
        if (view_idx == INVALID_VIEW_IDX) {
            return status_reply(OzError::NotFound);
        }
        const VmoView& view = views_[view_idx];
        if (view.target_domain_slot != domain_slot) {
            return status_reply(OzError::PermissionDenied);
        }
        if ((payload.rights & ~view.rights) != 0) {
            return status_reply(OzError::PermissionDenied);
        }
        if (payload.offset > view.size_bytes || payload.size > view.size_bytes - payload.offset) {
            return status_reply(OzError::InvalidArgument);
        }
        vmo_idx = view.vmo_idx;
        backing_offset = view.offset_bytes + payload.offset;
    } else if (is_vmo_id(payload.vmo_id)) {
        vmo_idx = resolve_vmo(payload.vmo_id);
        if (vmo_idx == INVALID_VMO_IDX) {
            return status_reply(OzError::NotFound);
        }
        const VmoObject& vmo = vmos_[vmo_idx];
        if (vmo.owner_domain_slot != domain_slot) {
            return status_reply(OzError::PermissionDenied);
        }
        if (payload.offset > vmo.size_bytes || payload.size > vmo.size_bytes - payload.offset) {
            return status_reply(OzError::InvalidArgument);
        }
    } else {
        return status_reply(OzError::InvalidArgument);
    }

    const std::uint64_t end_va = payload.vaddr + payload.size;
    if (has_vspace_overlap(vs_idx, payload.vaddr, end_va)) {
        return status_reply(OzError::AlreadyExists);
    }

    const std::uint16_t vma_idx = find_free_vma_slot();
    if (vma_idx == INVALID_VMA_IDX) {
        return status_reply(OzError::OutOfSlots);
    }

    const VmoObject& vmo = vmos_[vmo_idx];
    const VmoView* view_ptr = (view_idx != INVALID_VIEW_IDX) ? &views_[view_idx] : nullptr;
    const std::uint64_t num_pages = payload.size / PAGE_SIZE_BYTES;

    for (std::uint64_t p = 0; p < num_pages; ++p) {
        const std::uint64_t cur_va = payload.vaddr + (p * PAGE_SIZE_BYTES);
        const std::uint64_t cur_off = backing_offset + (p * PAGE_SIZE_BYTES);
        auto map_res = map_single_backing_page(
            vs_idx, domain_slot, vmo, view_ptr, cur_va, cur_off, payload.rights);
        if (!map_res.is_ok()) {
            unmap_vma_pages(vs_idx, payload.vaddr, p * PAGE_SIZE_BYTES);
            return status_reply(map_res.error());
        }
    }

    VmaEntry& vma = vmas_[vma_idx];
    vma = VmaEntry{};
    vma.vaddr = payload.vaddr;
    vma.size_bytes = payload.size;
    vma.vmo_offset = backing_offset;
    vma.logical_rights = payload.rights;
    vma.hw_rights = payload.rights;
    vma.view_idx = INVALID_VIEW_IDX;
    vma.active = 1;

    link_vma_into_vspace(vs_idx, vma_idx);
    link_vma_into_vmo(vmo_idx, vma_idx);
    if (view_idx != INVALID_VIEW_IDX) {
        link_vma_into_view(view_idx, vma_idx);
    }
    ++active_vma_count_;
    return status_reply(OzError::Success);
}

ipc::ReplyMessage VmmServer::handle_unmap_range(std::uint16_t domain_slot,
                                                const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<UnmapRangeReq>();
    if (payload.size_bytes == 0 || !is_page_aligned(payload.vaddr) ||
        !is_page_aligned(payload.size_bytes)) {
        return status_reply(OzError::InvalidArgument);
    }
    if (payload.vaddr >= USER_VA_LIMIT || payload.size_bytes > USER_VA_LIMIT - payload.vaddr) {
        return status_reply(OzError::InvalidArgument);
    }

    const std::uint16_t vs_idx = vspaces_.resolve(payload.vspace_id);
    if (vs_idx == INVALID_VSPACE_IDX) {
        return status_reply(OzError::NotFound);
    }
    if (vspaces_.at(vs_idx).owner_domain_slot != domain_slot) {
        return status_reply(OzError::PermissionDenied);
    }

    const std::uint64_t range_start = payload.vaddr;
    const std::uint64_t range_end = range_start + payload.size_bytes;

    // Pre-check whether a middle split needs an extra VmaEntry slot before mutating PTEs.
    for (std::uint16_t cur = vspaces_.at(vs_idx).vma_head;
         cur != INVALID_VMA_IDX;
         cur = vmas_[cur].vspace_next) {
        const VmaEntry& vma = vmas_[cur];
        const std::uint64_t vma_end = vma.vaddr + vma.size_bytes;
        if (vma.vaddr < range_start && vma_end > range_end) {
            if (find_free_vma_slot() == INVALID_VMA_IDX) {
                return status_reply(OzError::OutOfSlots);
            }
            break;
        }
    }

    bool unmapped_any = false;
    std::uint16_t cur = vspaces_.at(vs_idx).vma_head;
    while (cur != INVALID_VMA_IDX) {
        const std::uint16_t next = vmas_[cur].vspace_next;
        VmaEntry& vma = vmas_[cur];
        const std::uint64_t vma_start = vma.vaddr;
        const std::uint64_t vma_end = vma_start + vma.size_bytes;
        if (vma_start >= range_end) {
            break;
        }
        if (vma_end <= range_start) {
            cur = next;
            continue;
        }

        unmapped_any = true;
        if (range_start <= vma_start && range_end >= vma_end) {
            remove_vma_completely(cur);
        } else if (range_start <= vma_start) {
            const std::uint64_t trim = range_end - vma_start;
            unmap_vma_pages(vs_idx, vma_start, trim);
            vma.vaddr = range_end;
            vma.vmo_offset += trim;
            vma.size_bytes -= trim;
        } else if (range_end >= vma_end) {
            const std::uint64_t keep = range_start - vma_start;
            unmap_vma_pages(vs_idx, range_start, vma_end - range_start);
            vma.size_bytes = keep;
        } else {
            const std::uint16_t right_idx = find_free_vma_slot();
            const std::uint64_t left_size = range_start - vma_start;
            const std::uint64_t right_size = vma_end - range_end;
            const std::uint64_t right_offset = vma.vmo_offset + (range_end - vma_start);
            const std::uint32_t logical_rights = vma.logical_rights;
            const std::uint32_t hw_rights = vma.hw_rights;
            const std::uint16_t vmo_idx = vma.vmo_idx;
            const std::uint16_t view_idx = vma.view_idx;

            unmap_vma_pages(vs_idx, range_start, range_end - range_start);
            vma.size_bytes = left_size;

            VmaEntry& right = vmas_[right_idx];
            right = VmaEntry{};
            right.vaddr = range_end;
            right.size_bytes = right_size;
            right.vmo_offset = right_offset;
            right.logical_rights = logical_rights;
            right.hw_rights = hw_rights;
            right.view_idx = INVALID_VIEW_IDX;
            right.active = 1;

            link_vma_into_vspace(vs_idx, right_idx);
            link_vma_into_vmo(vmo_idx, right_idx);
            if (view_idx != INVALID_VIEW_IDX) {
                link_vma_into_view(view_idx, right_idx);
            }
            ++active_vma_count_;
        }
        cur = next;
    }

    return status_reply(unmapped_any ? OzError::Success : OzError::NotFound);
}

ipc::ReplyMessage VmmServer::handle_grant_vmo_view(bool is_admin,
                                                   std::uint64_t perms,
                                                   std::uint16_t caller_domain,
                                                   const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<GrantVmoViewReq>();
    if (!is_vmo_id(payload.vmo_id)) {
        return status_reply(OzError::InvalidArgument);
    }
    if (payload.size == 0 || !is_page_aligned(payload.offset) || !is_page_aligned(payload.size)) {
        return status_reply(OzError::InvalidArgument);
    }
    if ((payload.rights & ~VmoRights::ALL) != 0 || (payload.rights & VmoRights::READ) == 0) {
        return status_reply(OzError::InvalidArgument);
    }

    const std::uint16_t vmo_idx = resolve_vmo(payload.vmo_id);
    if (vmo_idx == INVALID_VMO_IDX) {
        return status_reply(OzError::NotFound);
    }
    const VmoObject& vmo = vmos_[vmo_idx];
    const bool is_initrd = (static_cast<VmoKind>(vmo.kind) == VmoKind::ImmutableInitRd);

    if (is_admin) {
        if ((perms & badge::PERM_GRANT_INITRD_VIEW) == 0 || !is_initrd) {
            return status_reply(OzError::PermissionDenied);
        }
    } else if (is_initrd || vmo.owner_domain_slot != caller_domain) {
        return status_reply(OzError::PermissionDenied);
    }

    if (is_initrd && (payload.rights & ~VmoRights::READ) != 0) {
        return status_reply(OzError::PermissionDenied);
    }

    const std::uint16_t target_slot = resolve_domain(payload.target_domain);
    if (target_slot == INVALID_DOMAIN_SLOT) {
        return status_reply(OzError::NotFound);
    }
    if (payload.offset > vmo.size_bytes || payload.size > vmo.size_bytes - payload.offset) {
        return status_reply(OzError::InvalidArgument);
    }

    const std::uint16_t view_idx = find_free_view_slot();
    if (view_idx == INVALID_VIEW_IDX) {
        return status_reply(OzError::OutOfSlots);
    }

    rt::OwnedCPtr subframe_cap{};
    if (is_initrd && vmo.has_sub_frame_right != 0) {
        auto sf_slot = rt::RootCSpace::alloc();
        if (!sf_slot.is_ok()) {
            return status_reply(sf_slot.error());
        }
        subframe_cap = std::move(sf_slot.value());
        const CapRights sf_rights =
            vmo_rights_to_frame_rights(VmoRights::READ, vmo.has_cached_right != 0);
        if (auto r = kproto::frame::derive_subframe(
                vmo.backing_frame_cap.cptr(),
                subframe_cap.cptr(),
                payload.offset / PAGE_SIZE_BYTES,
                payload.size / PAGE_SIZE_BYTES,
                sf_rights);
            !r.is_ok()) {
            return status_reply(r.error());
        }
    }

    VmoView& view = views_[view_idx];
    view = VmoView{};
    view.subframe_cap = std::move(subframe_cap);
    view.generation = next_view_gen();
    view.offset_bytes = payload.offset;
    view.size_bytes = payload.size;
    view.rights = payload.rights;
    view.owner_domain_slot = vmo.owner_domain_slot;
    view.target_domain_slot = target_slot;
    view.active = 1;

    link_view_to_vmo(vmo_idx, view_idx);
    ++active_view_count_;

    const GrantVmoViewResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .reserved = 0,
        .view_id = make_view_id(view.generation, view_idx),
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage VmmServer::handle_revoke_vmo_view(bool is_admin,
                                                    std::uint64_t perms,
                                                    std::uint16_t caller_domain,
                                                    const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<RevokeVmoViewReq>();
    if (!is_view_id(payload.view_id)) {
        return status_reply(OzError::InvalidArgument);
    }
    const std::uint16_t view_idx = resolve_view(payload.view_id);
    if (view_idx == INVALID_VIEW_IDX) {
        return status_reply(OzError::NotFound);
    }
    const VmoView& view = views_[view_idx];
    const VmoObject& owner_vmo = vmos_[view.vmo_idx];
    const bool is_initrd = (static_cast<VmoKind>(owner_vmo.kind) == VmoKind::ImmutableInitRd);

    if (is_admin) {
        if ((perms & badge::PERM_GRANT_INITRD_VIEW) == 0 || !is_initrd) {
            return status_reply(OzError::PermissionDenied);
        }
    } else if (is_initrd || view.owner_domain_slot != caller_domain) {
        return status_reply(OzError::PermissionDenied);
    }

    destroy_view_internal(view_idx);
    return status_reply(OzError::Success);
}

ipc::ReplyMessage VmmServer::handle_query_vmo_info(bool is_admin,
                                                   std::uint64_t perms,
                                                   std::uint16_t caller_domain,
                                                   const ipc::IncomingMessage& req) const noexcept {
    const auto payload = req.unpack<QueryVmoInfoReq>();
    if (is_view_id(payload.vmo_id)) {
        const std::uint16_t view_idx = resolve_view(payload.vmo_id);
        if (view_idx == INVALID_VIEW_IDX) {
            return status_reply(OzError::NotFound);
        }
        const VmoView& view = views_[view_idx];
        const VmoObject& vmo = vmos_[view.vmo_idx];
        const bool is_initrd = (static_cast<VmoKind>(vmo.kind) == VmoKind::ImmutableInitRd);
        if (is_admin) {
            if ((perms & badge::PERM_QUERY_STATS) == 0 &&
                ((perms & badge::PERM_GRANT_INITRD_VIEW) == 0 || !is_initrd)) {
                return status_reply(OzError::PermissionDenied);
            }
        } else if (view.target_domain_slot != caller_domain &&
                   view.owner_domain_slot != caller_domain) {
            return status_reply(OzError::PermissionDenied);
        }
        const QueryVmoInfoResp resp{
            .status = static_cast<std::int32_t>(OzError::Success),
            .kind = vmo.kind,
            .rights = view.rights,
            .mapping_count = view.mapping_count,
            .view_count = 0,
            .reserved = 0,
            .size_bytes = view.size_bytes,
        };
        return ipc::ReplyMessage::from_payload(resp);
    }

    if (!is_vmo_id(payload.vmo_id)) {
        return status_reply(OzError::InvalidArgument);
    }
    const std::uint16_t vmo_idx = resolve_vmo(payload.vmo_id);
    if (vmo_idx == INVALID_VMO_IDX) {
        return status_reply(OzError::NotFound);
    }
    const VmoObject& vmo = vmos_[vmo_idx];
    const bool is_initrd = (static_cast<VmoKind>(vmo.kind) == VmoKind::ImmutableInitRd);
    if (is_admin) {
        if ((perms & badge::PERM_QUERY_STATS) == 0 &&
            ((perms & badge::PERM_GRANT_INITRD_VIEW) == 0 || !is_initrd)) {
            return status_reply(OzError::PermissionDenied);
        }
    } else if (vmo.owner_domain_slot != caller_domain) {
        return status_reply(OzError::PermissionDenied);
    }

    const QueryVmoInfoResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .kind = vmo.kind,
        .rights = is_initrd ? VmoRights::READ : VmoRights::ALL,
        .mapping_count = vmo.mapping_count,
        .view_count = vmo.view_count,
        .reserved = 0,
        .size_bytes = vmo.size_bytes,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage VmmServer::handle_request(ipc::IncomingMessage& req) noexcept {
    pending_rollback_ = PendingRollback{};
    const auto op = static_cast<Op>(req.data[0] & 0xFFFFFFFFULL);

    const bool is_domain_ep = badge::is_domain_vm_badge(req.badge);
    bool admin_valid = false;
    const std::uint64_t admin_perms =
        is_domain_ep ? 0ULL : badge::effective_admin_perms(req.badge, admin_valid);

    std::uint16_t caller_domain = INVALID_DOMAIN_SLOT;
    if (is_domain_ep) {
        caller_domain = resolve_domain(badge::extract_domain_id(req.badge));
        if (caller_domain == INVALID_DOMAIN_SLOT) {
            return status_reply(OzError::NotFound);
        }
    } else if (!admin_valid) {
        return status_reply(OzError::PermissionDenied);
    }

    switch (op) {
        case Op::CreateDomain:
            return is_domain_ep ? status_reply(OzError::PermissionDenied)
                                : handle_create_domain(admin_perms, req);
        case Op::RegisterInitRdVmo:
            return is_domain_ep ? status_reply(OzError::PermissionDenied)
                                : handle_register_initrd(admin_perms, req);
        case Op::AdoptVSpace:
            return is_domain_ep ? status_reply(OzError::PermissionDenied)
                                : handle_adopt_vspace(admin_perms, req);
        case Op::QueryStats:
            return is_domain_ep ? status_reply(OzError::PermissionDenied)
                                : handle_query_stats(admin_perms);
        case Op::QueryInitRdInfo:
            return is_domain_ep ? status_reply(OzError::PermissionDenied)
                                : handle_query_initrd_info(admin_perms);
        case Op::QueryDomainStats:
            return handle_query_domain_stats(!is_domain_ep, admin_perms, caller_domain, req);
        case Op::GrantVmoView:
            return handle_grant_vmo_view(!is_domain_ep, admin_perms, caller_domain, req);
        case Op::RevokeVmoView:
            return handle_revoke_vmo_view(!is_domain_ep, admin_perms, caller_domain, req);
        case Op::QueryVmoInfo:
            return handle_query_vmo_info(!is_domain_ep, admin_perms, caller_domain, req);
        case Op::CreateVmo:
            return is_domain_ep ? handle_create_vmo(caller_domain, req)
                                : status_reply(OzError::PermissionDenied);
        case Op::DestroyVmo:
            return is_domain_ep ? handle_destroy_vmo(caller_domain, req)
                                : status_reply(OzError::PermissionDenied);
        case Op::CreateVSpace:
            return is_domain_ep ? handle_create_vspace(caller_domain)
                                : status_reply(OzError::PermissionDenied);
        case Op::DestroyVSpace:
            return is_domain_ep ? handle_destroy_vspace(caller_domain, req)
                                : status_reply(OzError::PermissionDenied);
        case Op::MapVmo:
            return is_domain_ep ? handle_map_vmo(caller_domain, req)
                                : status_reply(OzError::PermissionDenied);
        case Op::UnmapRange:
            return is_domain_ep ? handle_unmap_range(caller_domain, req)
                                : status_reply(OzError::PermissionDenied);
        default:
            return status_reply(OzError::InvalidArgument);
    }
}

sys::Message VmmServer::handle_reply_error(OzError err,
                                           const sys::Message& /*failed*/) noexcept {
    const PendingRollback rb = pending_rollback_;
    pending_rollback_ = PendingRollback{};

    if (rb.kind == RollbackKind::CreatedDomain && rb.domain_slot < MAX_DOMAINS) {
        rollback_created_domain(rb.domain_slot);
    } else if (rb.kind == RollbackKind::CreatedVSpace &&
               rb.domain_slot < MAX_DOMAINS &&
               rb.vspace_idx < MAX_VSPACES) {
        rollback_created_vspace(rb.domain_slot, rb.vspace_idx);
    }

    const StatusResp resp{
        .status = static_cast<std::int32_t>(err),
        .reserved = 0,
    };
    return ipc::pack(resp);
}

} // namespace oz::vmm
