#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/Result.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::vmm {

inline constexpr std::uint64_t PAGE_SIZE_BYTES = 4096ULL;
inline constexpr std::uint64_t CHUNK_SIZE_BYTES = 2ULL * 1024ULL * 1024ULL;
inline constexpr std::uint64_t CHUNK_PAGES = CHUNK_SIZE_BYTES / PAGE_SIZE_BYTES;
// PML4 entries [0..255] are user space; kernel PageTableObject rejects L4 index >= 256.
inline constexpr std::uint64_t USER_VA_LIMIT = 0x0000800000000000ULL;

inline constexpr std::size_t MAX_DOMAINS = 64;
inline constexpr std::size_t MAX_CHUNKS = 256;
inline constexpr std::size_t MAX_VMOS = 512;
inline constexpr std::size_t VMO_PAGES_PER_BLOCK = 32;
inline constexpr std::size_t MAX_VMO_PAGE_BLOCKS = 512;
inline constexpr std::size_t MAX_VSPACES = 128;
inline constexpr std::size_t MAX_PT_NODES = 1024;
inline constexpr std::size_t MAX_VMAS = 1024;
inline constexpr std::size_t MAX_VIEWS = 256;

inline constexpr std::uint64_t INVALID_DOMAIN_ID = 0ULL;
inline constexpr std::uint64_t INVALID_VMO_ID = 0ULL;
inline constexpr std::uint64_t INVALID_VIEW_ID = 0ULL;
inline constexpr std::uint64_t INVALID_VSPACE_ID = 0ULL;

// Unified 64-bit VMO / View handle space (bit 63 distinguishes views from owned VMOs).
inline constexpr std::uint64_t VIEW_ID_FLAG = 1ULL << 63;

[[nodiscard]] constexpr bool is_view_id(std::uint64_t id) noexcept {
    return (id & VIEW_ID_FLAG) != 0 && (id & ~VIEW_ID_FLAG) != 0;
}

[[nodiscard]] constexpr bool is_vmo_id(std::uint64_t id) noexcept {
    return id != 0 && (id & VIEW_ID_FLAG) == 0;
}

[[nodiscard]] constexpr bool align_up_page(std::uint64_t bytes, std::uint64_t& out) noexcept {
    if (bytes == 0) {
        out = 0;
        return true;
    }
    constexpr std::uint64_t MASK = PAGE_SIZE_BYTES - 1ULL;
    if (bytes > ~std::uint64_t{0} - MASK) {
        return false;
    }
    out = (bytes + MASK) & ~MASK;
    return true;
}

// Initial CSpace capability names consumed by Tier-2 vmm on startup.
namespace init_caps {

inline constexpr const char* CTRL_EP = "vmm/ctrl_ep";
inline constexpr const char* SELF_RAM = "vmm/self_ram";
inline constexpr const char* SELF_ALLOC_EP = "vmm/self_alloc_ep";

} // namespace init_caps

// Required and derived Capability rights for Tier-2 vmm.
inline constexpr CapRights CTRL_EP_REQUIRED_RIGHTS = CapRights::for_recv_endpoint(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::RecvEndpoint::RECV | ObjectRights::RecvEndpoint::CREATE_SEND);

inline constexpr CapRights DOMAIN_VM_EP_PARENT_RIGHTS = CapRights::for_endpoint(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY);

inline constexpr CapRights DOMAIN_VM_EP_CLIENT_RIGHTS = CapRights::for_endpoint(
    SlotRights::DUPLICATE,
    CommRights::GRANT | CommRights::GRANT_REPLY);

inline constexpr CapRights MEMMAN_ALLOC_EP_REQUIRED_RIGHTS = CapRights::for_endpoint(
    SlotRights::NONE,
    CommRights::GRANT | CommRights::GRANT_REPLY);

