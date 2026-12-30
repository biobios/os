#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/Result.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::hwman {

inline constexpr std::size_t MAX_IOMMU_GROUPS = 64;
inline constexpr std::size_t MAX_DEVICES = 128;
inline constexpr std::size_t MAX_CPUS = 64;
inline constexpr std::size_t MAX_IRQ_ENTRIES = 256;
inline constexpr std::size_t MAX_IOPORT_ENTRIES = 128;

inline constexpr std::uint8_t USER_IRQ_VECTOR_MIN = 33;
inline constexpr std::uint8_t USER_IRQ_VECTOR_MAX = 251;

inline constexpr std::uint32_t IOPORT_LOW_BASE = 0x0000U;
inline constexpr std::uint32_t IOPORT_LOW_END = 0x0CF8U; // exclusive (0x0CF8..0x0CFF excluded)
inline constexpr std::uint32_t IOPORT_HIGH_BASE = 0x0D00U;
inline constexpr std::uint32_t IOPORT_HIGH_END = 0x10000U; // exclusive

inline constexpr std::uint32_t NO_GROUP = 0xFFFFFFFFU;
inline constexpr std::uint64_t INVALID_TOKEN = 0ULL;

// BootInfo framebuffer dimensions packed into CapEntry::flags on hwman/framebuffer.
[[nodiscard]] constexpr std::uint32_t pack_fb_dimensions(std::uint16_t width,
                                                         std::uint16_t height) noexcept {
    return static_cast<std::uint32_t>(width) | (static_cast<std::uint32_t>(height) << 16);
}

[[nodiscard]] constexpr std::uint32_t unpack_fb_width(std::uint32_t flags) noexcept {
    return flags & 0xFFFFU;
}

[[nodiscard]] constexpr std::uint32_t unpack_fb_height(std::uint32_t flags) noexcept {
    return (flags >> 16) & 0xFFFFU;
}

// Initial CSpace capability names consumed by Tier-1 hwman on startup.
namespace init_caps {

inline constexpr const char* CTRL_EP = "hwman/ctrl_ep";
inline constexpr const char* DEVICE_CONTROL = "hwman/device_control";
inline constexpr const char* IOPORT_LOW = "hwman/ioport_low";
inline constexpr const char* IOPORT_HIGH = "hwman/ioport_high";
inline constexpr const char* FRAMEBUFFER = "hwman/framebuffer";
inline constexpr const char* CPU_CNODE = "hwman/cpu_cnode";
inline constexpr const char* CPU_CORE_PREFIX = "hwman/cpu/";

} // namespace init_caps

// Required and derived Capability rights for Tier-1 hwman.
inline constexpr CapRights CTRL_EP_REQUIRED_RIGHTS = CapRights::for_recv_endpoint(
    SlotRights::NONE,
    CommRights::GRANT_REPLY,
    ObjectRights::RecvEndpoint::RECV);

inline constexpr CapRights DEVICE_CONTROL_REQUIRED_RIGHTS = CapRights::for_device_control(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::DeviceControl::ENUMERATE | ObjectRights::DeviceControl::CREATE_GROUP);

inline constexpr CapRights CPU_CORE_REQUIRED_RIGHTS = CapRights::for_cpu_core(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::CpuCore::READ_INFO | ObjectRights::CpuCore::CREATE_IRQ);

inline constexpr CapRights IOPORT_REQUIRED_RIGHTS = CapRights::for_ioport(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::IOPort::PORT_IN | ObjectRights::IOPort::PORT_OUT);

inline constexpr CapRights FB_REQUIRED_RIGHTS = CapRights::for_frame(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::Memory::READ | ObjectRights::Memory::WRITE | ObjectRights::Memory::NOCACHE);

inline constexpr CapRights LEASE_GROUP_PARENT_RIGHTS = CapRights::for_iommu_group(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::IommuGroup::BIND_IOAS | ObjectRights::IommuGroup::SET_FAULT_NOTIF);

inline constexpr CapRights CLIENT_GROUP_RIGHTS = CapRights::for_iommu_group(
    SlotRights::DUPLICATE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::IommuGroup::BIND_IOAS | ObjectRights::IommuGroup::SET_FAULT_NOTIF);

