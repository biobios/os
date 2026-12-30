#include "domains.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/ipc.hpp>
#include <oz/rt/root_cspace.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::memman {
namespace {

constexpr std::uint64_t DOMAIN_GEN_MASK = (std::uint64_t{1} << 47) - 1ULL;

[[nodiscard]] constexpr std::uint64_t make_domain_id(std::uint64_t gen,
                                                     std::uint16_t slot) noexcept {
    return ((gen & DOMAIN_GEN_MASK) << 16) | static_cast<std::uint64_t>(slot);
}

[[nodiscard]] ipc::ReplyMessage status_reply(OzError err) noexcept {
    const StatusResp resp{
        .status = static_cast<std::int32_t>(err),
        .reserved = 0,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

[[nodiscard]] ipc::ReplyMessage alloc_error_reply(OzError err,
                                                  AllocFailureDetail detail) noexcept {
    const AllocChunkResp resp{
        .status = static_cast<std::int32_t>(err),
        .detail = static_cast<std::uint32_t>(detail),
        .chunk_token = INVALID_CHUNK_TOKEN,
        .actual_size_bytes = 0,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

} // namespace

std::uint64_t DomainManager::next_domain_gen() noexcept {
    const std::uint64_t gen = next_domain_gen_;
    next_domain_gen_ = (next_domain_gen_ + 1ULL) & DOMAIN_GEN_MASK;
    if (next_domain_gen_ == 0) {
        next_domain_gen_ = 1;
    }
    return gen;
}

std::uint16_t DomainManager::find_free_domain_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_DOMAINS; ++i) {
        if (domains_[i].state == static_cast<std::uint8_t>(DomainState::Free)) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_DOMAIN_SLOT;
}

std::uint16_t DomainManager::resolve_active_domain(std::uint64_t domain_id) const noexcept {
    if (domain_id == INVALID_DOMAIN_ID) {
        return INVALID_DOMAIN_SLOT;
    }
    const std::uint64_t slot = domain_id & 0xFFFFULL;
    const std::uint64_t gen = domain_id >> 16;
    if (slot >= MAX_DOMAINS || gen == 0 || gen > DOMAIN_GEN_MASK) {
        return INVALID_DOMAIN_SLOT;
    }
    const DomainBucket& bucket = domains_[slot];
    if (bucket.state != static_cast<std::uint8_t>(DomainState::Active) ||
        bucket.generation != gen) {
        return INVALID_DOMAIN_SLOT;
    }
    return static_cast<std::uint16_t>(slot);
}

void DomainManager::link_chunk(std::uint16_t domain_slot, std::uint16_t chunk_idx) noexcept {
    DomainBucket& bucket = domains_[domain_slot];
    ChunkEntry& entry = pool_->chunk(chunk_idx);
    entry.owner_domain_slot = domain_slot;
    entry.domain_prev = INVALID_CHUNK_IDX;
    entry.domain_next = bucket.chunk_head;
    if (bucket.chunk_head != INVALID_CHUNK_IDX) {
        pool_->chunk(bucket.chunk_head).domain_prev = chunk_idx;
    }
    bucket.chunk_head = chunk_idx;
    bucket.used_bytes += entry.size_bytes;
    ++bucket.chunk_count;
}

void DomainManager::unlink_chunk(std::uint16_t domain_slot, std::uint16_t chunk_idx) noexcept {
    DomainBucket& bucket = domains_[domain_slot];
    ChunkEntry& entry = pool_->chunk(chunk_idx);
    const std::uint16_t prev = entry.domain_prev;
    const std::uint16_t next = entry.domain_next;
    if (prev != INVALID_CHUNK_IDX) {
        pool_->chunk(prev).domain_next = next;
    } else if (bucket.chunk_head == chunk_idx) {
        bucket.chunk_head = next;
    }
    if (next != INVALID_CHUNK_IDX) {
        pool_->chunk(next).domain_prev = prev;
    }
    entry.domain_prev = INVALID_CHUNK_IDX;
    entry.domain_next = INVALID_CHUNK_IDX;
    entry.owner_domain_slot = INVALID_DOMAIN_SLOT;

    if (bucket.used_bytes >= entry.size_bytes) {
        bucket.used_bytes -= entry.size_bytes;
    } else {
        bucket.used_bytes = 0;
    }
    if (bucket.chunk_count > 0) {
        --bucket.chunk_count;
    }
}

void DomainManager::destroy_domain_bucket(std::uint16_t domain_slot) noexcept {
    DomainBucket& bucket = domains_[domain_slot];
    bucket.state = static_cast<std::uint8_t>(DomainState::Reclaiming);

    if (bucket.alloc_ep_parent.is_valid()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, bucket.alloc_ep_parent.cptr());
        bucket.alloc_ep_parent.reset();
    }

    while (bucket.chunk_head != INVALID_CHUNK_IDX) {
        const std::uint16_t chunk_idx = bucket.chunk_head;
        unlink_chunk(domain_slot, chunk_idx);
        (void)pool_->reclaim_chunk(chunk_idx);
    }

    bucket.generation = 0;
    bucket.quota_bytes = 0;
    bucket.used_bytes = 0;
    bucket.chunk_count = 0;
    bucket.chunk_head = INVALID_CHUNK_IDX;
    bucket.state = static_cast<std::uint8_t>(DomainState::Free);
    if (active_domain_count_ > 0) {
        --active_domain_count_;
    }
}

ipc::ReplyMessage DomainManager::handle_create_domain(std::uint64_t perms,
                                                      const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_CREATE_DOMAIN) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<CreateDomainReq>();
    std::uint64_t effective_quota = 0;
    if (!align_up_chunk(payload.quota_bytes, effective_quota)) {
        return status_reply(OzError::InvalidArgument);
    }

    const std::uint16_t slot = find_free_domain_slot();
    if (slot == INVALID_DOMAIN_SLOT) {
        return status_reply(OzError::OutOfSlots);
    }

    auto parent_slot = rt::RootCSpace::alloc();
    if (!parent_slot.is_ok()) {
        return status_reply(parent_slot.error());
    }
    auto client_slot = rt::RootCSpace::alloc();
    if (!client_slot.is_ok()) {
        return status_reply(client_slot.error());
    }
    rt::OwnedCPtr parent_ep = std::move(parent_slot.value());
    rt::OwnedCPtr client_ep = std::move(client_slot.value());

    const std::uint64_t gen = next_domain_gen();
    const std::uint64_t domain_id = make_domain_id(gen, slot);
    const std::uint64_t ep_badge = badge::make_domain_alloc_badge(domain_id);

    if (auto res = kproto::ipc::create_send_endpoint(
            ctrl_ep_, parent_ep.cptr(), DOMAIN_ALLOC_EP_PARENT_RIGHTS, ep_badge);
        !res.is_ok()) {
        return status_reply(res.error());
    }
    if (auto res = kproto::cnode::copy(
            sys::CPTR_ROOT, client_ep.cptr(), parent_ep.cptr(), DOMAIN_ALLOC_EP_CLIENT_RIGHTS);
        !res.is_ok()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, parent_ep.cptr());
        return status_reply(res.error());
    }

