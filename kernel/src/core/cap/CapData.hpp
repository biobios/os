#pragma once

#include <oz/CapabilityTypes.hpp>
#include "core/cap/RefPtr.hpp"
#include <cstdint>
#include <type_traits>
#include <utility>

namespace oz {

class IRQHandler;
struct CpuLocal;
struct IoApicGsiEntry;
using TCB = Thread;

template <typename DataType>
class CapSlotOf;
template <typename DataType>
class CapSlotRefOf;

struct BoundVSpaceData;
struct BoundFaultEpData;
struct BoundOwnSchedData;
struct BoundCalleeSchedData;
struct BoundCallerSchedData;
struct BoundSchedTcbData;
struct BoundIrqSchedData;
struct BoundIoasData;
struct BoundDeviceIrqData;
struct BoundCpuBaseSchedData;
struct BoundLegacyIrqData;
struct BoundSendWaiterData;
struct BoundRecvWaiterData;
struct BoundNotifWaiterData;

constexpr std::uint32_t FRAME_FLAG_IS_DEVICE = 1u << 0;

// ============================================================================
// Type-safe Capability Data Layouts (32 bytes each, standard-layout, RAII)
// ============================================================================

// --- Rule of Zero (RefPtr 導入のみで手書きデストラクタ不要: 14 種) ---

struct FrameData {
    std::uintptr_t         phys_base{0};     // 8 bytes: 4KB aligned physical base address
    std::uint32_t          page_count{0};    // 4 bytes: contiguous 4KB page count
    std::uint32_t          frame_flags{0};   // 4 bytes: bit0 = FRAME_FLAG_IS_DEVICE
    RefPtr<PciDeviceEntry> owner_device{};   // 8 bytes: BAR Frame owner device (nullptr for RAM/FB)
    RefPtr<RamObject>      owner_ram{};      // 8 bytes: parent RamObject (nullptr for BAR/boot frames)

    FrameData(std::uintptr_t phys, std::uint32_t pages, std::uint32_t flags = 0,
              RefPtr<PciDeviceEntry> owner = {}, RefPtr<RamObject> ram = {}) noexcept
        : phys_base(phys),
          page_count(pages),
          frame_flags(flags),
          owner_device(std::move(owner)),
          owner_ram(std::move(ram)) {}

    FrameData(const FrameData&)            = default;
    FrameData(FrameData&&) noexcept        = default;
    FrameData& operator=(const FrameData&) = delete;
    FrameData& operator=(FrameData&&)      = delete;
    ~FrameData()                           = default;
};

struct PageTableData {
    RefPtr<PageTableObject> self_pt{};       // 8 bytes
    std::uint64_t           reserved[3]{};   // 24 bytes

    explicit PageTableData(RefPtr<PageTableObject> pt) noexcept
        : self_pt(std::move(pt)) {}

    PageTableData(const PageTableData&)            = default;
    PageTableData(PageTableData&&) noexcept        = default;
    PageTableData& operator=(const PageTableData&) = delete;
    PageTableData& operator=(PageTableData&&)      = delete;
    ~PageTableData()                               = default;

    [[nodiscard]] static CapSlotOf<BoundVSpaceData> create_bound_vspace(
        CapSlotRefOf<PageTableData>& self, Thread* owner);
};

struct IOPageTableData {
    RefPtr<IOPageTableObject> table{};       // 8 bytes
    std::uint64_t             reserved[3]{}; // 24 bytes

    explicit IOPageTableData(RefPtr<IOPageTableObject> t) noexcept
        : table(std::move(t)) {}

    IOPageTableData(const IOPageTableData&)            = default;
    IOPageTableData(IOPageTableData&&) noexcept        = default;
    IOPageTableData& operator=(const IOPageTableData&) = delete;
    IOPageTableData& operator=(IOPageTableData&&)      = delete;
    ~IOPageTableData()                                 = default;

    [[nodiscard]] static CapSlotOf<BoundIoasData> create_bound_ioas(
        CapSlotRefOf<IOPageTableData>& self, IommuGroupEntry* owner);
};

struct RamData {
    RefPtr<RamObject> ram{};                 // 8 bytes
    std::uint64_t     reserved[3]{};         // 24 bytes

    explicit RamData(RefPtr<RamObject> r) noexcept
        : ram(std::move(r)) {}

    RamData(const RamData&)            = default;
    RamData(RamData&&) noexcept        = default;
    RamData& operator=(const RamData&) = delete;
    RamData& operator=(RamData&&)      = delete;
    ~RamData()                         = default;
};

struct CNodeData {
    RefPtr<CNode> cnode{};                   // 8 bytes
    std::uint64_t guard_val{0};              // 8 bytes
    std::uint8_t  guard_size{0};             // 1 byte
    std::uint8_t  reserved_pad[7]{};         // 7 bytes
    std::uint64_t reserved{0};               // 8 bytes