// TCBOp::SetVSpace passes the VSpace Cap via IPC input validation, which requires
// SlotRights::DUPLICATE and CommRights::GRANT in addition to PageTable::BIND_VSPACE.
inline constexpr CapRights BIND_VSPACE_CLIENT_RIGHTS = CapRights::for_pagetable(
    SlotRights::DUPLICATE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::PageTable::BIND_VSPACE);

inline constexpr CapRights ADOPT_VSPACE_REQUIRED_RIGHTS = CapRights::for_pagetable(
    SlotRights::DUPLICATE,
    CommRights::GRANT,
    ObjectRights::PageTable::MAP | ObjectRights::PageTable::UNMAP);

inline constexpr CapRights INITRD_FRAME_REQUIRED_RIGHTS = CapRights::for_frame(
    SlotRights::DUPLICATE,
    CommRights::GRANT,
    ObjectRights::Memory::READ);

// vmm-local 64-bit unforgeable Endpoint badge layout (per Issue 0151).
namespace badge {

inline constexpr std::uint64_t KIND_DOMAIN_VM = 1ULL << 63;

inline constexpr std::uint64_t ADMIN_UNBADGED = 0ULL;
inline constexpr std::uint64_t PERM_CREATE_DOMAIN = 1ULL << 0;
inline constexpr std::uint64_t PERM_REGISTER_INITRD = 1ULL << 1;
inline constexpr std::uint64_t PERM_GRANT_INITRD_VIEW = 1ULL << 2;
inline constexpr std::uint64_t PERM_QUERY_STATS = 1ULL << 3;
inline constexpr std::uint64_t PERM_ADMIN_ALL =
    PERM_CREATE_DOMAIN | PERM_REGISTER_INITRD | PERM_GRANT_INITRD_VIEW | PERM_QUERY_STATS;

[[nodiscard]] constexpr std::uint64_t effective_admin_perms(std::uint64_t raw_badge,
                                                            bool& valid) noexcept {
    if ((raw_badge & KIND_DOMAIN_VM) != 0) {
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

[[nodiscard]] constexpr std::uint64_t make_domain_vm_badge(std::uint64_t domain_id) noexcept {
    return KIND_DOMAIN_VM | (domain_id & ~KIND_DOMAIN_VM);
}

[[nodiscard]] constexpr bool is_domain_vm_badge(std::uint64_t raw_badge) noexcept {
    return (raw_badge & KIND_DOMAIN_VM) != 0 && (raw_badge & ~KIND_DOMAIN_VM) != 0;
}

[[nodiscard]] constexpr std::uint64_t extract_domain_id(std::uint64_t raw_badge) noexcept {
    return raw_badge & ~KIND_DOMAIN_VM;
}

} // namespace badge

enum class VmoKind : std::uint32_t {
    Normal = 1,
    DemandZero = 2,
    DmaPinned = 3,
    ImmutableInitRd = 4,
};

namespace VmoRights {

inline constexpr std::uint32_t NONE = 0U;
inline constexpr std::uint32_t READ = 1U << 0;
inline constexpr std::uint32_t WRITE = 1U << 1;
inline constexpr std::uint32_t EXECUTE = 1U << 2;
inline constexpr std::uint32_t NO_CACHE = 1U << 3;
inline constexpr std::uint32_t ALL = READ | WRITE | EXECUTE | NO_CACHE;

} // namespace VmoRights

enum class Op : std::uint32_t {
    // Admin operations
    CreateDomain = 1,
    RegisterInitRdVmo = 2,
    QueryStats = 3,
    QueryDomainStats = 4,
    QueryInitRdInfo = 5,
    AdoptVSpace = 6,
    // Domain (and selected admin InitRd view) operations
    CreateVmo = 16,
    DestroyVmo = 17,
    CreateVSpace = 18,
    DestroyVSpace = 19,
    MapVmo = 20,
    UnmapRange = 21,
    GrantVmoView = 22,
    RevokeVmoView = 23,
    QueryVmoInfo = 24,
};

// Zero-padding POD request/response layouts (op / status at offset 0).
struct CreateDomainReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::CreateDomain)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(CreateDomainReq) == 8);
static_assert(sizeof(CreateDomainReq) <= ipc::MAX_CAP_INLINE_BYTES);