    DomainBucket& bucket = domains_[slot];
    bucket.alloc_ep_parent = std::move(parent_ep);
    bucket.generation = gen;
    bucket.quota_bytes = effective_quota;
    bucket.used_bytes = 0;
    bucket.chunk_count = 0;
    bucket.chunk_head = INVALID_CHUNK_IDX;
    bucket.state = static_cast<std::uint8_t>(DomainState::Active);
    ++active_domain_count_;

    pending_rollback_ = PendingRollback{
        .kind = RollbackKind::CreatedDomain,
        .pad = 0,
        .domain_slot = slot,
        .chunk_idx = INVALID_CHUNK_IDX,
    };

    const CreateDomainResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .reserved = 0,
        .domain_id = domain_id,
        .effective_quota_bytes = effective_quota,
    };
    return ipc::ReplyMessage::with_owned_cap(resp, std::move(client_ep), IpcSendCapMode::COPY_DELETE);
}

ipc::ReplyMessage DomainManager::handle_update_quota(std::uint64_t perms,
                                                     const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_UPDATE_QUOTA) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<UpdateQuotaReq>();
    std::uint64_t effective_quota = 0;
    if (!align_up_chunk(payload.new_quota_bytes, effective_quota)) {
        return status_reply(OzError::InvalidArgument);
    }
    const std::uint16_t slot = resolve_active_domain(payload.domain_id);
    if (slot == INVALID_DOMAIN_SLOT) {
        return status_reply(OzError::NotFound);
    }
    // Shrinking below used_bytes keeps existing chunks intact and rejects only future allocations.
    domains_[slot].quota_bytes = effective_quota;
    return status_reply(OzError::Success);
}