inline constexpr CapRights LEASE_DEVICE_PARENT_RIGHTS = CapRights::for_device(
    SlotRights::DUPLICATE | SlotRights::REVOKE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::Device::CONFIG_READ | ObjectRights::Device::CONFIG_WRITE |
        ObjectRights::Device::MAP_BAR | ObjectRights::Device::BUS_MASTER |
        ObjectRights::Device::CONFIGURE_IRQ);

inline constexpr CapRights CLIENT_DEVICE_RIGHTS = CapRights::for_device(
    SlotRights::DUPLICATE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::Device::CONFIG_READ | ObjectRights::Device::CONFIG_WRITE |
        ObjectRights::Device::MAP_BAR | ObjectRights::Device::BUS_MASTER |
        ObjectRights::Device::CONFIGURE_IRQ);

inline constexpr CapRights CLIENT_IRQ_RIGHTS = CapRights::for_irq_handler(
    SlotRights::DUPLICATE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::IRQHandler::ALL);

inline constexpr CapRights CLIENT_IOPORT_RIGHTS = CapRights::for_ioport(
    SlotRights::DUPLICATE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::IOPort::PORT_IN | ObjectRights::IOPort::PORT_OUT);

inline constexpr CapRights LEASE_FB_PARENT_RIGHTS = FB_REQUIRED_RIGHTS;

inline constexpr CapRights CLIENT_FB_RIGHTS = CapRights::for_frame(
    SlotRights::DUPLICATE,
    CommRights::GRANT | CommRights::GRANT_REPLY,
    ObjectRights::Memory::READ | ObjectRights::Memory::WRITE | ObjectRights::Memory::NOCACHE);

// hwman-local 64-bit unforgeable Endpoint badge layout.
// Per Issue 0151, badge layout is purely local to hwman.
namespace badge {

inline constexpr std::uint64_t ADMIN_UNBADGED = 0ULL;

inline constexpr std::uint64_t PERM_ENUMERATE = 1ULL << 0;
inline constexpr std::uint64_t PERM_LEASE_HOST = 1ULL << 1;
inline constexpr std::uint64_t PERM_LEASE_PASSTHROUGH = 1ULL << 2;
inline constexpr std::uint64_t PERM_ALLOC_IRQ = 1ULL << 3;
inline constexpr std::uint64_t PERM_LEASE_IOPORT = 1ULL << 4;
inline constexpr std::uint64_t PERM_LEASE_FB = 1ULL << 5;
inline constexpr std::uint64_t PERM_RESET = 1ULL << 6;
inline constexpr std::uint64_t PERM_FORCE_RESET = 1ULL << 7;
inline constexpr std::uint64_t PERM_MASK = 0xFFULL;

inline constexpr std::uint64_t PERM_READONLY = PERM_ENUMERATE;
inline constexpr std::uint64_t PERM_DEVMAN =
    PERM_ENUMERATE | PERM_LEASE_HOST | PERM_ALLOC_IRQ | PERM_LEASE_IOPORT |
    PERM_LEASE_FB | PERM_RESET;
inline constexpr std::uint64_t PERM_OSMAN =
    PERM_ENUMERATE | PERM_LEASE_PASSTHROUGH | PERM_ALLOC_IRQ | PERM_RESET;
inline constexpr std::uint64_t PERM_ADMIN_ALL = PERM_MASK;

[[nodiscard]] constexpr std::uint64_t make_badge(std::uint32_t perms,
                                                 std::uint32_t caller_id = 0) noexcept {
    return (static_cast<std::uint64_t>(caller_id) << 32) | static_cast<std::uint64_t>(perms);
}

[[nodiscard]] constexpr std::uint64_t effective_perms(std::uint64_t raw_badge,
                                                      bool& valid) noexcept {
    if (raw_badge == ADMIN_UNBADGED) {
        valid = true;
        return PERM_ADMIN_ALL;
    }
    const std::uint64_t lo = raw_badge & 0xFFFFFFFFULL;
    if (lo == 0 || (lo & ~PERM_MASK) != 0) {
        valid = false;
        return 0ULL;
    }
    valid = true;
    return lo;
}

} // namespace badge

enum class Op : std::uint32_t {
    QuerySummary = 1,
    GetGroupInfo = 2,
    GetGroupDeviceInfo = 3,
    AcquireGroup = 4,
    GetGroupDevice = 5,
    AllocIrq = 6,
    ReleaseIrq = 7,
    AcquireIOPortRange = 8,
    ReleaseIOPortRange = 9,
    AcquireFrameBuffer = 10,
    ReleaseFrameBuffer = 11,
    BeginReset = 12,
    FinishReset = 13,
};