    explicit CNodeData(RefPtr<CNode> cn, std::uint64_t gval = 0, std::uint8_t gsize = 0) noexcept
        : cnode(std::move(cn)), guard_val(gval), guard_size(gsize) {}

    CNodeData(const CNodeData&)            = default;
    CNodeData(CNodeData&&) noexcept        = default;
    CNodeData& operator=(const CNodeData&) = delete;
    CNodeData& operator=(CNodeData&&)      = delete;
    ~CNodeData()                           = default;
};

struct TcbData {
    RefPtr<Thread> tcb{};                    // 8 bytes
    std::uint64_t  badge{0};                 // 8 bytes
    std::uint64_t  reserved[2]{};            // 16 bytes

    explicit TcbData(RefPtr<Thread> t, std::uint64_t b = 0) noexcept
        : tcb(std::move(t)), badge(b) {}

    TcbData(const TcbData&)            = default;
    TcbData(TcbData&&) noexcept        = default;
    TcbData& operator=(const TcbData&) = delete;
    TcbData& operator=(TcbData&&)      = delete;
    ~TcbData()                         = default;

    [[nodiscard]] static CapSlotOf<BoundSchedTcbData> create_bound_sched_tcb(
        CapSlotRefOf<TcbData>& self, SchedNode* owner);
};

// 送信・通知先専用スロットデータ (32 bytes)
struct SendNotificationData {
    RefPtr<Notification> notification{};     // [0..7]
    std::uint64_t        mask[2]{};          // [8..23] 128-bit signal mask ([0]=lo, [1]=hi)
    std::uint64_t        reserved{0};        // [24..31]

    explicit SendNotificationData(RefPtr<Notification> n,
                                  std::uint64_t lo = 0, std::uint64_t hi = 0) noexcept
        : notification(std::move(n)), mask{lo, hi} {}

    SendNotificationData(const SendNotificationData&)            = default;
    SendNotificationData(SendNotificationData&&) noexcept        = default;
    SendNotificationData& operator=(const SendNotificationData&) = delete;
    SendNotificationData& operator=(SendNotificationData&&)      = delete;
    ~SendNotificationData()                                      = default;

    [[nodiscard]] static CapSlotOf<SendNotificationData> create_bound_notif(
        CapSlotRefOf<SendNotificationData>& self, NotifMask default_mask);
};

struct SchedNodeData {
    RefPtr<SchedNode> sched_node{};          // 8 bytes
    std::uint64_t     badge{0};              // 8 bytes
    std::uint64_t     reserved[2]{};         // 16 bytes

    explicit SchedNodeData(RefPtr<SchedNode> s, std::uint64_t b = 0) noexcept
        : sched_node(std::move(s)), badge(b) {}

    SchedNodeData(const SchedNodeData&)            = default;
    SchedNodeData(SchedNodeData&&) noexcept        = default;
    SchedNodeData& operator=(const SchedNodeData&) = delete;
    SchedNodeData& operator=(SchedNodeData&&)      = delete;
    ~SchedNodeData()                               = default;

    [[nodiscard]] static CapSlotOf<BoundOwnSchedData> create_bound_own_sched(
        CapSlotRefOf<SchedNodeData>& self, Thread* owner);
    [[nodiscard]] static CapSlotOf<BoundCalleeSchedData> create_bound_callee_sched(
        CapSlotRefOf<SchedNodeData>& self, SchedNode* owner);
    [[nodiscard]] static CapSlotOf<BoundCallerSchedData> create_bound_caller_sched(
        CapSlotRefOf<SchedNodeData>& self, SchedNode* owner);
    [[nodiscard]] static CapSlotOf<BoundIrqSchedData> create_bound_irq_sched(
        CapSlotRefOf<SchedNodeData>& self, IRQHandler* owner);
    [[nodiscard]] static CapSlotOf<BoundCpuBaseSchedData> create_bound_cpu_base_sched(
        CapSlotRefOf<SchedNodeData>& self, std::uint32_t cpu_id, CpuLocal* owner);
};

struct IommuGroupData {
    RefPtr<IommuGroupEntry> group{};         // [0..7]
    std::uint32_t           group_id{0};     // [8..11]
    std::uint8_t            reserved[20]{};  // [12..31]

    IommuGroupData(RefPtr<IommuGroupEntry> g, std::uint32_t id) noexcept
        : group(std::move(g)), group_id(id) {}

    IommuGroupData(const IommuGroupData&)            = default;
    IommuGroupData(IommuGroupData&&) noexcept        = default;
    IommuGroupData& operator=(const IommuGroupData&) = delete;
    IommuGroupData& operator=(IommuGroupData&&)      = delete;
    ~IommuGroupData()                                = default;
};

struct DeviceData {
    RefPtr<PciDeviceEntry> device{};         // [0..7]
    std::uint32_t          segment_bdf{0};   // [8..11]
    std::uint8_t           reserved[20]{};   // [12..31]

