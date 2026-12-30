#pragma once

#include "chunk_pool.hpp"
#include "vspace.hpp"
#include <oz/ipc/ipc.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <oz/vmm/protocol.hpp>
#include <cstdint>

namespace oz::vmm {

inline constexpr std::uint16_t INVALID_VMO_IDX = 0xFFFFU;
inline constexpr std::uint16_t INVALID_BLOCK_IDX = 0xFFFFU;
inline constexpr std::uint16_t INVALID_VIEW_IDX = 0xFFFFU;

struct VmoPageBlock {
    FrameRef refs[VMO_PAGES_PER_BLOCK]{};
    std::uint16_t next_block{INVALID_BLOCK_IDX};
    std::uint8_t active{0};
    std::uint8_t pad{0};
};
static_assert(sizeof(VmoPageBlock) == 132);

struct VmoObject {
    std::uint64_t generation{0};
    std::uint64_t size_bytes{0};
    rt::OwnedCPtr backing_frame_cap{};
    std::uint32_t mapping_count{0};
    std::uint32_t view_count{0};
    std::uint32_t page_count{0};
    std::uint32_t kind{0};
    std::uint16_t owner_domain_slot{INVALID_DOMAIN_SLOT};
    std::uint16_t page_block_head{INVALID_BLOCK_IDX};
    std::uint16_t vma_head{INVALID_VMA_IDX};
    std::uint16_t view_head{INVALID_VIEW_IDX};
    std::uint16_t domain_prev{INVALID_VMO_IDX};
    std::uint16_t domain_next{INVALID_VMO_IDX};
    std::uint8_t active{0};
    std::uint8_t has_sub_frame_right{0};
    std::uint8_t has_cached_right{0};
    std::uint8_t pad{0};
};
static_assert(sizeof(VmoObject) == 56);

struct VmoView {
    rt::OwnedCPtr subframe_cap{};
    std::uint64_t generation{0};
    std::uint64_t offset_bytes{0};
    std::uint64_t size_bytes{0};
    std::uint32_t rights{VmoRights::NONE};
    std::uint32_t mapping_count{0};
    std::uint16_t vmo_idx{INVALID_VMO_IDX};
    std::uint16_t owner_domain_slot{INVALID_DOMAIN_SLOT};
    std::uint16_t target_domain_slot{INVALID_DOMAIN_SLOT};
    std::uint16_t vma_head{INVALID_VMA_IDX};
    std::uint16_t vmo_prev{INVALID_VIEW_IDX};
    std::uint16_t vmo_next{INVALID_VIEW_IDX};
    std::uint8_t active{0};
    std::uint8_t pad[3]{};
};
static_assert(sizeof(VmoView) == 56);

// logical_rights and hw_rights are tracked separately for future CoW handling (Issue 0164).
struct VmaEntry {
    std::uint64_t vaddr{0};
    std::uint64_t size_bytes{0};
    std::uint64_t vmo_offset{0};
    std::uint32_t logical_rights{VmoRights::NONE};
    std::uint32_t hw_rights{VmoRights::NONE};
    std::uint16_t vspace_idx{INVALID_VSPACE_IDX};
    std::uint16_t vmo_idx{INVALID_VMO_IDX};
    std::uint16_t view_idx{INVALID_VIEW_IDX};
    std::uint16_t vspace_prev{INVALID_VMA_IDX};
    std::uint16_t vspace_next{INVALID_VMA_IDX};
    std::uint16_t vmo_prev{INVALID_VMA_IDX};
    std::uint16_t vmo_next{INVALID_VMA_IDX};
    std::uint16_t view_prev{INVALID_VMA_IDX};
    std::uint16_t view_next{INVALID_VMA_IDX};
    std::uint8_t active{0};
    std::uint8_t pad[5]{};
};
static_assert(sizeof(VmaEntry) == 56);

struct DomainVmContext {
    rt::OwnedCPtr memman_alloc_ep{};
    rt::OwnedCPtr vm_ep_parent{};
    std::uint64_t generation{0};
    std::uint16_t chunk_head{INVALID_CHUNK_IDX};
    std::uint16_t vmo_head{INVALID_VMO_IDX};
    std::uint16_t vspace_head{INVALID_VSPACE_IDX};
    std::uint16_t chunk_count{0};
    std::uint16_t vmo_count{0};
    std::uint16_t vspace_count{0};
    std::uint8_t active{0};
    std::uint8_t pad[3]{};
};
static_assert(sizeof(DomainVmContext) == 40);

class VmmServer {
public:
    VmmServer(sys::CPtr ctrl_ep,
              sys::CPtr self_vspace,
              sys::CPtr self_ram,
              sys::CPtr self_alloc_ep) noexcept
        : ctrl_ep_(ctrl_ep),
          self_vspace_(self_vspace),
          self_ram_(self_ram),
          self_alloc_ep_(self_alloc_ep) {}

