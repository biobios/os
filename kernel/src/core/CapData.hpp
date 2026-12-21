#pragma once

#include <oz/CapabilityTypes.hpp>
#include <cstdint>
#include <type_traits>

namespace oz {

class PageTableObject;
class IOPageTableObject;
class RamObject;
class CNode;
class IRQHandler;
class Endpoint;
class Notification;
class Thread;
struct IommuGroupEntry;
struct PciDeviceEntry;
#ifndef OZ_TESTING_KERNEL_CNODE
using TCB = Thread;
class SchedNode;
#endif

constexpr std::uint32_t FRAME_FLAG_IS_DEVICE = 1u << 0;

// Type-safe Capability Data Layouts (32 bytes each)
struct FrameData {
    std::uintptr_t  phys_base;    // 8 bytes: 4KB aligned physical base address
    std::uint32_t   page_count;   // 4 bytes: contiguous 4KB page count
    std::uint32_t   frame_flags;  // 4 bytes: bit0 = FRAME_FLAG_IS_DEVICE
    PciDeviceEntry* owner_device; // 8 bytes: BAR Frame owner device (nullptr for RAM/FB)
    std::uint64_t   reserved;     // 8 bytes
};

struct PageTableData {
    PageTableObject* self_pt;      // 8 bytes: PageTableObject*
    std::uint64_t    reserved[2];  // 16 bytes
    void*            binding_owner; // [24..31] cap_bind_slot() 予約領域
};
static_assert(__builtin_offsetof(PageTableData, binding_owner) == 24);

struct IOPageTableData {
    IOPageTableObject* table;         // [0..7]
    std::uint64_t      reserved[2];   // [8..23]
    void*              binding_owner; // [24..31] cap_bind_slot() 予約領域
};
static_assert(sizeof(IOPageTableData) == 32);
static_assert(__builtin_offsetof(IOPageTableData, binding_owner) == 24);

struct RamData {
    RamObject*    ram;          // 8 bytes: RamObject*
    std::uint64_t reserved[3];  // 24 bytes
};

struct IOPortData {
    std::uint16_t base_port;
    std::uint16_t reserved16;
    std::uint32_t port_count;
    std::uint64_t reserved64[3];
};

struct IRQHandlerData {
    std::uint64_t vector;
    IRQHandler*   handler;
    std::uint64_t reserved;
    void*         binding_owner; // [24..31] cap_bind_slot() 予約領域
};
static_assert(__builtin_offsetof(IRQHandlerData, binding_owner) == 24);

struct CNodeData {
    CNode*        cnode;
    std::uint64_t guard_val;
    std::uint8_t  guard_size;
    std::uint8_t  reserved_pad[7];
    std::uint64_t reserved;
};

struct TcbData {
    TCB*          tcb;
    std::uint64_t badge;
    std::uint64_t reserved[2];
};

// 受信エンドポイント用スロットデータ (32 bytes)
struct RecvEndpointData {
    Endpoint*     endpoint;      // カーネルオブジェクトへのポインタ (8 bytes)
    std::uint64_t reserved[3];   // 将来の拡張用 (24 bytes)
};
static_assert(sizeof(RecvEndpointData) == 32);

// 送信エンドポイント用スロットデータ (32 bytes)
struct SendEndpointData {
    Endpoint*     endpoint;      // カーネルオブジェクトへのポインタ (8 bytes)
    std::uint64_t badge;         // クライアント識別バッジ (8 bytes)
    std::uint64_t mode;          // 動作モード (ChannelMode) (8 bytes)
    void*         binding_owner; // [24..31] cap_bind_slot() 予約領域
};
static_assert(sizeof(SendEndpointData) == 32);
static_assert(__builtin_offsetof(SendEndpointData, binding_owner) == 24);

using EndpointData = SendEndpointData; // 互換用

// 受信・管理通知用スロットデータ (32 bytes)
struct RecvNotificationData {
    Notification* notification;  // [0..7]
    std::uint64_t reserved[3];   // [8..31]
};
static_assert(sizeof(RecvNotificationData) == 32);

// 送信・通知先専用スロットデータ (32 bytes)
struct SendNotificationData {
    Notification* notification;  // [0..7]
    std::uint64_t mask[2];       // [8..23] 128-bit signal mask ([0]=lo, [1]=hi)
    std::uint64_t reserved;      // [24..31] binding_owner は持たない
};
static_assert(sizeof(SendNotificationData) == 32);

struct SchedNodeData {
    SchedNode*        sched_node;
    std::uint64_t badge;
    std::uint64_t reserved;
    void*         binding_owner; // [24..31] cap_bind_slot() 予約領域
};
static_assert(__builtin_offsetof(SchedNodeData, binding_owner) == 24);

struct PlaceholderData {
    Thread*       owner_thread;
    std::uint64_t reserved[3];
};

struct DeviceControlData {
    std::uint8_t reserved[32];
};
static_assert(sizeof(DeviceControlData) == 32);

struct IommuGroupData {
    IommuGroupEntry* group;       // [0..7]
    std::uint32_t    group_id;    // [8..11]
    std::uint8_t     reserved[20];
};
static_assert(sizeof(IommuGroupData) == 32);

struct DeviceData {
    PciDeviceEntry*  device;      // [0..7]
    std::uint32_t    segment_bdf; // [8..11]
    std::uint8_t     reserved[20];
};
static_assert(sizeof(DeviceData) == 32);

static_assert(sizeof(FrameData) == 32);
static_assert(sizeof(PageTableData) == 32);
static_assert(sizeof(RamData) == 32);
static_assert(sizeof(IOPortData) == 32);
static_assert(sizeof(IRQHandlerData) == 32);
static_assert(sizeof(CNodeData) == 32);
static_assert(sizeof(TcbData) == 32);
static_assert(sizeof(RecvEndpointData) == 32);
static_assert(sizeof(SendEndpointData) == 32);
static_assert(sizeof(RecvNotificationData) == 32);
static_assert(sizeof(SendNotificationData) == 32);
static_assert(sizeof(SchedNodeData) == 32);
static_assert(sizeof(PlaceholderData) == 32);

template <typename T>
concept ValidCapData = (sizeof(std::remove_const_t<T>) <= 32) && (alignof(std::remove_const_t<T>) <= 8);

template <CapType ExpectedType, typename ObjectRightT = void>
struct CapTraitsBase {
    static constexpr CapType expected_type = ExpectedType;
    using ObjectRight = ObjectRightT;
    static_assert(std::is_void_v<ObjectRight> || ObjectRightEnum<ObjectRight>,
                  "ObjectRight must be void or satisfy ObjectRightEnum");
    static constexpr bool matches(CapType t) {
        return t == ExpectedType;
    }
};

template <typename T>
struct CapTraits;

template <> struct CapTraits<FrameData>           : CapTraitsBase<CapType::Frame, ObjectRights::Memory> {};
template <> struct CapTraits<RamData>             : CapTraitsBase<CapType::Ram, ObjectRights::Ram> {};
template <> struct CapTraits<IOPortData>          : CapTraitsBase<CapType::IOPort, ObjectRights::IOPort> {};
template <> struct CapTraits<IRQHandlerData>      : CapTraitsBase<CapType::IRQHandler, ObjectRights::IRQHandler> {};
template <> struct CapTraits<CNodeData>           : CapTraitsBase<CapType::CNode, ObjectRights::CNode> {};
template <> struct CapTraits<TcbData>             : CapTraitsBase<CapType::TCB, ObjectRights::Tcb> {};
template <> struct CapTraits<RecvEndpointData>    : CapTraitsBase<CapType::RecvEndpoint, ObjectRights::RecvEndpoint> {};
template <> struct CapTraits<SendEndpointData>    : CapTraitsBase<CapType::SendEndpoint, void> {};
template <> struct CapTraits<RecvNotificationData> : CapTraitsBase<CapType::RecvNotification, ObjectRights::RecvNotification> {};
template <> struct CapTraits<SendNotificationData> : CapTraitsBase<CapType::SendNotification, void> {};
template <> struct CapTraits<SchedNodeData>           : CapTraitsBase<CapType::SchedNode, ObjectRights::SchedNode> {};
template <> struct CapTraits<PlaceholderData>     : CapTraitsBase<CapType::Placeholder, void> {};
template <> struct CapTraits<IOPageTableData>     : CapTraitsBase<CapType::IOPageTable, ObjectRights::IOPageTable> {};
template <> struct CapTraits<DeviceControlData>   : CapTraitsBase<CapType::DeviceControl, void> {};
template <> struct CapTraits<IommuGroupData>      : CapTraitsBase<CapType::IommuGroup, ObjectRights::IommuGroup> {};
template <> struct CapTraits<DeviceData>          : CapTraitsBase<CapType::Device, ObjectRights::Device> {};

// PageTableData: PageTable と VSpace (Level 4) の両方に合致
template <>
struct CapTraits<PageTableData> {
    static constexpr CapType expected_type = CapType::PageTable;
    using ObjectRight = ObjectRights::PageTable;
    static_assert(std::is_void_v<ObjectRight> || ObjectRightEnum<ObjectRight>,
                  "ObjectRight must be void or satisfy ObjectRightEnum");
    static constexpr bool matches(CapType t) {
        return t == CapType::PageTable || t == CapType::VSpace;
    }
};

} // namespace oz