struct RegisterInitRdVmoReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::RegisterInitRdVmo)};
    std::uint32_t reserved{0};
    std::uint64_t data_offset{0};
    std::uint64_t data_size{0};
};
static_assert(sizeof(RegisterInitRdVmoReq) == 24);
static_assert(sizeof(RegisterInitRdVmoReq) <= ipc::MAX_CAP_INLINE_BYTES);

struct QueryStatsReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::QueryStats)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(QueryStatsReq) == 8);
static_assert(sizeof(QueryStatsReq) <= ipc::MAX_INLINE_BYTES);

struct QueryDomainStatsReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::QueryDomainStats)};
    std::uint32_t reserved{0};
    std::uint64_t domain_id{INVALID_DOMAIN_ID};
};
static_assert(sizeof(QueryDomainStatsReq) == 16);
static_assert(sizeof(QueryDomainStatsReq) <= ipc::MAX_INLINE_BYTES);

struct QueryInitRdInfoReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::QueryInitRdInfo)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(QueryInitRdInfoReq) == 8);
static_assert(sizeof(QueryInitRdInfoReq) <= ipc::MAX_INLINE_BYTES);

struct AdoptVSpaceReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::AdoptVSpace)};
    std::uint32_t reserved{0};
    std::uint64_t domain_id{INVALID_DOMAIN_ID};
};
static_assert(sizeof(AdoptVSpaceReq) == 16);
static_assert(sizeof(AdoptVSpaceReq) <= ipc::MAX_CAP_INLINE_BYTES);

struct CreateVmoReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::CreateVmo)};
    std::uint32_t kind{static_cast<std::uint32_t>(VmoKind::Normal)};
    std::uint64_t size_bytes{0};
};
static_assert(sizeof(CreateVmoReq) == 16);
static_assert(sizeof(CreateVmoReq) <= ipc::MAX_INLINE_BYTES);

struct DestroyVmoReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::DestroyVmo)};
    std::uint32_t reserved{0};
    std::uint64_t vmo_id{INVALID_VMO_ID};
};
static_assert(sizeof(DestroyVmoReq) == 16);
static_assert(sizeof(DestroyVmoReq) <= ipc::MAX_INLINE_BYTES);

struct CreateVSpaceReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::CreateVSpace)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(CreateVSpaceReq) == 8);
static_assert(sizeof(CreateVSpaceReq) <= ipc::MAX_INLINE_BYTES);

struct DestroyVSpaceReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::DestroyVSpace)};
    std::uint32_t reserved{0};
    std::uint64_t vspace_id{INVALID_VSPACE_ID};
};
static_assert(sizeof(DestroyVSpaceReq) == 16);
static_assert(sizeof(DestroyVSpaceReq) <= ipc::MAX_INLINE_BYTES);

struct MapVmoReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::MapVmo)};
    std::uint32_t rights{VmoRights::NONE};
    std::uint64_t vspace_id{INVALID_VSPACE_ID};
    std::uint64_t vaddr{0};
    std::uint64_t vmo_id{INVALID_VMO_ID};
    std::uint64_t offset{0};
    std::uint64_t size{0};
};
static_assert(sizeof(MapVmoReq) == 48);
static_assert(sizeof(MapVmoReq) == ipc::MAX_INLINE_BYTES);

struct UnmapRangeReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::UnmapRange)};
    std::uint32_t reserved{0};
    std::uint64_t vspace_id{INVALID_VSPACE_ID};
    std::uint64_t vaddr{0};
    std::uint64_t size_bytes{0};
};
static_assert(sizeof(UnmapRangeReq) == 32);
static_assert(sizeof(UnmapRangeReq) <= ipc::MAX_INLINE_BYTES);