    DeviceData(RefPtr<PciDeviceEntry> d, std::uint32_t bdf) noexcept
        : device(std::move(d)), segment_bdf(bdf) {}

    DeviceData(const DeviceData&)            = default;
    DeviceData(DeviceData&&) noexcept        = default;
    DeviceData& operator=(const DeviceData&) = delete;
    DeviceData& operator=(DeviceData&&)      = delete;
    ~DeviceData()                            = default;
};

// --- 所有リソースなし (2 種) ---

struct IOPortData {
    std::uint16_t base_port{0};
    std::uint16_t reserved16{0};
    std::uint32_t port_count{0};
    std::uint64_t reserved64[3]{};

    IOPortData(std::uint16_t base, std::uint32_t count) noexcept
        : base_port(base), port_count(count) {}

    IOPortData(const IOPortData&)            = default;
    IOPortData(IOPortData&&) noexcept        = default;
    IOPortData& operator=(const IOPortData&) = delete;
    IOPortData& operator=(IOPortData&&)      = delete;
    ~IOPortData()                            = default;
};

struct DeviceControlData {
    std::uint8_t reserved[32]{};

    DeviceControlData()                                  = default;
    DeviceControlData(const DeviceControlData&)          = default;
    DeviceControlData(DeviceControlData&&) noexcept      = default;
    DeviceControlData& operator=(const DeviceControlData&) = delete;
    DeviceControlData& operator=(DeviceControlData&&)    = delete;
    ~DeviceControlData()                                 = default;
};

struct CpuControlData {
    std::uint8_t reserved[32]{};

    CpuControlData()                               = default;
    CpuControlData(const CpuControlData&)          = default;
    CpuControlData(CpuControlData&&) noexcept      = default;
    CpuControlData& operator=(const CpuControlData&) = delete;
    CpuControlData& operator=(CpuControlData&&)    = delete;
    ~CpuControlData()                              = default;
};

struct CpuCoreData {
    std::uint32_t cpu_id{0};
    std::uint32_t reserved32{0};
    std::uint64_t reserved64[3]{};

    explicit CpuCoreData(std::uint32_t id) noexcept
        : cpu_id(id) {}

    CpuCoreData(const CpuCoreData&)            = default;
    CpuCoreData(CpuCoreData&&) noexcept        = default;
    CpuCoreData& operator=(const CpuCoreData&) = delete;
    CpuCoreData& operator=(CpuCoreData&&)      = delete;
    ~CpuCoreData()                             = default;
};

// --- 固有ライフサイクルフックなしの通常型 (5 種: Rule of Zero) ---

struct RecvEndpointData {
    RefPtr<Endpoint> endpoint{};             // [0..7]
    std::uint64_t    reserved[3]{};          // [8..31]

    explicit RecvEndpointData(RefPtr<Endpoint> ep) noexcept
        : endpoint(std::move(ep)) {}

    RecvEndpointData(const RecvEndpointData&)            = default;
    RecvEndpointData(RecvEndpointData&&) noexcept        = default;
    RecvEndpointData& operator=(const RecvEndpointData&) = delete;
    RecvEndpointData& operator=(RecvEndpointData&&)      = delete;
    ~RecvEndpointData()                                  = default;

    [[nodiscard]] static CapSlotOf<BoundRecvWaiterData> create_bound_recv_waiter(
        CapSlotRefOf<RecvEndpointData>& self, Thread* owner);
};

struct SendEndpointData {
    RefPtr<Endpoint> endpoint{};             // [0..7]
    std::uint64_t    badge{0};               // [8..15] クライアント識別バッジ
    std::uint64_t    mode{0};                // [16..23] 動作モード (ChannelMode)
    std::uint64_t    reserved{0};            // [24..31]

    explicit SendEndpointData(RefPtr<Endpoint> ep,
                              std::uint64_t b = 0, std::uint64_t m = 0) noexcept
        : endpoint(std::move(ep)), badge(b), mode(m) {}

    SendEndpointData(const SendEndpointData&)            = default;
    SendEndpointData(SendEndpointData&&) noexcept        = default;
    SendEndpointData& operator=(const SendEndpointData&) = delete;
    SendEndpointData& operator=(SendEndpointData&&)      = delete;
    ~SendEndpointData()                                  = default;

    [[nodiscard]] static CapSlotOf<BoundFaultEpData> create_bound_fault_ep(
        CapSlotRefOf<SendEndpointData>& self, Thread* owner);
    [[nodiscard]] static CapSlotOf<BoundSendWaiterData> create_bound_send_waiter(
        CapSlotRefOf<SendEndpointData>& self, Thread* owner);
};

using EndpointData = SendEndpointData; // 互換用

struct RecvNotificationData {
    RefPtr<Notification> notification{};     // [0..7]
    std::uint64_t        reserved[3]{};      // [8..31]

