#pragma once

#include <oz/Result.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <oz/vmm/protocol.hpp>
#include <cstdint>

namespace oz::vmm {

inline constexpr std::uint16_t INVALID_CHUNK_IDX = 0xFFFFU;
inline constexpr std::uint16_t INVALID_DOMAIN_SLOT = 0xFFFFU;
inline constexpr std::uint64_t SCRATCH_VADDR = 0x580000000000ULL;
inline constexpr std::uint8_t FRAME_CNODE_BITS = 9;
inline constexpr std::size_t FRAME_BITMAP_WORDS = CHUNK_PAGES / 64ULL;

struct FrameRef {
    std::uint16_t chunk_idx{INVALID_CHUNK_IDX};
    std::uint16_t frame_idx{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return chunk_idx != INVALID_CHUNK_IDX && frame_idx < CHUNK_PAGES;
    }
};
static_assert(sizeof(FrameRef) == 4);

struct RamChunk {
    rt::OwnedCPtr ram_cap{};
    rt::OwnedCPtr frame_cnode{};
    std::uint64_t chunk_token{memman::INVALID_CHUNK_TOKEN};
    std::uint64_t free_bitmap[FRAME_BITMAP_WORDS]{};
    std::uint16_t owner_domain_slot{INVALID_DOMAIN_SLOT};
    std::uint16_t domain_prev{INVALID_CHUNK_IDX};
    std::uint16_t domain_next{INVALID_CHUNK_IDX};
    std::uint16_t retyped_count{0};
    std::uint16_t in_use_frames{0};
    std::uint16_t pt_count{0};
    std::uint8_t active{0};
    std::uint8_t pad[3]{};

    [[nodiscard]] sys::CPtr frame_cptr(std::uint16_t frame_idx) const noexcept;
};
static_assert(sizeof(RamChunk) == 104);

class ScratchZeroer {
public:
    ScratchZeroer() noexcept = default;
    ScratchZeroer(const ScratchZeroer&) = delete;
    ScratchZeroer& operator=(const ScratchZeroer&) = delete;

    [[nodiscard]] bool init(sys::CPtr self_vspace,
                            sys::CPtr self_ram,
                            sys::CPtr self_alloc_ep) noexcept;
    [[nodiscard]] Result<void> zero_frame(sys::CPtr frame_cptr) noexcept;

private:
    [[nodiscard]] Result<void> init_tables(sys::CPtr ram) noexcept;
    [[nodiscard]] Result<void> ensure_ready() noexcept;

    sys::CPtr self_vspace_{sys::CPTR_NULL};
    sys::CPtr self_ram_{sys::CPTR_NULL};
    sys::CPtr self_alloc_ep_{sys::CPTR_NULL};
    rt::OwnedCPtr owned_self_ram_{};
    std::uint64_t owned_self_token_{memman::INVALID_CHUNK_TOKEN};
    rt::OwnedCPtr l3_{};
    rt::OwnedCPtr l2_{};
    rt::OwnedCPtr l1_{};
    std::uint8_t ready_{0};
    [[maybe_unused]] std::uint8_t pad_[7]{};
};

class DomainChunkPool {
public:
    DomainChunkPool() noexcept = default;
    DomainChunkPool(const DomainChunkPool&) = delete;
    DomainChunkPool& operator=(const DomainChunkPool&) = delete;

    [[nodiscard]] Result<FrameRef> alloc_frame(std::uint16_t domain_slot,
                                               std::uint16_t& domain_chunk_head,
                                               std::uint16_t& domain_chunk_count,
                                               sys::CPtr memman_alloc_ep,
                                               ScratchZeroer& zeroer) noexcept;
    void free_frame(FrameRef ref) noexcept;

    [[nodiscard]] Result<void> alloc_pagetable(std::uint16_t domain_slot,
                                               std::uint16_t& domain_chunk_head,
                                               std::uint16_t& domain_chunk_count,
                                               sys::CPtr memman_alloc_ep,
                                               std::uint8_t level,
                                               rt::OwnedCPtr& out_cap,
                                               std::uint16_t& out_chunk_idx) noexcept;
    void note_pagetable_freed(std::uint16_t chunk_idx) noexcept;

    void destroy_domain_chunks(std::uint16_t& domain_chunk_head,
                               std::uint16_t& domain_chunk_count,
                               sys::CPtr memman_alloc_ep) noexcept;

    [[nodiscard]] sys::CPtr frame_cptr(FrameRef ref) const noexcept;
    [[nodiscard]] std::uint32_t active_chunk_count() const noexcept {
        return active_chunk_count_;
    }
    void accumulate_domain_stats(std::uint16_t domain_chunk_head,
                                 std::uint32_t& out_retyped,
                                 std::uint32_t& out_in_use,
                                 std::uint32_t& out_free) const noexcept;

private:
    [[nodiscard]] std::uint16_t find_free_chunk_slot() const noexcept;
    [[nodiscard]] Result<std::uint16_t> grow_chunk(std::uint16_t domain_slot,
                                                   std::uint16_t& domain_chunk_head,
                                                   std::uint16_t& domain_chunk_count,
                                                   sys::CPtr memman_alloc_ep) noexcept;
    void release_empty_chunk(std::uint16_t chunk_idx,
                             std::uint16_t& domain_chunk_head,
                             std::uint16_t& domain_chunk_count,
                             sys::CPtr memman_alloc_ep) noexcept;
    [[nodiscard]] Result<void> ensure_frame_cnode(RamChunk& chunk) noexcept;
    [[nodiscard]] Result<std::uint16_t> try_retype_new_frame(RamChunk& chunk) noexcept;

    RamChunk chunks_[MAX_CHUNKS]{};
    std::uint32_t active_chunk_count_{0};
    [[maybe_unused]] std::uint32_t pad_{0};
};

} // namespace oz::vmm
