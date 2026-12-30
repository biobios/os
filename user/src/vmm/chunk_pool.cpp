#include "chunk_pool.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/vspace.hpp>
#include <oz/rt/root_cspace.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

namespace oz::vmm {

sys::CPtr RamChunk::frame_cptr(std::uint16_t frame_idx) const noexcept {
    if (frame_cnode.is_null() || frame_idx >= CHUNK_PAGES) {
        return sys::CPTR_NULL;
    }
    return sys::CPtr{compose_cptr(
        frame_cnode.cptr().raw,
        static_cast<std::uint64_t>(frame_idx),
        FRAME_CNODE_BITS,
        rt::RootCSpace::root_size_bits())};
}

bool ScratchZeroer::init(sys::CPtr self_vspace,
                         sys::CPtr self_ram,
                         sys::CPtr self_alloc_ep) noexcept {
    if (self_vspace.is_null()) {
        return false;
    }
    if (self_ram.is_null() && self_alloc_ep.is_null()) {
        return false;
    }
    self_vspace_ = self_vspace;
    self_ram_ = self_ram;
    self_alloc_ep_ = self_alloc_ep;

    if (self_ram_.is_valid()) {
        return init_tables(self_ram_).is_ok();
    }
    // Defer memman::AllocChunk until first zero_frame() so oz_main enters ServerLoop without IPC.
    return true;
}

Result<void> ScratchZeroer::init_tables(sys::CPtr ram) noexcept {
    auto s3 = rt::RootCSpace::alloc();
    auto s2 = rt::RootCSpace::alloc();
    auto s1 = rt::RootCSpace::alloc();
    if (!s3.is_ok() || !s2.is_ok() || !s1.is_ok()) {
        return OzError::OutOfSlots;
    }

    rt::OwnedCPtr l3 = std::move(s3.value());
    rt::OwnedCPtr l2 = std::move(s2.value());
    rt::OwnedCPtr l1 = std::move(s1.value());

    if (auto r = kproto::ram::retype(ram, CapType::PageTable, 3, l3.cptr()); !r.is_ok()) {
        return r.error();
    }
    if (auto r = kproto::ram::retype(ram, CapType::PageTable, 2, l2.cptr()); !r.is_ok()) {
        return r.error();
    }
    if (auto r = kproto::ram::retype(ram, CapType::PageTable, 1, l1.cptr()); !r.is_ok()) {
        return r.error();
    }

    constexpr std::uint64_t PML4_IDX = (SCRATCH_VADDR >> 39) & 0x1FFULL;
    constexpr std::uint64_t PDPT_IDX = (SCRATCH_VADDR >> 30) & 0x1FFULL;
    constexpr std::uint64_t PD_IDX = (SCRATCH_VADDR >> 21) & 0x1FFULL;

    if (auto r = kproto::vspace::map_table(self_vspace_, PML4_IDX, l3.cptr()); !r.is_ok()) {
        return r.error();
    }
    if (auto r = kproto::vspace::map_table(l3.cptr(), PDPT_IDX, l2.cptr()); !r.is_ok()) {
        (void)kproto::vspace::unmap(self_vspace_, PML4_IDX);
        return r.error();
    }
    if (auto r = kproto::vspace::map_table(l2.cptr(), PD_IDX, l1.cptr()); !r.is_ok()) {
        (void)kproto::vspace::unmap(l3.cptr(), PDPT_IDX);
        (void)kproto::vspace::unmap(self_vspace_, PML4_IDX);
        return r.error();
    }

    l3_ = std::move(l3);
    l2_ = std::move(l2);
    l1_ = std::move(l1);
    ready_ = 1;
    return {};
}

Result<void> ScratchZeroer::ensure_ready() noexcept {
    if (ready_ != 0) {
        return {};
    }
    if (self_ram_.is_valid()) {
        return init_tables(self_ram_);
    }
    if (self_alloc_ep_.is_null()) {
        return OzError::OutOfMemory;
    }

    auto chunk_res = memman::client::alloc_chunk(self_alloc_ep_, CHUNK_SIZE_BYTES);
    if (!chunk_res.is_ok()) {
        return chunk_res.error();
    }
    auto tbl_res = init_tables(chunk_res.value().ram_cap.cptr());
    if (!tbl_res.is_ok()) {
        (void)memman::client::release_chunk(self_alloc_ep_, chunk_res.value().chunk_token);
        return tbl_res.error();
    }
    owned_self_token_ = chunk_res.value().chunk_token;
    owned_self_ram_ = std::move(chunk_res.value().ram_cap);
    return {};
}

Result<void> ScratchZeroer::zero_frame(sys::CPtr frame_cptr) noexcept {
    if (frame_cptr.is_null()) {
        return OzError::InvalidCptr;
    }
    if (auto r = ensure_ready(); !r.is_ok()) {
        return r.error();
    }

    constexpr std::uint64_t PT_IDX = (SCRATCH_VADDR >> 12) & 0x1FFULL;
    if (auto r = kproto::vspace::map_frame(
            l1_.cptr(), PT_IDX, frame_cptr, MapFrameFlags::WRITABLE, 0);
        !r.is_ok()) {
        return r.error();
    }

    std::memset(reinterpret_cast<void*>(SCRATCH_VADDR), 0, static_cast<std::size_t>(PAGE_SIZE_BYTES));
    __asm__ volatile("" ::: "memory");

    if (auto r = kproto::vspace::unmap(l1_.cptr(), PT_IDX); !r.is_ok()) {
        return r.error();
    }
    return {};
}

std::uint16_t DomainChunkPool::find_free_chunk_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_CHUNKS; ++i) {
        if (chunks_[i].active == 0) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_CHUNK_IDX;
}