struct GrantVmoViewReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::GrantVmoView)};
    std::uint32_t rights{VmoRights::NONE};
    std::uint64_t vmo_id{INVALID_VMO_ID};
    std::uint64_t target_domain{INVALID_DOMAIN_ID};
    std::uint64_t offset{0};
    std::uint64_t size{0};
};
static_assert(sizeof(GrantVmoViewReq) == 40);
static_assert(sizeof(GrantVmoViewReq) <= ipc::MAX_INLINE_BYTES);

struct RevokeVmoViewReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::RevokeVmoView)};
    std::uint32_t reserved{0};
    std::uint64_t view_id{INVALID_VIEW_ID};
};
static_assert(sizeof(RevokeVmoViewReq) == 16);
static_assert(sizeof(RevokeVmoViewReq) <= ipc::MAX_INLINE_BYTES);

struct QueryVmoInfoReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::QueryVmoInfo)};
    std::uint32_t reserved{0};
    std::uint64_t vmo_id{INVALID_VMO_ID};
};
static_assert(sizeof(QueryVmoInfoReq) == 16);
static_assert(sizeof(QueryVmoInfoReq) <= ipc::MAX_INLINE_BYTES);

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
};
static_assert(sizeof(CreateDomainResp) == 16);
static_assert(sizeof(CreateDomainResp) <= ipc::MAX_CAP_INLINE_BYTES);

struct RegisterInitRdVmoResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t reserved{0};
    std::uint64_t vmo_id{INVALID_VMO_ID};
    std::uint64_t frame_size_bytes{0};
    std::uint64_t data_offset{0};
    std::uint64_t data_size{0};
};
static_assert(sizeof(RegisterInitRdVmoResp) == 40);
static_assert(sizeof(RegisterInitRdVmoResp) <= ipc::MAX_INLINE_BYTES);

struct QueryStatsResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t active_domain_count{0};
    std::uint32_t active_chunk_count{0};
    std::uint32_t active_vmo_count{0};
    std::uint32_t active_vspace_count{0};
    std::uint32_t active_view_count{0};
    std::uint32_t active_vma_count{0};
    std::uint32_t active_pt_count{0};
    std::uint32_t initrd_registered{0};
    std::uint32_t reserved{0};
};
static_assert(sizeof(QueryStatsResp) == 40);
static_assert(sizeof(QueryStatsResp) <= ipc::MAX_INLINE_BYTES);

struct QueryDomainStatsResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t chunk_count{0};
    std::uint64_t domain_id{INVALID_DOMAIN_ID};
    std::uint32_t vmo_count{0};
    std::uint32_t vspace_count{0};
    std::uint32_t pt_count{0};
    std::uint32_t retyped_frame_count{0};
    std::uint32_t in_use_frame_count{0};
    std::uint32_t free_frame_count{0};
};
static_assert(sizeof(QueryDomainStatsResp) == 40);
static_assert(sizeof(QueryDomainStatsResp) <= ipc::MAX_INLINE_BYTES);

struct CreateVmoResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t reserved{0};
    std::uint64_t vmo_id{INVALID_VMO_ID};
    std::uint64_t actual_size_bytes{0};
};
static_assert(sizeof(CreateVmoResp) == 24);
static_assert(sizeof(CreateVmoResp) <= ipc::MAX_INLINE_BYTES);

struct CreateVSpaceResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t reserved{0};
    std::uint64_t vspace_id{INVALID_VSPACE_ID};
};
static_assert(sizeof(CreateVSpaceResp) == 16);
static_assert(sizeof(CreateVSpaceResp) <= ipc::MAX_CAP_INLINE_BYTES);

struct GrantVmoViewResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t reserved{0};
    std::uint64_t view_id{INVALID_VIEW_ID};
};
static_assert(sizeof(GrantVmoViewResp) == 16);
static_assert(sizeof(GrantVmoViewResp) <= ipc::MAX_INLINE_BYTES);

