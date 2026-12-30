#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/Result.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::memman {

inline constexpr std::uint64_t PAGE_SIZE_BYTES = 4096ULL;
inline constexpr std::uint64_t CHUNK_SIZE_BYTES = 2ULL * 1024ULL * 1024ULL;
inline constexpr std::uint64_t CHUNK_PAGES = CHUNK_SIZE_BYTES / PAGE_SIZE_BYTES;

inline constexpr std::size_t MAX_ROOT_RAMS = 64;
inline constexpr std::size_t MAX_DOMAINS = 128;
inline constexpr std::size_t MAX_CHUNKS = 2048;

inline constexpr std::uint64_t INVALID_DOMAIN_ID = 0ULL;
inline constexpr std::uint64_t INVALID_CHUNK_TOKEN = 0ULL;

[[nodiscard]] constexpr bool align_up_chunk(std::uint64_t bytes, std::uint64_t& out) noexcept {
    if (bytes == 0) {
        out = 0;
        return true;
    }
    constexpr std::uint64_t MASK = CHUNK_SIZE_BYTES - 1ULL;
    if (bytes > ~std::uint64_t{0} - MASK) {
        return false;
    }
    out = (bytes + MASK) & ~MASK;
    return true;
}

// Required/derived Capability rights for Tier-1 memman.
inline constexpr CapRights CTRL_EP_REQUIRED_RIGHTS = CapRights::for_recv_endpoint(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::RecvEndpoint::RECV | ObjectRights::RecvEndpoint::CREATE_SEND);

inline constexpr CapRights ROOT_RAM_REQUIRED_RIGHTS = CapRights::for_ram(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::Ram::RETYPE | ObjectRights::Ram::SLICE | ObjectRights::Ram::RESET);

inline constexpr CapRights CHILD_RAM_CLIENT_RIGHTS = CapRights::for_ram(
    SlotRights::DUPLICATE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::Ram::RETYPE | ObjectRights::Ram::SLICE);

inline constexpr CapRights DOMAIN_ALLOC_EP_PARENT_RIGHTS = CapRights::for_endpoint(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY);

inline constexpr CapRights DOMAIN_ALLOC_EP_CLIENT_RIGHTS = CapRights::for_endpoint(
    SlotRights::DUPLICATE,
    CommRights::GRANT | CommRights::GRANT_REPLY);

// Initial CSpace capability names consumed by Tier-1 memman on startup.
namespace init_caps {

inline constexpr const char* CTRL_EP = "memman/ctrl_ep";
inline constexpr const char* RAM_CNODE = "memman/ram_cnode";
inline constexpr const char* RAM_PREFIX = "memman/ram/";

} // namespace init_caps

// memman-local 64-bit unforgeable Endpoint badge layout.
// Per Issue 0151, badge layout is purely local to memman.
namespace badge {

inline constexpr std::uint64_t KIND_DOMAIN_ALLOC = 1ULL << 63;

inline constexpr std::uint64_t ADMIN_UNBADGED = 0ULL;
inline constexpr std::uint64_t PERM_CREATE_DOMAIN = 1ULL << 0;
inline constexpr std::uint64_t PERM_UPDATE_QUOTA = 1ULL << 1;
inline constexpr std::uint64_t PERM_RECLAIM_DOMAIN = 1ULL << 2;
inline constexpr std::uint64_t PERM_QUERY_STATS = 1ULL << 3;
inline constexpr std::uint64_t PERM_ADMIN_ALL =
    PERM_CREATE_DOMAIN | PERM_UPDATE_QUOTA | PERM_RECLAIM_DOMAIN | PERM_QUERY_STATS;

[[nodiscard]] constexpr std::uint64_t effective_admin_perms(std::uint64_t raw_badge,
                                                            bool& valid) noexcept {
    if ((raw_badge & KIND_DOMAIN_ALLOC) != 0) {
        valid = false;
        return 0ULL;
    }
    if (raw_badge == ADMIN_UNBADGED) {
        valid = true;
        return PERM_ADMIN_ALL;
    }
    if ((raw_badge & ~PERM_ADMIN_ALL) != 0) {
        valid = false;
        return 0ULL;
    }
    valid = true;
    return raw_badge;
}

[[nodiscard]] constexpr std::uint64_t make_domain_alloc_badge(std::uint64_t domain_id) noexcept {
    return KIND_DOMAIN_ALLOC | (domain_id & ~KIND_DOMAIN_ALLOC);
}

[[nodiscard]] constexpr bool is_domain_alloc_badge(std::uint64_t raw_badge) noexcept {
    return (raw_badge & KIND_DOMAIN_ALLOC) != 0 && (raw_badge & ~KIND_DOMAIN_ALLOC) != 0;
}

[[nodiscard]] constexpr std::uint64_t extract_domain_id(std::uint64_t raw_badge) noexcept {
    return raw_badge & ~KIND_DOMAIN_ALLOC;
}

} // namespace badge