    explicit RecvNotificationData(RefPtr<Notification> n) noexcept
        : notification(std::move(n)) {}

    RecvNotificationData(const RecvNotificationData&)            = default;
    RecvNotificationData(RecvNotificationData&&) noexcept        = default;
    RecvNotificationData& operator=(const RecvNotificationData&) = delete;
    RecvNotificationData& operator=(RecvNotificationData&&)      = delete;
    ~RecvNotificationData()                                      = default;

    [[nodiscard]] static CapSlotOf<BoundNotifWaiterData> create_bound_notif_waiter(
        CapSlotRefOf<RecvNotificationData>& self, Thread* owner);
};

struct IRQHandlerData {
    std::uint64_t vector{0};
    IRQHandler*   handler{nullptr};
    std::uint64_t reserved[2]{};

    IRQHandlerData(std::uint64_t vec, IRQHandler* h) noexcept;
    IRQHandlerData(const IRQHandlerData&)            = default;
    IRQHandlerData(IRQHandlerData&&) noexcept        = default;
    IRQHandlerData& operator=(const IRQHandlerData&) = delete;
    IRQHandlerData& operator=(IRQHandlerData&&)      = delete;
    ~IRQHandlerData()                                = default;

    [[nodiscard]] static CapSlotOf<BoundDeviceIrqData> create_bound_device_irq(
        CapSlotRefOf<IRQHandlerData>& self, PciDeviceEntry* owner);
    [[nodiscard]] static CapSlotOf<BoundLegacyIrqData> create_bound_legacy_irq(
        CapSlotRefOf<IRQHandlerData>& self, std::uint32_t gsi, IoApicGsiEntry* owner);
};

// --- 固有ライフサイクルフックを持つ通常型 (1 種: move-only, 定義は CapData.cpp) ---

struct PlaceholderData {
    Thread*       owner_thread{nullptr};
    std::uint64_t reserved[3]{};

    explicit PlaceholderData(Thread* owner) noexcept
        : owner_thread(owner) {}
    PlaceholderData(const PlaceholderData&) = delete;
    PlaceholderData(PlaceholderData&& other) noexcept
        : owner_thread(other.owner_thread) {
        other.owner_thread = nullptr;
    }
    PlaceholderData& operator=(const PlaceholderData&) = delete;
    PlaceholderData& operator=(PlaceholderData&&)      = delete;
    ~PlaceholderData();
};

// --- フック付きバインディング専用データ型 (12 種: move-only, 定義は CapData.cpp) ---

struct BoundVSpaceData {
    RefPtr<PageTableObject> self_pt{};
    std::uint64_t           reserved[2]{};
    Thread*                 owner{nullptr};

    BoundVSpaceData(RefPtr<PageTableObject> pt, Thread* own) noexcept
        : self_pt(std::move(pt)), owner(own) {}
    BoundVSpaceData(const BoundVSpaceData&) = delete;
    BoundVSpaceData(BoundVSpaceData&& other) noexcept
        : self_pt(std::move(other.self_pt)), owner(other.owner) {
        other.owner = nullptr;
    }
    BoundVSpaceData& operator=(const BoundVSpaceData&) = delete;
    BoundVSpaceData& operator=(BoundVSpaceData&&)      = delete;
    ~BoundVSpaceData();
};

struct BoundFaultEpData {
    RefPtr<Endpoint> endpoint{};
    std::uint64_t    badge{0};
    std::uint64_t    mode{0};
    Thread*          owner{nullptr};

    BoundFaultEpData(RefPtr<Endpoint> ep, std::uint64_t b, std::uint64_t m, Thread* own) noexcept
        : endpoint(std::move(ep)), badge(b), mode(m), owner(own) {}
    BoundFaultEpData(const BoundFaultEpData&) = delete;
    BoundFaultEpData(BoundFaultEpData&& other) noexcept
        : endpoint(std::move(other.endpoint)),
          badge(other.badge),
          mode(other.mode),
          owner(other.owner) {
        other.owner = nullptr;
    }
    BoundFaultEpData& operator=(const BoundFaultEpData&) = delete;
    BoundFaultEpData& operator=(BoundFaultEpData&&)      = delete;
    ~BoundFaultEpData();
};

struct BoundOwnSchedData {
    RefPtr<SchedNode> sched_node{};
    std::uint64_t     badge{0};
    std::uint64_t     reserved{0};
    Thread*           owner{nullptr};