struct QueryVmoInfoResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t kind{0};
    std::uint32_t rights{0};
    std::uint32_t mapping_count{0};
    std::uint32_t view_count{0};
    std::uint32_t reserved{0};
    std::uint64_t size_bytes{0};
};
static_assert(sizeof(QueryVmoInfoResp) == 32);
static_assert(sizeof(QueryVmoInfoResp) <= ipc::MAX_INLINE_BYTES);

// Thin client helpers layered directly over oz_ipc.
namespace client {

struct CreatedDomain {
    std::uint64_t domain_id{INVALID_DOMAIN_ID};
    rt::OwnedCPtr vm_ep{};
};

struct CreatedVmo {
    std::uint64_t vmo_id{INVALID_VMO_ID};
    std::uint64_t actual_size_bytes{0};
};

struct CreatedVSpace {
    std::uint64_t vspace_id{INVALID_VSPACE_ID};
    rt::OwnedCPtr bind_only_cap{};
};

[[nodiscard]] inline Result<CreatedDomain> create_domain(sys::CPtr admin_ep,
                                                         sys::CPtr memman_alloc_ep) noexcept {
    const CreateDomainReq req{};
    auto res = ipc::call_recv_cap<CreateDomainResp>(
        admin_ep, ipc::pack_with_cap(req, memman_alloc_ep, IpcSendCapMode::COPY));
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
        .vm_ep = std::move(res.value().received_cap),
    };
}