    VmmServer(const VmmServer&) = delete;
    VmmServer& operator=(const VmmServer&) = delete;

    [[nodiscard]] bool init() noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_request(ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] sys::Message handle_reply_error(OzError err, const sys::Message& failed) noexcept;

private:
    enum class RollbackKind : std::uint8_t {
        None = 0,
        CreatedDomain = 1,
        CreatedVSpace = 2,
    };

    struct PendingRollback {
        RollbackKind kind{RollbackKind::None};
        std::uint8_t pad{0};
        std::uint16_t domain_slot{INVALID_DOMAIN_SLOT};
        std::uint16_t vspace_idx{INVALID_VSPACE_IDX};
        std::uint16_t pad2{0};
    };

    [[nodiscard]] std::uint64_t next_domain_gen() noexcept;
    [[nodiscard]] std::uint64_t next_vmo_gen() noexcept;
    [[nodiscard]] std::uint64_t next_view_gen() noexcept;

    [[nodiscard]] std::uint16_t find_free_domain_slot() const noexcept;
    [[nodiscard]] std::uint16_t find_free_vmo_slot() const noexcept;
    [[nodiscard]] std::uint16_t find_free_block_slot() const noexcept;
    [[nodiscard]] std::uint16_t find_free_view_slot() const noexcept;
    [[nodiscard]] std::uint16_t find_free_vma_slot() const noexcept;

    [[nodiscard]] std::uint16_t resolve_domain(std::uint64_t domain_id) const noexcept;
    [[nodiscard]] std::uint16_t resolve_vmo(std::uint64_t vmo_id) const noexcept;
    [[nodiscard]] std::uint16_t resolve_view(std::uint64_t view_id) const noexcept;

    void link_vmo_to_domain(std::uint16_t domain_slot, std::uint16_t vmo_idx) noexcept;
    void unlink_vmo_from_domain(std::uint16_t domain_slot, std::uint16_t vmo_idx) noexcept;
    void link_vspace_to_domain(std::uint16_t domain_slot, std::uint16_t vs_idx) noexcept;
    void unlink_vspace_from_domain(std::uint16_t domain_slot, std::uint16_t vs_idx) noexcept;
    void link_view_to_vmo(std::uint16_t vmo_idx, std::uint16_t view_idx) noexcept;
    void unlink_view_from_vmo(std::uint16_t vmo_idx, std::uint16_t view_idx) noexcept;

    void link_vma_into_vspace(std::uint16_t vs_idx, std::uint16_t vma_idx) noexcept;
    void unlink_vma_from_vspace(std::uint16_t vs_idx, std::uint16_t vma_idx) noexcept;
    void link_vma_into_vmo(std::uint16_t vmo_idx, std::uint16_t vma_idx) noexcept;
    void unlink_vma_from_vmo(std::uint16_t vmo_idx, std::uint16_t vma_idx) noexcept;
    void link_vma_into_view(std::uint16_t view_idx, std::uint16_t vma_idx) noexcept;
    void unlink_vma_from_view(std::uint16_t view_idx, std::uint16_t vma_idx) noexcept;