Result<std::uint16_t> DomainChunkPool::grow_chunk(std::uint16_t domain_slot,
                                                  std::uint16_t& domain_chunk_head,
                                                  std::uint16_t& domain_chunk_count,
                                                  sys::CPtr memman_alloc_ep) noexcept {
    const std::uint16_t idx = find_free_chunk_slot();
    if (idx == INVALID_CHUNK_IDX) {
        return OzError::OutOfSlots;
    }

    auto chunk_res = memman::client::alloc_chunk(memman_alloc_ep, CHUNK_SIZE_BYTES);
    if (!chunk_res.is_ok()) {
        return chunk_res.error();
    }

    RamChunk& chunk = chunks_[idx];
    chunk = RamChunk{};
    chunk.ram_cap = std::move(chunk_res.value().ram_cap);
    chunk.chunk_token = chunk_res.value().chunk_token;
    chunk.owner_domain_slot = domain_slot;
    chunk.domain_prev = INVALID_CHUNK_IDX;
    chunk.domain_next = domain_chunk_head;
    chunk.active = 1;

    if (domain_chunk_head != INVALID_CHUNK_IDX) {
        chunks_[domain_chunk_head].domain_prev = idx;
    }
    domain_chunk_head = idx;
    ++domain_chunk_count;
    ++active_chunk_count_;
    return idx;
}

void DomainChunkPool::release_empty_chunk(std::uint16_t chunk_idx,
                                          std::uint16_t& domain_chunk_head,
                                          std::uint16_t& domain_chunk_count,
                                          sys::CPtr memman_alloc_ep) noexcept {
    RamChunk& chunk = chunks_[chunk_idx];
    const std::uint16_t prev = chunk.domain_prev;
    const std::uint16_t next = chunk.domain_next;
    if (prev != INVALID_CHUNK_IDX) {
        chunks_[prev].domain_next = next;
    } else if (domain_chunk_head == chunk_idx) {
        domain_chunk_head = next;
    }
    if (next != INVALID_CHUNK_IDX) {
        chunks_[next].domain_prev = prev;
    }
    if (domain_chunk_count > 0) {
        --domain_chunk_count;
    }
    if (active_chunk_count_ > 0) {
        --active_chunk_count_;
    }

    const std::uint64_t token = chunk.chunk_token;
    chunk.frame_cnode.reset();
    chunk.ram_cap.reset();
    chunk = RamChunk{};
    if (memman_alloc_ep.is_valid() && token != memman::INVALID_CHUNK_TOKEN) {
        (void)memman::client::release_chunk(memman_alloc_ep, token);
    }
}

Result<void> DomainChunkPool::ensure_frame_cnode(RamChunk& chunk) noexcept {
    if (chunk.frame_cnode.is_valid()) {
        return {};
    }
    auto slot_res = rt::RootCSpace::alloc();
    if (!slot_res.is_ok()) {
        return slot_res.error();
    }
    rt::OwnedCPtr cnode = std::move(slot_res.value());
    if (auto r = kproto::ram::retype(
            chunk.ram_cap.cptr(), CapType::CNode, FRAME_CNODE_BITS, cnode.cptr());
        !r.is_ok()) {
        return r.error();
    }
    chunk.frame_cnode = std::move(cnode);
    return {};
}

