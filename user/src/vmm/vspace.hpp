#pragma once

#include "chunk_pool.hpp"
#include <oz/Result.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <oz/vmm/protocol.hpp>
#include <cstdint>

namespace oz::vmm {

inline constexpr std::uint16_t INVALID_VSPACE_IDX = 0xFFFFU;
inline constexpr std::uint16_t INVALID_PT_IDX = 0xFFFFU;
inline constexpr std::uint16_t INVALID_VMA_IDX = 0xFFFFU;

struct PtNode {
    rt::OwnedCPtr cap{};
    std::uint64_t va_prefix{0};
    std::uint16_t vspace_idx{INVALID_VSPACE_IDX};
    std::uint16_t chunk_idx{INVALID_CHUNK_IDX};
    std::uint16_t parent_pt_idx{INVALID_PT_IDX};
    std::uint16_t parent_entry_idx{0};
    std::uint16_t prev_in_vspace{INVALID_PT_IDX};
    std::uint16_t next_in_vspace{INVALID_PT_IDX};
    std::uint16_t entry_count{0};
    std::uint8_t level{0};
    std::uint8_t active{0};
};
static_assert(sizeof(PtNode) == 32);

struct VSpaceObject {
    rt::OwnedCPtr root_pt_cap{};
    std::uint64_t generation{0};
    std::uint16_t owner_domain_slot{INVALID_DOMAIN_SLOT};
    std::uint16_t root_chunk_idx{INVALID_CHUNK_IDX};
    std::uint16_t pt_head{INVALID_PT_IDX};
    std::uint16_t vma_head{INVALID_VMA_IDX};
    std::uint16_t domain_prev{INVALID_VSPACE_IDX};
    std::uint16_t domain_next{INVALID_VSPACE_IDX};
    std::uint16_t pt_count{0};
    std::uint8_t active{0};
    std::uint8_t is_adopted{0};
};
static_assert(sizeof(VSpaceObject) == 32);

class VSpaceTable {
public:
    VSpaceTable() noexcept = default;
    VSpaceTable(const VSpaceTable&) = delete;
    VSpaceTable& operator=(const VSpaceTable&) = delete;

    [[nodiscard]] Result<std::uint16_t> create_vspace(std::uint16_t domain_slot,
                                                      std::uint16_t& domain_chunk_head,
                                                      std::uint16_t& domain_chunk_count,
                                                      sys::CPtr memman_alloc_ep,
                                                      DomainChunkPool& chunk_pool,
                                                      rt::OwnedCPtr& out_bind_cap) noexcept;
    [[nodiscard]] Result<std::uint16_t> adopt_vspace(std::uint16_t domain_slot,
                                                     rt::OwnedCPtr root_pt_cap) noexcept;
    void destroy_vspace(std::uint16_t vspace_idx, DomainChunkPool& chunk_pool) noexcept;

    [[nodiscard]] Result<void> map_page(std::uint16_t vspace_idx,
                                        std::uint16_t domain_slot,
                                        std::uint16_t& domain_chunk_head,
                                        std::uint16_t& domain_chunk_count,
                                        sys::CPtr memman_alloc_ep,
                                        DomainChunkPool& chunk_pool,
                                        std::uint64_t vaddr,
                                        sys::CPtr frame_cptr,
                                        std::uint64_t page_offset,
                                        std::uint64_t hw_flags) noexcept;
    void unmap_page(std::uint16_t vspace_idx,
                    DomainChunkPool& chunk_pool,
                    std::uint64_t vaddr) noexcept;

    [[nodiscard]] std::uint16_t resolve(std::uint64_t vspace_id) const noexcept;
    [[nodiscard]] std::uint64_t id_of(std::uint16_t vspace_idx) const noexcept;
    [[nodiscard]] VSpaceObject& at(std::uint16_t idx) noexcept { return vspaces_[idx]; }
    [[nodiscard]] const VSpaceObject& at(std::uint16_t idx) const noexcept { return vspaces_[idx]; }
    [[nodiscard]] std::uint32_t active_vspace_count() const noexcept {
        return active_vspace_count_;
    }
    [[nodiscard]] std::uint32_t active_pt_count() const noexcept {
        return active_pt_count_;
    }

private:
    [[nodiscard]] std::uint64_t next_gen() noexcept;
    [[nodiscard]] std::uint16_t find_free_vspace_slot() const noexcept;
    [[nodiscard]] std::uint16_t find_free_pt_slot() const noexcept;
    [[nodiscard]] std::uint16_t find_pt(std::uint16_t vspace_idx,
                                        std::uint8_t level,
                                        std::uint64_t va_prefix) const noexcept;
    void link_pt(std::uint16_t vspace_idx, std::uint16_t pt_idx) noexcept;
    void unlink_pt(std::uint16_t vspace_idx, std::uint16_t pt_idx) noexcept;
    [[nodiscard]] Result<std::uint16_t> ensure_level(std::uint16_t vspace_idx,
                                                     std::uint16_t domain_slot,
                                                     std::uint16_t& domain_chunk_head,
                                                     std::uint16_t& domain_chunk_count,
                                                     sys::CPtr memman_alloc_ep,
                                                     DomainChunkPool& chunk_pool,
                                                     std::uint8_t level,
                                                     std::uint64_t va_prefix,
                                                     std::uint16_t parent_pt_idx,
                                                     std::uint16_t parent_entry_idx) noexcept;
    [[nodiscard]] Result<std::uint16_t> ensure_l1(std::uint16_t vspace_idx,
                                                  std::uint16_t domain_slot,
                                                  std::uint16_t& domain_chunk_head,
                                                  std::uint16_t& domain_chunk_count,
                                                  sys::CPtr memman_alloc_ep,
                                                  DomainChunkPool& chunk_pool,
                                                  std::uint64_t vaddr) noexcept;
    void prune_if_empty(std::uint16_t vspace_idx,
                        std::uint16_t pt_idx,
                        DomainChunkPool& chunk_pool) noexcept;
    void sweep_level(std::uint16_t vspace_idx,
                     std::uint8_t level,
                     DomainChunkPool& chunk_pool) noexcept;

    VSpaceObject vspaces_[MAX_VSPACES]{};
    PtNode pts_[MAX_PT_NODES]{};
    std::uint64_t next_gen_{1};
    std::uint32_t active_vspace_count_{0};
    std::uint32_t active_pt_count_{0};
};

} // namespace oz::vmm