    BoundOwnSchedData(RefPtr<SchedNode> s, std::uint64_t b, Thread* own) noexcept
        : sched_node(std::move(s)), badge(b), owner(own) {}
    BoundOwnSchedData(const BoundOwnSchedData&) = delete;
    BoundOwnSchedData(BoundOwnSchedData&& other) noexcept
        : sched_node(std::move(other.sched_node)),
          badge(other.badge),
          owner(other.owner) {
        other.owner = nullptr;
    }
    BoundOwnSchedData& operator=(const BoundOwnSchedData&) = delete;
    BoundOwnSchedData& operator=(BoundOwnSchedData&&)      = delete;
    ~BoundOwnSchedData();
};

struct BoundCalleeSchedData {
    RefPtr<SchedNode> sched_node{};
    std::uint64_t     badge{0};
    std::uint64_t     reserved{0};
    SchedNode*        owner{nullptr};

    BoundCalleeSchedData(RefPtr<SchedNode> s, std::uint64_t b, SchedNode* own) noexcept
        : sched_node(std::move(s)), badge(b), owner(own) {}
    BoundCalleeSchedData(const BoundCalleeSchedData&) = delete;
    BoundCalleeSchedData(BoundCalleeSchedData&& other) noexcept
        : sched_node(std::move(other.sched_node)),
          badge(other.badge),
          owner(other.owner) {
        other.owner = nullptr;
    }
    BoundCalleeSchedData& operator=(const BoundCalleeSchedData&) = delete;
    BoundCalleeSchedData& operator=(BoundCalleeSchedData&&)      = delete;
    ~BoundCalleeSchedData();
};

struct BoundCallerSchedData {
    RefPtr<SchedNode> sched_node{};
    std::uint64_t     badge{0};
    std::uint64_t     reserved{0};
    SchedNode*        owner{nullptr};

    BoundCallerSchedData(RefPtr<SchedNode> s, std::uint64_t b, SchedNode* own) noexcept
        : sched_node(std::move(s)), badge(b), owner(own) {}
    BoundCallerSchedData(const BoundCallerSchedData&) = delete;
    BoundCallerSchedData(BoundCallerSchedData&& other) noexcept
        : sched_node(std::move(other.sched_node)),
          badge(other.badge),
          owner(other.owner) {
        other.owner = nullptr;
    }
    BoundCallerSchedData& operator=(const BoundCallerSchedData&) = delete;
    BoundCallerSchedData& operator=(BoundCallerSchedData&&)      = delete;
    ~BoundCallerSchedData();
};

struct BoundSchedTcbData {
    RefPtr<Thread> thread{};       // own_sched 所有者である Thread への所有参照
    std::uint64_t  reserved[2]{};
    SchedNode*     owner{nullptr}; // このスロットを保持する SchedNode

    BoundSchedTcbData(RefPtr<Thread> t, SchedNode* own) noexcept
        : thread(std::move(t)), owner(own) {}
    BoundSchedTcbData(const BoundSchedTcbData&) = delete;
    BoundSchedTcbData(BoundSchedTcbData&& other) noexcept
        : thread(std::move(other.thread)), owner(other.owner) {
        other.owner = nullptr;
    }
    BoundSchedTcbData& operator=(const BoundSchedTcbData&) = delete;
    BoundSchedTcbData& operator=(BoundSchedTcbData&&)      = delete;
    ~BoundSchedTcbData();
};

struct BoundIrqSchedData {
    RefPtr<SchedNode> sched_node{};
    std::uint64_t     badge{0};
    std::uint64_t     reserved{0};
    IRQHandler*       owner{nullptr};

    BoundIrqSchedData(RefPtr<SchedNode> s, std::uint64_t b, IRQHandler* own) noexcept
        : sched_node(std::move(s)), badge(b), owner(own) {}
    BoundIrqSchedData(const BoundIrqSchedData&) = delete;
    BoundIrqSchedData(BoundIrqSchedData&& other) noexcept
        : sched_node(std::move(other.sched_node)),
          badge(other.badge),
          owner(other.owner) {
        other.owner = nullptr;
    }
    BoundIrqSchedData& operator=(const BoundIrqSchedData&) = delete;
    BoundIrqSchedData& operator=(BoundIrqSchedData&&)      = delete;
    ~BoundIrqSchedData();
};

struct BoundIoasData {
    RefPtr<IOPageTableObject> table{};
    std::uint64_t             reserved[2]{};
    IommuGroupEntry*          owner{nullptr};

    BoundIoasData(RefPtr<IOPageTableObject> t, IommuGroupEntry* own) noexcept
        : table(std::move(t)), owner(own) {}
    BoundIoasData(const BoundIoasData&) = delete;
    BoundIoasData(BoundIoasData&& other) noexcept
        : table(std::move(other.table)), owner(other.owner) {
        other.owner = nullptr;
    }
    BoundIoasData& operator=(const BoundIoasData&) = delete;
    BoundIoasData& operator=(BoundIoasData&&)      = delete;
    ~BoundIoasData();
};

struct BoundDeviceIrqData {
    std::uint64_t   vector{0};
    IRQHandler*     handler{nullptr};
    std::uint64_t   reserved{0};
    PciDeviceEntry* owner{nullptr};