enum class GroupState : std::uint32_t {
    Free = 0,
    Leased = 1,
    Resetting = 2,
};

enum class LeasePurpose : std::uint32_t {
    None = 0,
    HostDriver = 1,
    Passthrough = 2,
};

enum class AcquireFailureDetail : std::uint32_t {
    None = 0,
    AlreadyLeased = 1,
    ResetInProgress = 2,
    FlrRequiredForPassthrough = 3,
    EmptyGroup = 4,
};

namespace GroupInfoFlags {

inline constexpr std::uint32_t ALL_FLR_CAPABLE = 1U << 0;
inline constexpr std::uint32_t PASSTHROUGH_ELIGIBLE = 1U << 1;

} // namespace GroupInfoFlags

// Zero-padding POD request/response layouts (op / status at offset 0).
struct QuerySummaryReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::QuerySummary)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(QuerySummaryReq) == 8);
static_assert(sizeof(QuerySummaryReq) <= ipc::MAX_INLINE_BYTES);

struct GetGroupInfoReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::GetGroupInfo)};
    std::uint32_t group_id{0};
};
static_assert(sizeof(GetGroupInfoReq) == 8);
static_assert(sizeof(GetGroupInfoReq) <= ipc::MAX_INLINE_BYTES);

struct GetGroupDeviceInfoReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::GetGroupDeviceInfo)};
    std::uint32_t group_id{0};
    std::uint32_t index{0};
    std::uint32_t reserved{0};
};
static_assert(sizeof(GetGroupDeviceInfoReq) == 16);
static_assert(sizeof(GetGroupDeviceInfoReq) <= ipc::MAX_INLINE_BYTES);

struct AcquireGroupReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::AcquireGroup)};
    std::uint32_t group_id{0};
    std::uint32_t purpose{static_cast<std::uint32_t>(LeasePurpose::HostDriver)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(AcquireGroupReq) == 16);
static_assert(sizeof(AcquireGroupReq) <= ipc::MAX_INLINE_BYTES);

struct GetGroupDeviceReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::GetGroupDevice)};
    std::uint32_t group_id{0};
    std::uint32_t index{0};
    std::uint32_t reserved{0};
};
static_assert(sizeof(GetGroupDeviceReq) == 16);
static_assert(sizeof(GetGroupDeviceReq) <= ipc::MAX_INLINE_BYTES);

struct AllocIrqReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::AllocIrq)};
    std::uint32_t cpu_id{0};
    std::uint32_t group_id{NO_GROUP};
    std::uint32_t reserved{0};
};
static_assert(sizeof(AllocIrqReq) == 16);
static_assert(sizeof(AllocIrqReq) <= ipc::MAX_INLINE_BYTES);

struct ReleaseIrqReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::ReleaseIrq)};
    std::uint32_t reserved{0};
    std::uint64_t irq_token{INVALID_TOKEN};
};
static_assert(sizeof(ReleaseIrqReq) == 16);
static_assert(sizeof(ReleaseIrqReq) <= ipc::MAX_INLINE_BYTES);

struct AcquireIOPortRangeReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::AcquireIOPortRange)};
    std::uint32_t count{0};
    std::uint32_t group_id{NO_GROUP};
    std::uint32_t owner_tag{0};
    std::uint16_t base_port{0};
    std::uint16_t reserved16{0};
    std::uint32_t reserved32{0};
};
static_assert(sizeof(AcquireIOPortRangeReq) == 24);
static_assert(sizeof(AcquireIOPortRangeReq) <= ipc::MAX_INLINE_BYTES);

struct ReleaseIOPortRangeReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::ReleaseIOPortRange)};
    std::uint32_t reserved{0};
    std::uint64_t port_token{INVALID_TOKEN};
};
static_assert(sizeof(ReleaseIOPortRangeReq) == 16);
static_assert(sizeof(ReleaseIOPortRangeReq) <= ipc::MAX_INLINE_BYTES);

struct AcquireFrameBufferReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::AcquireFrameBuffer)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(AcquireFrameBufferReq) == 8);
static_assert(sizeof(AcquireFrameBufferReq) <= ipc::MAX_INLINE_BYTES);