Result<std::uint16_t> DomainChunkPool::try_retype_new_frame(RamChunk& chunk) noexcept {
    if (chunk.retyped_count >= CHUNK_PAGES) {
        return OzError::OutOfMemory;
    }
    if (auto r = ensure_frame_cnode(chunk); !r.is_ok()) {
        return r.error();
    }
    const std::uint16_t frame_idx = chunk.retyped_count;
    const sys::CPtr dest = chunk.frame_cptr(frame_idx);
    if (dest.is_null()) {
        return OzError::InvalidCptr;
    }
    // Kernel alloc_back_pages_reserved zeroes newly retyped Frame memory.
    if (auto r = kproto::ram::retype(chunk.ram_cap.cptr(), CapType::Frame, 1, dest);
        !r.is_ok()) {
        return r.error();
    }
    ++chunk.retyped_count;
    ++chunk.in_use_frames;
    return frame_idx;
}

Result<FrameRef> DomainChunkPool::alloc_frame(std::uint16_t domain_slot,
                                              std::uint16_t& domain_chunk_head,
                                              std::uint16_t& domain_chunk_count,
                                              sys::CPtr memman_alloc_ep,
                                              ScratchZeroer& zeroer) noexcept {
    // Pass 1: reuse a previously freed 4 KiB frame from this domain's chunk bitmap.
    for (std::uint16_t cur = domain_chunk_head; cur != INVALID_CHUNK_IDX; cur = chunks_[cur].domain_next) {
        RamChunk& chunk = chunks_[cur];
        for (std::size_t w = 0; w < FRAME_BITMAP_WORDS; ++w) {
            const std::uint64_t word = chunk.free_bitmap[w];
            if (word == 0) {
                continue;
            }
            const int bit = __builtin_ctzll(word);
            const auto frame_idx = static_cast<std::uint16_t>((w * 64ULL) + static_cast<std::size_t>(bit));
            const std::uint64_t mask = std::uint64_t{1} << bit;
            chunk.free_bitmap[w] &= ~mask;

            if (auto zr = zeroer.zero_frame(chunk.frame_cptr(frame_idx)); !zr.is_ok()) {
                chunk.free_bitmap[w] |= mask;
                return zr.error();
            }
            ++chunk.in_use_frames;
            return FrameRef{.chunk_idx = cur, .frame_idx = frame_idx};
        }
    }

    // Pass 2: lazily retype a fresh 4 KiB frame from an existing domain chunk.
    for (std::uint16_t cur = domain_chunk_head; cur != INVALID_CHUNK_IDX; cur = chunks_[cur].domain_next) {
        RamChunk& chunk = chunks_[cur];
        if (chunk.retyped_count >= CHUNK_PAGES) {
            continue;
        }
        auto res = try_retype_new_frame(chunk);
        if (res.is_ok()) {
            return FrameRef{.chunk_idx = cur, .frame_idx = res.value()};
        }
        if (res.error() != OzError::OutOfMemory) {
            return res.error();
        }
    }

    // Pass 3: acquire a new 2 MiB RamObject chunk from memman for this domain.
    auto grow_res = grow_chunk(domain_slot, domain_chunk_head, domain_chunk_count, memman_alloc_ep);
    if (!grow_res.is_ok()) {
        return grow_res.error();
    }
    const std::uint16_t new_idx = grow_res.value();
    auto frame_res = try_retype_new_frame(chunks_[new_idx]);
    if (!frame_res.is_ok()) {
        release_empty_chunk(new_idx, domain_chunk_head, domain_chunk_count, memman_alloc_ep);
        return frame_res.error();
    }
    return FrameRef{.chunk_idx = new_idx, .frame_idx = frame_res.value()};
}

void DomainChunkPool::free_frame(FrameRef ref) noexcept {
    if (!ref.is_valid() || ref.chunk_idx >= MAX_CHUNKS) {
        return;
    }
    RamChunk& chunk = chunks_[ref.chunk_idx];
    if (chunk.active == 0 || ref.frame_idx >= chunk.retyped_count) {
        return;
    }
    const std::size_t word_idx = static_cast<std::size_t>(ref.frame_idx) / 64ULL;
    const std::uint64_t mask = std::uint64_t{1} << (ref.frame_idx % 64U);
    if ((chunk.free_bitmap[word_idx] & mask) != 0) {
        return;
    }
    chunk.free_bitmap[word_idx] |= mask;
    if (chunk.in_use_frames > 0) {
        --chunk.in_use_frames;
    }
}