    BoundDeviceIrqData(std::uint64_t vec, IRQHandler* h, PciDeviceEntry* own) noexcept;
    BoundDeviceIrqData(const BoundDeviceIrqData&) = delete;
    BoundDeviceIrqData(BoundDeviceIrqData&& other) noexcept
        : vector(other.vector),
          handler(other.handler),
          owner(other.owner) {
        other.handler = nullptr;
        other.owner = nullptr;
    }
    BoundDeviceIrqData& operator=(const BoundDeviceIrqData&) = delete;
    BoundDeviceIrqData& operator=(BoundDeviceIrqData&&)      = delete;
    ~BoundDeviceIrqData();
};

struct BoundCpuBaseSchedData {
    RefPtr<SchedNode> sched_node{};
    std::uint32_t     cpu_id{0};
    std::uint32_t     reserved32{0};
    std::uint64_t     reserved64{0};
    CpuLocal*         owner{nullptr};

    BoundCpuBaseSchedData(RefPtr<SchedNode> s, std::uint32_t cid, CpuLocal* own) noexcept
        : sched_node(std::move(s)), cpu_id(cid), owner(own) {}
    BoundCpuBaseSchedData(const BoundCpuBaseSchedData&) = delete;
    BoundCpuBaseSchedData(BoundCpuBaseSchedData&& other) noexcept
        : sched_node(std::move(other.sched_node)),
          cpu_id(other.cpu_id),
          owner(other.owner) {
        other.owner = nullptr;
    }
    BoundCpuBaseSchedData& operator=(const BoundCpuBaseSchedData&) = delete;
    BoundCpuBaseSchedData& operator=(BoundCpuBaseSchedData&&)      = delete;
    ~BoundCpuBaseSchedData();
};

struct BoundLegacyIrqData {
    std::uint64_t   vector{0};
    IRQHandler*     handler{nullptr};
    std::uint32_t   gsi{0};
    std::uint32_t   reserved32{0};
    IoApicGsiEntry* owner{nullptr};

    BoundLegacyIrqData(std::uint64_t vec, IRQHandler* h, std::uint32_t g, IoApicGsiEntry* own) noexcept;
    BoundLegacyIrqData(const BoundLegacyIrqData&) = delete;
    BoundLegacyIrqData(BoundLegacyIrqData&& other) noexcept
        : vector(other.vector),
          handler(other.handler),
          gsi(other.gsi),
          owner(other.owner) {
        other.handler = nullptr;
        other.owner = nullptr;
    }
    BoundLegacyIrqData& operator=(const BoundLegacyIrqData&) = delete;
    BoundLegacyIrqData& operator=(BoundLegacyIrqData&&)      = delete;
    ~BoundLegacyIrqData();
};

struct BoundSendWaiterData {
    RefPtr<Endpoint> endpoint{};
    Thread*          owner{nullptr};
    std::uint64_t    reserved[2]{};

    BoundSendWaiterData(RefPtr<Endpoint> ep, Thread* own) noexcept
        : endpoint(std::move(ep)), owner(own) {}
    BoundSendWaiterData(const BoundSendWaiterData&) = delete;
    BoundSendWaiterData(BoundSendWaiterData&& other) noexcept
        : endpoint(std::move(other.endpoint)), owner(other.owner) {
        other.owner = nullptr;
    }
    BoundSendWaiterData& operator=(const BoundSendWaiterData&) = delete;
    BoundSendWaiterData& operator=(BoundSendWaiterData&&)      = delete;
    ~BoundSendWaiterData();
};

struct BoundRecvWaiterData {
    RefPtr<Endpoint> endpoint{};
    Thread*          owner{nullptr};
    std::uint64_t    reserved[2]{};

    BoundRecvWaiterData(RefPtr<Endpoint> ep, Thread* own) noexcept
        : endpoint(std::move(ep)), owner(own) {}
    BoundRecvWaiterData(const BoundRecvWaiterData&) = delete;
    BoundRecvWaiterData(BoundRecvWaiterData&& other) noexcept
        : endpoint(std::move(other.endpoint)), owner(other.owner) {
        other.owner = nullptr;
    }
    BoundRecvWaiterData& operator=(const BoundRecvWaiterData&) = delete;
    BoundRecvWaiterData& operator=(BoundRecvWaiterData&&)      = delete;
    ~BoundRecvWaiterData();
};

struct BoundNotifWaiterData {
    RefPtr<Notification> notification{};
    Thread*              owner{nullptr};
    std::uint64_t        reserved[2]{};