    void free_vmo_blocks_and_frames(std::uint16_t vmo_idx) noexcept;
    [[nodiscard]] FrameRef vmo_page_ref(std::uint16_t vmo_idx, std::uint32_t page_idx) const noexcept;
    void unmap_vma_pages(std::uint16_t vs_idx, std::uint64_t start_va, std::uint64_t size_bytes) noexcept;
    void remove_vma_completely(std::uint16_t vma_idx) noexcept;
    void destroy_view_internal(std::uint16_t view_idx) noexcept;
    void rollback_created_domain(std::uint16_t domain_slot) noexcept;
    void rollback_created_vspace(std::uint16_t domain_slot, std::uint16_t vs_idx) noexcept;

    [[nodiscard]] bool has_vspace_overlap(std::uint16_t vs_idx,
                                          std::uint64_t start_va,
                                          std::uint64_t end_va) const noexcept;
    [[nodiscard]] Result<void> map_single_backing_page(std::uint16_t vs_idx,
                                                       std::uint16_t domain_slot,
                                                       const VmoObject& vmo,
                                                       const VmoView* view,
                                                       std::uint64_t cur_va,
                                                       std::uint64_t backing_off_bytes,
                                                       std::uint32_t eff_rights) noexcept;

    [[nodiscard]] ipc::ReplyMessage handle_create_domain(std::uint64_t perms,
                                                         ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_register_initrd(std::uint64_t perms,
                                                           ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_adopt_vspace(std::uint64_t perms,
                                                        ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_query_stats(std::uint64_t perms) const noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_query_domain_stats(bool is_admin,
                                                              std::uint64_t perms,
                                                              std::uint16_t caller_domain,
                                                              const ipc::IncomingMessage& req) const noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_query_initrd_info(std::uint64_t perms) const noexcept;

    [[nodiscard]] ipc::ReplyMessage handle_create_vmo(std::uint16_t domain_slot,
                                                      const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_destroy_vmo(std::uint16_t domain_slot,
                                                       const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_create_vspace(std::uint16_t domain_slot) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_destroy_vspace(std::uint16_t domain_slot,
                                                          const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_map_vmo(std::uint16_t domain_slot,
                                                   const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_unmap_range(std::uint16_t domain_slot,
                                                       const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_grant_vmo_view(bool is_admin,
                                                          std::uint64_t perms,
                                                          std::uint16_t caller_domain,
                                                          const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_revoke_vmo_view(bool is_admin,
                                                           std::uint64_t perms,
                                                           std::uint16_t caller_domain,
                                                           const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_query_vmo_info(bool is_admin,
                                                          std::uint64_t perms,
                                                          std::uint16_t caller_domain,
                                                          const ipc::IncomingMessage& req) const noexcept;

    sys::CPtr ctrl_ep_{sys::CPTR_NULL};
    sys::CPtr self_vspace_{sys::CPTR_NULL};
    sys::CPtr self_ram_{sys::CPTR_NULL};
    sys::CPtr self_alloc_ep_{sys::CPTR_NULL};
    ScratchZeroer zeroer_{};
    DomainChunkPool chunk_pool_{};
    VSpaceTable vspaces_{};

    DomainVmContext domains_[MAX_DOMAINS]{};
    VmoObject vmos_[MAX_VMOS]{};
    VmoPageBlock page_blocks_[MAX_VMO_PAGE_BLOCKS]{};
    VmoView views_[MAX_VIEWS]{};
    VmaEntry vmas_[MAX_VMAS]{};

    std::uint64_t next_domain_gen_{1};
    std::uint64_t next_vmo_gen_{1};
    std::uint64_t next_view_gen_{1};
    std::uint64_t initrd_data_offset_{0};
    std::uint64_t initrd_data_size_{0};
    std::uint32_t active_domain_count_{0};
    std::uint32_t active_vmo_count_{0};
    std::uint32_t active_view_count_{0};
    std::uint32_t active_vma_count_{0};
    std::uint16_t initrd_vmo_idx_{INVALID_VMO_IDX};
    PendingRollback pending_rollback_{};
};

} // namespace oz::vmm
