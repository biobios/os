#pragma once

#include "pool.hpp"
#include <oz/ipc/ipc.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <cstdint>

namespace oz::memman {

struct DomainBucket {
    rt::OwnedCPtr alloc_ep_parent{};
    std::uint64_t generation{0};
    std::uint64_t quota_bytes{0};
    std::uint64_t used_bytes{0};
    std::uint32_t chunk_count{0};
    std::uint16_t chunk_head{INVALID_CHUNK_IDX};
    std::uint8_t state{static_cast<std::uint8_t>(DomainState::Free)};
    std::uint8_t pad{0};
};
static_assert(sizeof(DomainBucket) == 40);

class DomainManager {
public:
    DomainManager(sys::CPtr ctrl_ep, RamPool* pool) noexcept
        : ctrl_ep_(ctrl_ep), pool_(pool) {}

    DomainManager(const DomainManager&) = delete;
    DomainManager& operator=(const DomainManager&) = delete;

    [[nodiscard]] ipc::ReplyMessage handle_request(ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] sys::Message handle_reply_error(OzError err, const sys::Message& failed) noexcept;

private:
    enum class RollbackKind : std::uint8_t {
        None = 0,
        CreatedDomain = 1,
        AllocatedChunk = 2,
    };

    struct PendingRollback {
        RollbackKind kind{RollbackKind::None};
        std::uint8_t pad{0};
        std::uint16_t domain_slot{INVALID_DOMAIN_SLOT};
        std::uint16_t chunk_idx{INVALID_CHUNK_IDX};
    };

    [[nodiscard]] std::uint64_t next_domain_gen() noexcept;
    [[nodiscard]] std::uint16_t find_free_domain_slot() const noexcept;
    [[nodiscard]] std::uint16_t resolve_active_domain(std::uint64_t domain_id) const noexcept;
    void link_chunk(std::uint16_t domain_slot, std::uint16_t chunk_idx) noexcept;
    void unlink_chunk(std::uint16_t domain_slot, std::uint16_t chunk_idx) noexcept;
    void destroy_domain_bucket(std::uint16_t domain_slot) noexcept;

    [[nodiscard]] ipc::ReplyMessage handle_create_domain(std::uint64_t perms,
                                                         const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_update_quota(std::uint64_t perms,
                                                        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_reclaim_domain(std::uint64_t perms,
                                                          const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_query_pool_stats(std::uint64_t perms) const noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_query_domain_stats(std::uint64_t perms,
                                                              const ipc::IncomingMessage& req) const noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_alloc_chunk(std::uint16_t domain_slot,
                                                       const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_release_chunk(std::uint16_t domain_slot,
                                                         const ipc::IncomingMessage& req) noexcept;

    sys::CPtr ctrl_ep_{sys::CPTR_NULL};
    RamPool* pool_{nullptr};
    DomainBucket domains_[MAX_DOMAINS]{};
    std::uint64_t next_domain_gen_{1};
    std::uint32_t active_domain_count_{0};
    PendingRollback pending_rollback_{};
};

} // namespace oz::memman