    BoundNotifWaiterData(RefPtr<Notification> notif, Thread* own) noexcept
        : notification(std::move(notif)), owner(own) {}
    BoundNotifWaiterData(const BoundNotifWaiterData&) = delete;
    BoundNotifWaiterData(BoundNotifWaiterData&& other) noexcept
        : notification(std::move(other.notification)), owner(other.owner) {
        other.owner = nullptr;
    }
    BoundNotifWaiterData& operator=(const BoundNotifWaiterData&) = delete;
    BoundNotifWaiterData& operator=(BoundNotifWaiterData&&)      = delete;
    ~BoundNotifWaiterData();
};

// --- レイアウト検証 (32B, alignof <= 8, standard-layout) ---

static_assert(sizeof(FrameData) == 32 && alignof(FrameData) <= 8 && __is_standard_layout(FrameData));
static_assert(sizeof(PageTableData) == 32 && alignof(PageTableData) <= 8 && __is_standard_layout(PageTableData));
static_assert(sizeof(IOPageTableData) == 32 && alignof(IOPageTableData) <= 8 && __is_standard_layout(IOPageTableData));
static_assert(sizeof(RamData) == 32 && alignof(RamData) <= 8 && __is_standard_layout(RamData));
static_assert(sizeof(IOPortData) == 32 && alignof(IOPortData) <= 8 && __is_standard_layout(IOPortData));
static_assert(sizeof(IRQHandlerData) == 32 && alignof(IRQHandlerData) <= 8 && __is_standard_layout(IRQHandlerData));
static_assert(sizeof(CNodeData) == 32 && alignof(CNodeData) <= 8 && __is_standard_layout(CNodeData));
static_assert(sizeof(TcbData) == 32 && alignof(TcbData) <= 8 && __is_standard_layout(TcbData));
static_assert(sizeof(RecvEndpointData) == 32 && alignof(RecvEndpointData) <= 8 && __is_standard_layout(RecvEndpointData));
static_assert(sizeof(SendEndpointData) == 32 && alignof(SendEndpointData) <= 8 && __is_standard_layout(SendEndpointData));
static_assert(sizeof(RecvNotificationData) == 32 && alignof(RecvNotificationData) <= 8 && __is_standard_layout(RecvNotificationData));
static_assert(sizeof(SendNotificationData) == 32 && alignof(SendNotificationData) <= 8 && __is_standard_layout(SendNotificationData));
static_assert(sizeof(PlaceholderData) == 32 && alignof(PlaceholderData) <= 8 && __is_standard_layout(PlaceholderData));
static_assert(sizeof(DeviceControlData) == 32 && alignof(DeviceControlData) <= 8 && __is_standard_layout(DeviceControlData));
static_assert(sizeof(CpuControlData) == 32 && alignof(CpuControlData) <= 8 && __is_standard_layout(CpuControlData));
static_assert(sizeof(CpuCoreData) == 32 && alignof(CpuCoreData) <= 8 && __is_standard_layout(CpuCoreData));
static_assert(sizeof(IommuGroupData) == 32 && alignof(IommuGroupData) <= 8 && __is_standard_layout(IommuGroupData));
static_assert(sizeof(DeviceData) == 32 && alignof(DeviceData) <= 8 && __is_standard_layout(DeviceData));
static_assert(sizeof(BoundVSpaceData) == 32 && alignof(BoundVSpaceData) <= 8 && __is_standard_layout(BoundVSpaceData));
static_assert(sizeof(BoundFaultEpData) == 32 && alignof(BoundFaultEpData) <= 8 && __is_standard_layout(BoundFaultEpData));
static_assert(sizeof(BoundIoasData) == 32 && alignof(BoundIoasData) <= 8 && __is_standard_layout(BoundIoasData));
static_assert(sizeof(BoundDeviceIrqData) == 32 && alignof(BoundDeviceIrqData) <= 8 && __is_standard_layout(BoundDeviceIrqData));
static_assert(sizeof(BoundCpuBaseSchedData) == 32 && alignof(BoundCpuBaseSchedData) <= 8 && __is_standard_layout(BoundCpuBaseSchedData));
static_assert(sizeof(BoundLegacyIrqData) == 32 && alignof(BoundLegacyIrqData) <= 8 && __is_standard_layout(BoundLegacyIrqData));
static_assert(sizeof(SchedNodeData) == 32 && alignof(SchedNodeData) <= 8 && __is_standard_layout(SchedNodeData));
static_assert(sizeof(BoundOwnSchedData) == 32 && alignof(BoundOwnSchedData) <= 8 && __is_standard_layout(BoundOwnSchedData));
static_assert(sizeof(BoundCalleeSchedData) == 32 && alignof(BoundCalleeSchedData) <= 8 && __is_standard_layout(BoundCalleeSchedData));
static_assert(sizeof(BoundCallerSchedData) == 32 && alignof(BoundCallerSchedData) <= 8 && __is_standard_layout(BoundCallerSchedData));
static_assert(sizeof(BoundSchedTcbData) == 32 && alignof(BoundSchedTcbData) <= 8 && __is_standard_layout(BoundSchedTcbData));
static_assert(sizeof(BoundIrqSchedData) == 32 && alignof(BoundIrqSchedData) <= 8 && __is_standard_layout(BoundIrqSchedData));
static_assert(sizeof(BoundSendWaiterData) == 32 && alignof(BoundSendWaiterData) <= 8 && __is_standard_layout(BoundSendWaiterData));
static_assert(sizeof(BoundRecvWaiterData) == 32 && alignof(BoundRecvWaiterData) <= 8 && __is_standard_layout(BoundRecvWaiterData));
static_assert(sizeof(BoundNotifWaiterData) == 32 && alignof(BoundNotifWaiterData) <= 8 && __is_standard_layout(BoundNotifWaiterData));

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

template <> struct CapTraits<FrameData>            : CapTraitsBase<CapType::Frame, ObjectRights::Memory> {};
template <> struct CapTraits<RamData>              : CapTraitsBase<CapType::Ram, ObjectRights::Ram> {};
template <> struct CapTraits<IOPortData>           : CapTraitsBase<CapType::IOPort, ObjectRights::IOPort> {};
template <> struct CapTraits<IRQHandlerData>       : CapTraitsBase<CapType::IRQHandler, ObjectRights::IRQHandler> {};
template <> struct CapTraits<CNodeData>            : CapTraitsBase<CapType::CNode, ObjectRights::CNode> {};
template <> struct CapTraits<TcbData>              : CapTraitsBase<CapType::TCB, ObjectRights::Tcb> {};
template <> struct CapTraits<RecvEndpointData>     : CapTraitsBase<CapType::RecvEndpoint, ObjectRights::RecvEndpoint> {};
template <> struct CapTraits<SendEndpointData>     : CapTraitsBase<CapType::SendEndpoint, void> {};
template <> struct CapTraits<RecvNotificationData> : CapTraitsBase<CapType::RecvNotification, ObjectRights::RecvNotification> {};
template <> struct CapTraits<SendNotificationData> : CapTraitsBase<CapType::SendNotification, void> {};
template <> struct CapTraits<PlaceholderData>      : CapTraitsBase<CapType::Placeholder, void> {};
template <> struct CapTraits<IOPageTableData>      : CapTraitsBase<CapType::IOPageTable, ObjectRights::IOPageTable> {};
template <> struct CapTraits<DeviceControlData>    : CapTraitsBase<CapType::DeviceControl, ObjectRights::DeviceControl> {};
template <> struct CapTraits<CpuControlData>       : CapTraitsBase<CapType::CpuControl, ObjectRights::CpuControl> {};
template <> struct CapTraits<CpuCoreData>          : CapTraitsBase<CapType::CpuCore, ObjectRights::CpuCore> {};
template <> struct CapTraits<IommuGroupData>       : CapTraitsBase<CapType::IommuGroup, ObjectRights::IommuGroup> {};
template <> struct CapTraits<DeviceData>           : CapTraitsBase<CapType::Device, ObjectRights::Device> {};
template <> struct CapTraits<BoundVSpaceData>      : CapTraitsBase<CapType::BoundThreadVSpace, void> {};
template <> struct CapTraits<BoundFaultEpData>     : CapTraitsBase<CapType::BoundThreadFaultEp, void> {};
template <> struct CapTraits<BoundIoasData>        : CapTraitsBase<CapType::BoundIommuGroupIoas, void> {};
template <> struct CapTraits<BoundDeviceIrqData>   : CapTraitsBase<CapType::BoundDeviceIrq, void> {};
template <> struct CapTraits<BoundCpuBaseSchedData> : CapTraitsBase<CapType::BoundCpuBaseSched, void> {};
template <> struct CapTraits<BoundLegacyIrqData>   : CapTraitsBase<CapType::BoundLegacyIrq, void> {};
template <> struct CapTraits<SchedNodeData>        : CapTraitsBase<CapType::SchedNode, ObjectRights::SchedNode> {};
template <> struct CapTraits<BoundOwnSchedData>    : CapTraitsBase<CapType::BoundThreadOwnSched, void> {};
template <> struct CapTraits<BoundCalleeSchedData> : CapTraitsBase<CapType::BoundSchedCallee, void> {};
template <> struct CapTraits<BoundCallerSchedData> : CapTraitsBase<CapType::BoundSchedCaller, void> {};
template <> struct CapTraits<BoundSchedTcbData>    : CapTraitsBase<CapType::BoundSchedTcb, void> {};
template <> struct CapTraits<BoundIrqSchedData>    : CapTraitsBase<CapType::BoundIrqSched, void> {};
template <> struct CapTraits<BoundSendWaiterData>  : CapTraitsBase<CapType::BoundSendWaiter, void> {};
template <> struct CapTraits<BoundRecvWaiterData>  : CapTraitsBase<CapType::BoundRecvWaiter, void> {};
template <> struct CapTraits<BoundNotifWaiterData> : CapTraitsBase<CapType::BoundNotifWaiter, void> {};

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