struct ReleaseFrameBufferReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::ReleaseFrameBuffer)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(ReleaseFrameBufferReq) == 8);
static_assert(sizeof(ReleaseFrameBufferReq) <= ipc::MAX_INLINE_BYTES);

struct ResetGroupReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::BeginReset)};
    std::uint32_t group_id{0};
};
static_assert(sizeof(ResetGroupReq) == 8);
static_assert(sizeof(ResetGroupReq) <= ipc::MAX_INLINE_BYTES);

struct StatusResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(StatusResp) == 8);
static_assert(sizeof(StatusResp) <= ipc::MAX_INLINE_BYTES);

struct QuerySummaryResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t group_count{0};
    std::uint32_t device_count{0};
    std::uint32_t cpu_count{0};
    std::uint32_t active_irq_count{0};
    std::uint32_t active_ioport_count{0};
    std::uint32_t iommu_pt_levels{0};
    std::uint32_t iommu_enabled{0};
    std::uint32_t fb_present{0};
    std::uint32_t fb_leased{0};
};
static_assert(sizeof(QuerySummaryResp) == 40);
static_assert(sizeof(QuerySummaryResp) <= ipc::MAX_INLINE_BYTES);

struct GetGroupInfoResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t group_id{0};
    std::uint32_t state{static_cast<std::uint32_t>(GroupState::Free)};
    std::uint32_t lease_purpose{static_cast<std::uint32_t>(LeasePurpose::None)};
    std::uint32_t device_count{0};
    std::uint32_t flags{0};
    std::uint32_t irq_count{0};
    std::uint32_t ioport_count{0};
    std::uint64_t owner_badge{0};

    [[nodiscard]] constexpr bool all_flr_capable() const noexcept {
        return (flags & GroupInfoFlags::ALL_FLR_CAPABLE) != 0;
    }
    [[nodiscard]] constexpr bool passthrough_eligible() const noexcept {
        return (flags & GroupInfoFlags::PASSTHROUGH_ELIGIBLE) != 0;
    }
};
static_assert(sizeof(GetGroupInfoResp) == 40);
static_assert(sizeof(GetGroupInfoResp) <= ipc::MAX_INLINE_BYTES);

struct GetGroupDeviceInfoResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t segment_bdf{0};
    std::uint32_t vendor_device_id{0};
    std::uint32_t class_code{0};
    std::uint64_t device_flags{0};
    std::uint32_t group_id{0};
    std::uint32_t index{0};

    [[nodiscard]] constexpr bool flr_capable() const noexcept {
        return (device_flags & DeviceInfoFlags::FLR_CAPABLE) != 0;
    }
    [[nodiscard]] constexpr bool is_pcie() const noexcept {
        return (device_flags & DeviceInfoFlags::IS_PCIE) != 0;
    }
    [[nodiscard]] constexpr bool has_msi() const noexcept {
        return (device_flags & DeviceInfoFlags::HAS_MSI) != 0;
    }
    [[nodiscard]] constexpr bool has_msix() const noexcept {
        return (device_flags & DeviceInfoFlags::HAS_MSIX) != 0;
    }
};
static_assert(sizeof(GetGroupDeviceInfoResp) == 32);
static_assert(sizeof(GetGroupDeviceInfoResp) <= ipc::MAX_CAP_INLINE_BYTES);

struct AcquireGroupResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t detail{static_cast<std::uint32_t>(AcquireFailureDetail::None)};
    std::uint32_t group_id{0};
    std::uint32_t device_count{0};
};
static_assert(sizeof(AcquireGroupResp) == 16);
static_assert(sizeof(AcquireGroupResp) <= ipc::MAX_CAP_INLINE_BYTES);

struct AllocIrqResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t cpu_id{0};
    std::uint64_t irq_token{INVALID_TOKEN};
    std::uint32_t vector{0};
    std::uint32_t group_id{NO_GROUP};
};
static_assert(sizeof(AllocIrqResp) == 24);
static_assert(sizeof(AllocIrqResp) <= ipc::MAX_CAP_INLINE_BYTES);

struct AcquireIOPortRangeResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t count{0};
    std::uint64_t port_token{INVALID_TOKEN};
    std::uint16_t base_port{0};
    std::uint16_t reserved16{0};
    std::uint32_t group_id{NO_GROUP};
};
static_assert(sizeof(AcquireIOPortRangeResp) == 24);
static_assert(sizeof(AcquireIOPortRangeResp) <= ipc::MAX_CAP_INLINE_BYTES);