enum class Op : std::uint32_t {
    CreateDomain = 1,
    UpdateQuota = 2,
    ReclaimDomain = 3,
    QueryPoolStats = 4,
    QueryDomainStats = 5,
    AllocChunk = 16,
    ReleaseChunk = 17,
};

enum class DomainState : std::uint32_t {
    Free = 0,
    Active = 1,
    Reclaiming = 2,
};

enum class AllocFailureDetail : std::uint32_t {
    None = 0,
    QuotaExceeded = 1,
    PoolExhausted = 2,
    TableExhausted = 3,
};

// Zero-padding POD request/response layouts (op / status at offset 0).
struct CreateDomainReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::CreateDomain)};
    std::uint32_t reserved{0};
    std::uint64_t quota_bytes{0};
};
static_assert(sizeof(CreateDomainReq) == 16);
static_assert(sizeof(CreateDomainReq) <= ipc::MAX_INLINE_BYTES);

struct UpdateQuotaReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::UpdateQuota)};
    std::uint32_t reserved{0};
    std::uint64_t domain_id{0};
    std::uint64_t new_quota_bytes{0};
};
static_assert(sizeof(UpdateQuotaReq) == 24);
static_assert(sizeof(UpdateQuotaReq) <= ipc::MAX_INLINE_BYTES);

struct ReclaimDomainReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::ReclaimDomain)};
    std::uint32_t reserved{0};
    std::uint64_t domain_id{0};
};
static_assert(sizeof(ReclaimDomainReq) == 16);
static_assert(sizeof(ReclaimDomainReq) <= ipc::MAX_INLINE_BYTES);

struct QueryPoolStatsReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::QueryPoolStats)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(QueryPoolStatsReq) == 8);
static_assert(sizeof(QueryPoolStatsReq) <= ipc::MAX_INLINE_BYTES);

struct QueryDomainStatsReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::QueryDomainStats)};
    std::uint32_t reserved{0};
    std::uint64_t domain_id{0};
};
static_assert(sizeof(QueryDomainStatsReq) == 16);
static_assert(sizeof(QueryDomainStatsReq) <= ipc::MAX_INLINE_BYTES);

struct AllocChunkReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::AllocChunk)};
    std::uint32_t reserved{0};
    std::uint64_t size_bytes{0};
};
static_assert(sizeof(AllocChunkReq) == 16);
static_assert(sizeof(AllocChunkReq) <= ipc::MAX_INLINE_BYTES);

struct ReleaseChunkReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::ReleaseChunk)};
    std::uint32_t reserved{0};
    std::uint64_t chunk_token{0};
};
static_assert(sizeof(ReleaseChunkReq) == 16);
static_assert(sizeof(ReleaseChunkReq) <= ipc::MAX_INLINE_BYTES);

struct StatusResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(StatusResp) == 8);
static_assert(sizeof(StatusResp) <= ipc::MAX_INLINE_BYTES);

struct CreateDomainResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t reserved{0};
    std::uint64_t domain_id{INVALID_DOMAIN_ID};
    std::uint64_t effective_quota_bytes{0};
};
static_assert(sizeof(CreateDomainResp) == 24);
static_assert(sizeof(CreateDomainResp) <= ipc::MAX_CAP_INLINE_BYTES);

struct AllocChunkResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t detail{static_cast<std::uint32_t>(AllocFailureDetail::None)};
    std::uint64_t chunk_token{INVALID_CHUNK_TOKEN};
    std::uint64_t actual_size_bytes{0};
};
static_assert(sizeof(AllocChunkResp) == 24);
static_assert(sizeof(AllocChunkResp) <= ipc::MAX_CAP_INLINE_BYTES);

struct QueryPoolStatsResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t root_ram_count{0};
    std::uint32_t active_domain_count{0};
    std::uint32_t allocated_chunk_count{0};
    std::uint32_t free_chunk_count{0};
    std::uint32_t reserved{0};
    std::uint64_t total_managed_bytes{0};
    std::uint64_t allocated_bytes{0};
    std::uint64_t free_bytes{0};
};
static_assert(sizeof(QueryPoolStatsResp) == 48);
static_assert(sizeof(QueryPoolStatsResp) == ipc::MAX_INLINE_BYTES);