[[nodiscard]] inline Result<RegisterInitRdVmoResp> register_initrd_vmo(
    sys::CPtr admin_ep,
    sys::CPtr initrd_frame_cap,
    std::uint64_t data_offset = 0,
    std::uint64_t data_size = 0) noexcept {
    const RegisterInitRdVmoReq req{
        .op = static_cast<std::uint32_t>(Op::RegisterInitRdVmo),
        .reserved = 0,
        .data_offset = data_offset,
        .data_size = data_size,
    };
    auto res = ipc::call<RegisterInitRdVmoResp>(
        admin_ep, ipc::pack_with_cap(req, initrd_frame_cap, IpcSendCapMode::COPY));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<std::uint64_t> adopt_vspace(sys::CPtr admin_ep,
                                                        std::uint64_t domain_id,
                                                        sys::CPtr vspace_root_cap) noexcept {
    const AdoptVSpaceReq req{
        .op = static_cast<std::uint32_t>(Op::AdoptVSpace),
        .reserved = 0,
        .domain_id = domain_id,
    };
    auto res = ipc::call<CreateVSpaceResp>(
        admin_ep, ipc::pack_with_cap(req, vspace_root_cap, IpcSendCapMode::COPY));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value().vspace_id;
}

[[nodiscard]] inline Result<QueryStatsResp> query_stats(sys::CPtr admin_ep) noexcept {
    const QueryStatsReq req{};
    auto res = ipc::call<QueryStatsResp>(admin_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<QueryDomainStatsResp> query_domain_stats(
    sys::CPtr ep,
    std::uint64_t domain_id = INVALID_DOMAIN_ID) noexcept {
    const QueryDomainStatsReq req{
        .op = static_cast<std::uint32_t>(Op::QueryDomainStats),
        .reserved = 0,
        .domain_id = domain_id,
    };
    auto res = ipc::call<QueryDomainStatsResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<RegisterInitRdVmoResp> query_initrd_info(sys::CPtr admin_ep) noexcept {
    const QueryInitRdInfoReq req{};
    auto res = ipc::call<RegisterInitRdVmoResp>(admin_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<CreatedVmo> create_vmo(sys::CPtr domain_ep,
                                                   VmoKind kind,
                                                   std::uint64_t size_bytes) noexcept {
    const CreateVmoReq req{
        .op = static_cast<std::uint32_t>(Op::CreateVmo),
        .kind = static_cast<std::uint32_t>(kind),
        .size_bytes = size_bytes,
    };
    auto res = ipc::call<CreateVmoResp>(domain_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return CreatedVmo{
        .vmo_id = res.value().vmo_id,
        .actual_size_bytes = res.value().actual_size_bytes,
    };
}

[[nodiscard]] inline Result<void> destroy_vmo(sys::CPtr domain_ep,
                                              std::uint64_t vmo_id) noexcept {
    const DestroyVmoReq req{
        .op = static_cast<std::uint32_t>(Op::DestroyVmo),
        .reserved = 0,
        .vmo_id = vmo_id,
    };
    auto res = ipc::call<StatusResp>(domain_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<CreatedVSpace> create_vspace(sys::CPtr domain_ep) noexcept {
    const CreateVSpaceReq req{};
    auto res = ipc::call_recv_cap<CreateVSpaceResp>(domain_ep, ipc::pack(req));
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
    return CreatedVSpace{
        .vspace_id = payload.vspace_id,
        .bind_only_cap = std::move(res.value().received_cap),
    };
}

[[nodiscard]] inline Result<void> destroy_vspace(sys::CPtr domain_ep,
                                                 std::uint64_t vspace_id) noexcept {
    const DestroyVSpaceReq req{
        .op = static_cast<std::uint32_t>(Op::DestroyVSpace),
        .reserved = 0,
        .vspace_id = vspace_id,
    };
    auto res = ipc::call<StatusResp>(domain_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<void> map_vmo(sys::CPtr domain_ep,
                                          std::uint64_t vspace_id,
                                          std::uint64_t vaddr,
                                          std::uint64_t vmo_or_view_id,
                                          std::uint64_t offset,
                                          std::uint64_t size,
                                          std::uint32_t rights) noexcept {
    const MapVmoReq req{
        .op = static_cast<std::uint32_t>(Op::MapVmo),
        .rights = rights,
        .vspace_id = vspace_id,
        .vaddr = vaddr,
        .vmo_id = vmo_or_view_id,
        .offset = offset,
        .size = size,
    };
    auto res = ipc::call<StatusResp>(domain_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<void> unmap_range(sys::CPtr domain_ep,
                                              std::uint64_t vspace_id,
                                              std::uint64_t vaddr,
                                              std::uint64_t size_bytes) noexcept {
    const UnmapRangeReq req{
        .op = static_cast<std::uint32_t>(Op::UnmapRange),
        .reserved = 0,
        .vspace_id = vspace_id,
        .vaddr = vaddr,
        .size_bytes = size_bytes,
    };
    auto res = ipc::call<StatusResp>(domain_ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<std::uint64_t> grant_vmo_view(sys::CPtr ep,
                                                          std::uint64_t vmo_id,
                                                          std::uint64_t target_domain,
                                                          std::uint64_t offset,
                                                          std::uint64_t size,
                                                          std::uint32_t rights) noexcept {
    const GrantVmoViewReq req{
        .op = static_cast<std::uint32_t>(Op::GrantVmoView),
        .rights = rights,
        .vmo_id = vmo_id,
        .target_domain = target_domain,
        .offset = offset,
        .size = size,
    };
    auto res = ipc::call<GrantVmoViewResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value().view_id;
}

[[nodiscard]] inline Result<void> revoke_vmo_view(sys::CPtr ep,
                                                  std::uint64_t view_id) noexcept {
    const RevokeVmoViewReq req{
        .op = static_cast<std::uint32_t>(Op::RevokeVmoView),
        .reserved = 0,
        .view_id = view_id,
    };
    auto res = ipc::call<StatusResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<QueryVmoInfoResp> query_vmo_info(sys::CPtr ep,
                                                             std::uint64_t vmo_or_view_id) noexcept {
    const QueryVmoInfoReq req{
        .op = static_cast<std::uint32_t>(Op::QueryVmoInfo),
        .reserved = 0,
        .vmo_id = vmo_or_view_id,
    };
    auto res = ipc::call<QueryVmoInfoResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

} // namespace client

} // namespace oz::vmm