struct AcquireFrameBufferResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t width{0};
    std::uint64_t phys_addr{0};
    std::uint64_t size_bytes{0};
    std::uint32_t height{0};
    std::uint32_t reserved{0};
};
static_assert(sizeof(AcquireFrameBufferResp) == 32);
static_assert(sizeof(AcquireFrameBufferResp) <= ipc::MAX_CAP_INLINE_BYTES);

struct BeginResetResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t flr_device_count{0};
    std::uint32_t revoked_irq_count{0};
    std::uint32_t revoked_ioport_count{0};
};
static_assert(sizeof(BeginResetResp) == 16);
static_assert(sizeof(BeginResetResp) <= ipc::MAX_INLINE_BYTES);

struct FinishResetResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::int32_t kernel_err{0};
    std::uint32_t remaining_flr_devices{0};
    std::uint32_t reserved{0};
};
static_assert(sizeof(FinishResetResp) == 16);
static_assert(sizeof(FinishResetResp) <= ipc::MAX_INLINE_BYTES);

// Thin client helpers layered directly over oz_ipc.
namespace client {

struct AcquiredGroup {
    std::uint32_t group_id{0};
    std::uint32_t device_count{0};
    rt::OwnedCPtr group_cap{};
};

struct AcquiredDevice {
    GetGroupDeviceInfoResp info{};
    rt::OwnedCPtr dev_cap{};
};

struct AllocatedIrq {
    std::uint64_t irq_token{INVALID_TOKEN};
    std::uint32_t cpu_id{0};
    std::uint32_t vector{0};
    std::uint32_t group_id{NO_GROUP};
    std::uint32_t reserved{0};
    rt::OwnedCPtr irq_cap{};
};

struct AcquiredIOPort {
    std::uint64_t port_token{INVALID_TOKEN};
    std::uint32_t count{0};
    std::uint32_t group_id{NO_GROUP};
    std::uint16_t base_port{0};
    std::uint16_t reserved16{0};
    std::uint32_t reserved32{0};
    rt::OwnedCPtr ioport_cap{};
};

struct AcquiredFrameBuffer {
    std::uint64_t phys_addr{0};
    std::uint64_t size_bytes{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    rt::OwnedCPtr fb_cap{};
};

[[nodiscard]] inline Result<QuerySummaryResp> query_summary(sys::CPtr ep) noexcept {
    const QuerySummaryReq req{};
    auto res = ipc::call<QuerySummaryResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<GetGroupInfoResp> get_group_info(sys::CPtr ep,
                                                             std::uint32_t group_id) noexcept {
    const GetGroupInfoReq req{
        .op = static_cast<std::uint32_t>(Op::GetGroupInfo),
        .group_id = group_id,
    };
    auto res = ipc::call<GetGroupInfoResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<GetGroupDeviceInfoResp> get_group_device_info(
    sys::CPtr ep,
    std::uint32_t group_id,
    std::uint32_t index) noexcept {
    const GetGroupDeviceInfoReq req{
        .op = static_cast<std::uint32_t>(Op::GetGroupDeviceInfo),
        .group_id = group_id,
        .index = index,
        .reserved = 0,
    };
    auto res = ipc::call<GetGroupDeviceInfoResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<AcquiredGroup> acquire_group(
    sys::CPtr ep,
    std::uint32_t group_id,
    LeasePurpose purpose,
    AcquireFailureDetail* out_detail = nullptr) noexcept {
    if (out_detail) {
        *out_detail = AcquireFailureDetail::None;
    }
    const AcquireGroupReq req{
        .op = static_cast<std::uint32_t>(Op::AcquireGroup),
        .group_id = group_id,
        .purpose = static_cast<std::uint32_t>(purpose),
        .reserved = 0,
    };
    auto res = ipc::call_recv_cap<AcquireGroupResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& payload = res.value().payload;
    if (out_detail) {
        *out_detail = static_cast<AcquireFailureDetail>(payload.detail);
    }
    if (payload.status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(payload.status);
    }
    if (!res.value().has_cap()) {
        return OzError::SystemError;
    }
    return AcquiredGroup{
        .group_id = payload.group_id,
        .device_count = payload.device_count,
        .group_cap = std::move(res.value().received_cap),
    };
}

[[nodiscard]] inline Result<AcquiredDevice> get_group_device(sys::CPtr ep,
                                                             std::uint32_t group_id,
                                                             std::uint32_t index) noexcept {
    const GetGroupDeviceReq req{
        .op = static_cast<std::uint32_t>(Op::GetGroupDevice),
        .group_id = group_id,
        .index = index,
        .reserved = 0,
    };
    auto res = ipc::call_recv_cap<GetGroupDeviceInfoResp>(ep, ipc::pack(req));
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
    return AcquiredDevice{
        .info = payload,
        .dev_cap = std::move(res.value().received_cap),
    };
}

[[nodiscard]] inline Result<AllocatedIrq> alloc_irq(sys::CPtr ep,
                                                    std::uint32_t cpu_id,
                                                    std::uint32_t group_id = NO_GROUP) noexcept {
    const AllocIrqReq req{
        .op = static_cast<std::uint32_t>(Op::AllocIrq),
        .cpu_id = cpu_id,
        .group_id = group_id,
        .reserved = 0,
    };
    auto res = ipc::call_recv_cap<AllocIrqResp>(ep, ipc::pack(req));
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
    return AllocatedIrq{
        .irq_token = payload.irq_token,
        .cpu_id = payload.cpu_id,
        .vector = payload.vector,
        .group_id = payload.group_id,
        .reserved = 0,
        .irq_cap = std::move(res.value().received_cap),
    };
}

[[nodiscard]] inline Result<void> release_irq(sys::CPtr ep, std::uint64_t irq_token) noexcept {
    const ReleaseIrqReq req{
        .op = static_cast<std::uint32_t>(Op::ReleaseIrq),
        .reserved = 0,
        .irq_token = irq_token,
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

[[nodiscard]] inline Result<AcquiredIOPort> acquire_ioport_range(
    sys::CPtr ep,
    std::uint16_t base_port,
    std::uint32_t count,
    std::uint32_t group_id = NO_GROUP,
    std::uint32_t owner_tag = 0) noexcept {
    const AcquireIOPortRangeReq req{
        .op = static_cast<std::uint32_t>(Op::AcquireIOPortRange),
        .count = count,
        .group_id = group_id,
        .owner_tag = owner_tag,
        .base_port = base_port,
        .reserved16 = 0,
        .reserved32 = 0,
    };
    auto res = ipc::call_recv_cap<AcquireIOPortRangeResp>(ep, ipc::pack(req));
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
    return AcquiredIOPort{
        .port_token = payload.port_token,
        .count = payload.count,
        .group_id = payload.group_id,
        .base_port = payload.base_port,
        .reserved16 = 0,
        .reserved32 = 0,
        .ioport_cap = std::move(res.value().received_cap),
    };
}

[[nodiscard]] inline Result<void> release_ioport_range(sys::CPtr ep,
                                                       std::uint64_t port_token) noexcept {
    const ReleaseIOPortRangeReq req{
        .op = static_cast<std::uint32_t>(Op::ReleaseIOPortRange),
        .reserved = 0,
        .port_token = port_token,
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

[[nodiscard]] inline Result<AcquiredFrameBuffer> acquire_framebuffer(sys::CPtr ep) noexcept {
    const AcquireFrameBufferReq req{};
    auto res = ipc::call_recv_cap<AcquireFrameBufferResp>(ep, ipc::pack(req));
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
    return AcquiredFrameBuffer{
        .phys_addr = payload.phys_addr,
        .size_bytes = payload.size_bytes,
        .width = payload.width,
        .height = payload.height,
        .fb_cap = std::move(res.value().received_cap),
    };
}

[[nodiscard]] inline Result<void> release_framebuffer(sys::CPtr ep) noexcept {
    const ReleaseFrameBufferReq req{};
    auto res = ipc::call<StatusResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<BeginResetResp> begin_reset(sys::CPtr ep,
                                                        std::uint32_t group_id) noexcept {
    const ResetGroupReq req{
        .op = static_cast<std::uint32_t>(Op::BeginReset),
        .group_id = group_id,
    };
    auto res = ipc::call<BeginResetResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<FinishResetResp> finish_reset(sys::CPtr ep,
                                                          std::uint32_t group_id) noexcept {
    const ResetGroupReq req{
        .op = static_cast<std::uint32_t>(Op::FinishReset),
        .group_id = group_id,
    };
    auto res = ipc::call<FinishResetResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    return res.value();
}

} // namespace client

} // namespace oz::hwman