Result<void> DomainChunkPool::alloc_pagetable(std::uint16_t domain_slot,
                                              std::uint16_t& domain_chunk_head,
                                              std::uint16_t& domain_chunk_count,
                                              sys::CPtr memman_alloc_ep,
                                              std::uint8_t level,
                                              rt::OwnedCPtr& out_cap,
                                              std::uint16_t& out_chunk_idx) noexcept {
    if (level < 1 || level > 4) {
        return OzError::InvalidArgument;
    }
    const CapType target_type = (level == 4) ? CapType::VSpace : CapType::PageTable;

    auto slot_res = rt::RootCSpace::alloc();
    if (!slot_res.is_ok()) {
        return slot_res.error();
    }
    rt::OwnedCPtr pt_cap = std::move(slot_res.value());

    // Pass 1: retype directly from existing chunks' un-retyped RamObject region.
    for (std::uint16_t cur = domain_chunk_head; cur != INVALID_CHUNK_IDX; cur = chunks_[cur].domain_next) {
        RamChunk& chunk = chunks_[cur];
        auto r = kproto::ram::retype(chunk.ram_cap.cptr(), target_type, level, pt_cap.cptr());
        if (r.is_ok()) {
            ++chunk.pt_count;
            out_cap = std::move(pt_cap);
            out_chunk_idx = cur;
            return {};
        }
        if (r.error() != OzError::OutOfMemory) {
            return r.error();
        }
    }

    // Pass 2: grow a new 2 MiB chunk from memman and retype there.
    auto grow_res = grow_chunk(domain_slot, domain_chunk_head, domain_chunk_count, memman_alloc_ep);
    if (!grow_res.is_ok() && grow_res.error() == OzError::OutOfMemory) {
        // If all existing chunks are exhausted by retired frames (e.g. quota reached),
        // return one completely idle chunk to memman so it is Revoke+Reset for PT use.
        for (std::uint16_t cur = domain_chunk_head;
             cur != INVALID_CHUNK_IDX;
             cur = chunks_[cur].domain_next) {
            const RamChunk& chunk = chunks_[cur];
            if (chunk.in_use_frames == 0 && chunk.pt_count == 0 && chunk.retyped_count > 0) {
                release_empty_chunk(cur, domain_chunk_head, domain_chunk_count, memman_alloc_ep);
                grow_res = grow_chunk(domain_slot, domain_chunk_head, domain_chunk_count, memman_alloc_ep);
                break;
            }
        }
    }
    if (!grow_res.is_ok()) {
        return grow_res.error();
    }
    const std::uint16_t new_idx = grow_res.value();
    auto r = kproto::ram::retype(chunks_[new_idx].ram_cap.cptr(), target_type, level, pt_cap.cptr());
    if (!r.is_ok()) {
        release_empty_chunk(new_idx, domain_chunk_head, domain_chunk_count, memman_alloc_ep);
        return r.error();
    }
    ++chunks_[new_idx].pt_count;
    out_cap = std::move(pt_cap);
    out_chunk_idx = new_idx;
    return {};
}

void DomainChunkPool::note_pagetable_freed(std::uint16_t chunk_idx) noexcept {
    if (chunk_idx >= MAX_CHUNKS) {
        return;
    }
    RamChunk& chunk = chunks_[chunk_idx];
    if (chunk.active != 0 && chunk.pt_count > 0) {
        --chunk.pt_count;
    }
}

void DomainChunkPool::destroy_domain_chunks(std::uint16_t& domain_chunk_head,
                                            std::uint16_t& domain_chunk_count,
                                            sys::CPtr memman_alloc_ep) noexcept {
    while (domain_chunk_head != INVALID_CHUNK_IDX) {
        release_empty_chunk(domain_chunk_head, domain_chunk_head, domain_chunk_count, memman_alloc_ep);
    }
}

sys::CPtr DomainChunkPool::frame_cptr(FrameRef ref) const noexcept {
    if (!ref.is_valid() || ref.chunk_idx >= MAX_CHUNKS) {
        return sys::CPTR_NULL;
    }
    const RamChunk& chunk = chunks_[ref.chunk_idx];
    if (chunk.active == 0 || ref.frame_idx >= chunk.retyped_count) {
        return sys::CPTR_NULL;
    }
    return chunk.frame_cptr(ref.frame_idx);
}

void DomainChunkPool::accumulate_domain_stats(std::uint16_t domain_chunk_head,
                                              std::uint32_t& out_retyped,
                                              std::uint32_t& out_in_use,
                                              std::uint32_t& out_free) const noexcept {
    out_retyped = 0;
    out_in_use = 0;
    out_free = 0;
    for (std::uint16_t cur = domain_chunk_head; cur != INVALID_CHUNK_IDX; cur = chunks_[cur].domain_next) {
        const RamChunk& chunk = chunks_[cur];
        out_retyped += chunk.retyped_count;
        out_in_use += chunk.in_use_frames;
        if (chunk.retyped_count >= chunk.in_use_frames) {
            out_free += static_cast<std::uint32_t>(chunk.retyped_count - chunk.in_use_frames);
        }
    }
}

} // namespace oz::vmm