ipc::ReplyMessage DomainManager::handle_reclaim_domain(std::uint64_t perms,
                                                       const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_RECLAIM_DOMAIN) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<ReclaimDomainReq>();
    const std::uint16_t slot = resolve_active_domain(payload.domain_id);
    if (slot == INVALID_DOMAIN_SLOT) {
        return status_reply(OzError::NotFound);
    }
    destroy_domain_bucket(slot);
    return status_reply(OzError::Success);
}

ipc::ReplyMessage DomainManager::handle_query_pool_stats(std::uint64_t perms) const noexcept {
    if ((perms & badge::PERM_QUERY_STATS) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    QueryPoolStatsResp resp{};
    pool_->fill_stats(resp);
    resp.active_domain_count = active_domain_count_;
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage DomainManager::handle_query_domain_stats(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) const noexcept {
    if ((perms & badge::PERM_QUERY_STATS) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<QueryDomainStatsReq>();
    const std::uint16_t slot = resolve_active_domain(payload.domain_id);
    if (slot == INVALID_DOMAIN_SLOT) {
        return status_reply(OzError::NotFound);
    }
    const DomainBucket& bucket = domains_[slot];
    const QueryDomainStatsResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .state = static_cast<std::uint32_t>(bucket.state),
        .chunk_count = bucket.chunk_count,
        .reserved = 0,
        .domain_id = make_domain_id(bucket.generation, slot),
        .quota_bytes = bucket.quota_bytes,
        .used_bytes = bucket.used_bytes,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage DomainManager::handle_alloc_chunk(std::uint16_t domain_slot,
                                                    const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<AllocChunkReq>();
    if (payload.size_bytes == 0) {
        return alloc_error_reply(OzError::InvalidArgument, AllocFailureDetail::None);
    }
    std::uint64_t aligned_size = 0;
    if (!align_up_chunk(payload.size_bytes, aligned_size)) {
        return alloc_error_reply(OzError::InvalidArgument, AllocFailureDetail::None);
    }

    DomainBucket& bucket = domains_[domain_slot];
    if (aligned_size > bucket.quota_bytes ||
        bucket.used_bytes > bucket.quota_bytes - aligned_size) {
        return alloc_error_reply(OzError::OutOfMemory, AllocFailureDetail::QuotaExceeded);
    }

    auto client_slot = rt::RootCSpace::alloc();
    if (!client_slot.is_ok()) {
        return alloc_error_reply(client_slot.error(), AllocFailureDetail::TableExhausted);
    }
    rt::OwnedCPtr client_ram = std::move(client_slot.value());

    AllocFailureDetail fail_detail = AllocFailureDetail::None;
    auto acq_res = pool_->acquire_chunk(aligned_size, fail_detail);
    if (!acq_res.is_ok()) {
        return alloc_error_reply(acq_res.error(), fail_detail);
    }
    const std::uint16_t chunk_idx = acq_res.value();
    const ChunkEntry& chunk = pool_->chunk(chunk_idx);

    if (auto copy_res = kproto::cnode::copy(
            sys::CPTR_ROOT, client_ram.cptr(), chunk.parent_cap.cptr(), CHILD_RAM_CLIENT_RIGHTS);
        !copy_res.is_ok()) {
        (void)pool_->reclaim_chunk(chunk_idx);
        return alloc_error_reply(copy_res.error(), AllocFailureDetail::None);
    }

    link_chunk(domain_slot, chunk_idx);
    pending_rollback_ = PendingRollback{
        .kind = RollbackKind::AllocatedChunk,
        .pad = 0,
        .domain_slot = domain_slot,
        .chunk_idx = chunk_idx,
    };

    const AllocChunkResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .detail = static_cast<std::uint32_t>(AllocFailureDetail::None),
        .chunk_token = make_chunk_token(chunk.generation, chunk_idx),
        .actual_size_bytes = aligned_size,
    };
    return ipc::ReplyMessage::with_owned_cap(resp, std::move(client_ram), IpcSendCapMode::COPY_DELETE);
}

ipc::ReplyMessage DomainManager::handle_release_chunk(std::uint16_t domain_slot,
                                                      const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<ReleaseChunkReq>();
    std::uint16_t chunk_idx = INVALID_CHUNK_IDX;
    std::uint32_t chunk_gen = 0;
    if (!decode_chunk_token(payload.chunk_token, chunk_idx, chunk_gen)) {
        return status_reply(OzError::NotFound);
    }
    const ChunkEntry& entry = pool_->chunk(chunk_idx);
    if (entry.state != ChunkState::Allocated || entry.generation != chunk_gen) {
        return status_reply(OzError::NotFound);
    }
    if (entry.owner_domain_slot != domain_slot) {
        return status_reply(OzError::PermissionDenied);
    }

    unlink_chunk(domain_slot, chunk_idx);
    auto reclaim_res = pool_->reclaim_chunk(chunk_idx);
    if (!reclaim_res.is_ok()) {
        return status_reply(reclaim_res.error());
    }
    return status_reply(OzError::Success);
}

ipc::ReplyMessage DomainManager::handle_request(ipc::IncomingMessage& req) noexcept {
    pending_rollback_ = PendingRollback{};
    const auto op = static_cast<Op>(req.data[0] & 0xFFFFFFFFULL);

    switch (op) {
        case Op::CreateDomain:
        case Op::UpdateQuota:
        case Op::ReclaimDomain:
        case Op::QueryPoolStats:
        case Op::QueryDomainStats: {
            bool badge_valid = false;
            const std::uint64_t perms = badge::effective_admin_perms(req.badge, badge_valid);
            if (!badge_valid) {
                return status_reply(OzError::PermissionDenied);
            }
            switch (op) {
                case Op::CreateDomain:
                    return handle_create_domain(perms, req);
                case Op::UpdateQuota:
                    return handle_update_quota(perms, req);
                case Op::ReclaimDomain:
                    return handle_reclaim_domain(perms, req);
                case Op::QueryPoolStats:
                    return handle_query_pool_stats(perms);
                case Op::QueryDomainStats:
                    return handle_query_domain_stats(perms, req);
                default:
                    return status_reply(OzError::InvalidArgument);
            }
        }

        case Op::AllocChunk:
        case Op::ReleaseChunk: {
            if (!badge::is_domain_alloc_badge(req.badge)) {
                return status_reply(OzError::PermissionDenied);
            }
            const std::uint16_t domain_slot =
                resolve_active_domain(badge::extract_domain_id(req.badge));
            if (domain_slot == INVALID_DOMAIN_SLOT) {
                return status_reply(OzError::NotFound);
            }
            if (op == Op::AllocChunk) {
                return handle_alloc_chunk(domain_slot, req);
            }
            return handle_release_chunk(domain_slot, req);
        }

        default:
            return status_reply(OzError::InvalidArgument);
    }
}

sys::Message DomainManager::handle_reply_error(OzError err,
                                               const sys::Message& /*failed*/) noexcept {
    const PendingRollback rb = pending_rollback_;
    pending_rollback_ = PendingRollback{};

    if (rb.kind == RollbackKind::CreatedDomain && rb.domain_slot < MAX_DOMAINS) {
        destroy_domain_bucket(rb.domain_slot);
    } else if (rb.kind == RollbackKind::AllocatedChunk &&
               rb.domain_slot < MAX_DOMAINS &&
               rb.chunk_idx < MAX_CHUNKS) {
        unlink_chunk(rb.domain_slot, rb.chunk_idx);
        (void)pool_->reclaim_chunk(rb.chunk_idx);
    }

    const StatusResp resp{
        .status = static_cast<std::int32_t>(err),
        .reserved = 0,
    };
    return ipc::pack(resp);
}

} // namespace oz::memman