struct QueryDomainStatsResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t state{static_cast<std::uint32_t>(DomainState::Free)};
    std::uint32_t chunk_count{0};
    std::uint32_t reserved{0};
    std::uint64_t domain_id{INVALID_DOMAIN_ID};
    std::uint64_t quota_bytes{0};
    std::uint64_t used_bytes{0};
};
static_assert(sizeof(QueryDomainStatsResp) == 40);
static_assert(sizeof(QueryDomainStatsResp) <= ipc::MAX_INLINE_BYTES);

// Thin client helpers layered directly over oz_ipc.
namespace client {

struct CreatedDomain {
    std::uint64_t domain_id{INVALID_DOMAIN_ID};
    std::uint64_t effective_quota_bytes{0};
    rt::OwnedCPtr alloc_ep{};
};

struct AllocatedChunk {
    std::uint64_t chunk_token{INVALID_CHUNK_TOKEN};
    std::uint64_t actual_size_bytes{0};
    rt::OwnedCPtr ram_cap{};
};

[[nodiscard]] inline Result<CreatedDomain> create_domain(sys::CPtr admin_ep,
                                                         std::uint64_t quota_bytes) noexcept {
    const CreateDomainReq req{
        .op = static_cast<std::uint32_t>(Op::CreateDomain),
        .reserved = 0,
        .quota_bytes = quota_bytes,
    };
    auto res = ipc::call_recv_cap<CreateDomainResp>(admin_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& payload = res.value().payload;
    if (payload.status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(payload.status);
    }
    if (!res.value().has_cap()) {
        return OzError::SystemError;
    }
    return CreatedDomain{
        .domain_id = payload.domain_id,
        .effective_quota_bytes = payload.effective_quota_bytes,
        .alloc_ep = std::move(res.value().received_cap),
    };
}

[[nodiscard]] inline Result<void> update_quota(sys::CPtr admin_ep,
                                               std::uint64_t domain_id,
                                               std::uint64_t new_quota_bytes) noexcept {
    const UpdateQuotaReq req{
        .op = static_cast<std::uint32_t>(Op::UpdateQuota),
        .reserved = 0,
        .domain_id = domain_id,
        .new_quota_bytes = new_quota_bytes,
    };
    auto res = ipc::call<StatusResp>(admin_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<void> reclaim_domain(sys::CPtr admin_ep,
                                                 std::uint64_t domain_id) noexcept {
    const ReclaimDomainReq req{
        .op = static_cast<std::uint32_t>(Op::ReclaimDomain),
        .reserved = 0,
        .domain_id = domain_id,
    };
    auto res = ipc::call<StatusResp>(admin_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<QueryPoolStatsResp> query_pool_stats(sys::CPtr admin_ep) noexcept {
    const QueryPoolStatsReq req{};
    auto res = ipc::call<QueryPoolStatsResp>(admin_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<QueryDomainStatsResp> query_domain_stats(sys::CPtr admin_ep,
                                                                     std::uint64_t domain_id) noexcept {
    const QueryDomainStatsReq req{
        .op = static_cast<std::uint32_t>(Op::QueryDomainStats),
        .reserved = 0,
        .domain_id = domain_id,
    };
    auto res = ipc::call<QueryDomainStatsResp>(admin_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<AllocatedChunk> alloc_chunk(
    sys::CPtr domain_alloc_ep,
    std::uint64_t size_bytes,
    AllocFailureDetail* out_detail = nullptr) noexcept {
    if (out_detail) {
        *out_detail = AllocFailureDetail::None;
    }
    const AllocChunkReq req{
        .op = static_cast<std::uint32_t>(Op::AllocChunk),
        .reserved = 0,
        .size_bytes = size_bytes,
    };
    auto res = ipc::call_recv_cap<AllocChunkResp>(domain_alloc_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& payload = res.value().payload;
    if (out_detail) {
        *out_detail = static_cast<AllocFailureDetail>(payload.detail);
    }
    if (payload.status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(payload.status);
    }
    if (!res.value().has_cap()) {
        return OzError::SystemError;
    }
    return AllocatedChunk{
        .chunk_token = payload.chunk_token,
        .actual_size_bytes = payload.actual_size_bytes,
        .ram_cap = std::move(res.value().received_cap),
    };
}

[[nodiscard]] inline Result<void> release_chunk(sys::CPtr domain_alloc_ep,
                                                std::uint64_t chunk_token) noexcept {
    const ReleaseChunkReq req{
        .op = static_cast<std::uint32_t>(Op::ReleaseChunk),
        .reserved = 0,
        .chunk_token = chunk_token,
    };
    auto res = ipc::call<StatusResp>(domain_alloc_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

} // namespace client

} // namespace oz::memman
