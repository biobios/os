#pragma once

#include <cstdint>
#include <cstddef>
#include <type_traits>

namespace oz {

using CapID = std::uint32_t;
inline constexpr CapID INVALID_CAP_ID = 0xFFFFFFFF;

// [1] Slot / Lifecycle Rights
enum class SlotRights : std::uint8_t {
    NONE      = 0,
    DUPLICATE = 1 << 0, // 複製許可（未設定時は Non-duplicable / Leaf Cap）
    REVOKE    = 1 << 2, // 失効操作（Revoke）許可
    ALL       = DUPLICATE | REVOKE,
};

inline constexpr SlotRights operator|(SlotRights a, SlotRights b) {
    return static_cast<SlotRights>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}
inline constexpr SlotRights operator&(SlotRights a, SlotRights b) {
    return static_cast<SlotRights>(static_cast<std::uint8_t>(a) & static_cast<std::uint8_t>(b));
}
inline constexpr SlotRights operator~(SlotRights a) {
    return static_cast<SlotRights>(~static_cast<std::uint8_t>(a));
}

// [2] Transfer / Communication Rights (全 Cap 共通)
enum class CommRights : std::uint8_t {
    NONE        = 0,
    GRANT       = 1 << 0, // IPC 経由の Cap 委譲許可
    GRANT_REPLY = 1 << 1, // Reply 経由の委譲許可
    ALL         = GRANT | GRANT_REPLY,
};

inline constexpr CommRights operator|(CommRights a, CommRights b) {
    return static_cast<CommRights>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}
inline constexpr CommRights operator&(CommRights a, CommRights b) {
    return static_cast<CommRights>(static_cast<std::uint8_t>(a) & static_cast<std::uint8_t>(b));
}
inline constexpr CommRights operator~(CommRights a) {
    return static_cast<CommRights>(~static_cast<std::uint8_t>(a));
}

// [3] Object-Specific Rights
template <typename T>
inline constexpr bool is_object_right_enum_v = false;

template <typename T>
concept ObjectRightEnum =
    is_object_right_enum_v<T> &&
    __is_enum(T) &&
    std::is_same_v<std::underlying_type_t<T>, std::uint16_t>;

namespace ObjectRights {
    // Frame
    enum class Memory : std::uint16_t {
        NONE      = 0,
        READ      = 1 << 0,
        WRITE     = 1 << 1,
        EXECUTE   = 1 << 2,
        CACHED    = 1 << 3,
        NOCACHE   = 1 << 4,
        SUB_FRAME = 1 << 5,
        ALL       = READ | WRITE | EXECUTE | CACHED | NOCACHE | SUB_FRAME,
    };
    // PageTable
    enum class PageTable : std::uint16_t {
        NONE        = 0,
        MAP         = 1 << 0, // MapFrame / MapTable (親へのマッピング・子としての組込み許可)
        UNMAP       = 1 << 1, // Unmap (エントリ解除許可)
        BIND_VSPACE = 1 << 2, // TCBOp::SetVSpace (L4 VSpace としてのバインド許可)
        ALL         = MAP | UNMAP | BIND_VSPACE,
    };
    // IOPageTable
    enum class IOPageTable : std::uint16_t {
        NONE       = 0,
        MAP        = 1 << 0, // MapFrame / MapTable 許可
        UNMAP      = 1 << 1, // Unmap 許可
        BIND_GROUP = 1 << 2, // IommuGroupOp::BindIOAS でのルート IOAS バインド許可
        ALL        = MAP | UNMAP | BIND_GROUP,
    };
    // TCB
    enum class Tcb : std::uint16_t {
        NONE        = 0,
        CONFIGURE   = 1 << 0, // SetCSpace, SetVSpace, SetFaultEp, SetFaultNotif
        SET_CONTEXT = 1 << 1, // SetContext, ResumeFault
        BIND_SCHED_NODE = 1 << 2, // BindSchedNode
        CANCEL_IPC  = 1 << 3, // CancelIPC
        READ_STATE  = 1 << 4, // GetCPUTime, GetId, GetFaultInfo
        ALL         = CONFIGURE | SET_CONTEXT | BIND_SCHED_NODE | CANCEL_IPC | READ_STATE,
    };
    // CNode
    enum class CNode : std::uint16_t {
        NONE   = 0,
        LOOKUP = 1 << 0, // 階層 CNode の走査・参照許可
        INSERT = 1 << 1, // 空スロットへの Cap 挿入許可（Copy / Mint / Derive / IPC Recv / Retype）
        REMOVE = 1 << 2, // スロットからの Cap 削除・移動許可（Delete / Move / Swap / IPC CopyDelete）
        REVOKE = 1 << 3, // 配下スロットの操作用（将来拡張）
        ALL    = LOOKUP | INSERT | REMOVE | REVOKE,
    };
    // Ram
    enum class Ram : std::uint16_t {
        NONE   = 0,
        RETYPE = 1 << 0,
        SLICE  = 1 << 1,
        RESET  = 1 << 2,
        ALL    = RETYPE | SLICE | RESET,
    };
    // 3: reserved (eliminated: ObjectSlab)
    // IOPort
    enum class IOPort : std::uint16_t {
        NONE     = 0,
        PORT_IN  = 1 << 0,
        PORT_OUT = 1 << 1,
        ALL      = PORT_IN | PORT_OUT,
    };
    // SchedNode
    enum class SchedNode : std::uint16_t {
        NONE       = 0,
        USE        = 1 << 0, // SchedNodeOp::Switch, TCBOp::BindSchedNode, IRQOp::BindSchedNode
        // bit 1 is intentionally unused/reserved
        BIND_NOTIF = 1 << 2, // SchedNodeOp::BindNotif
        READ_STATE = 1 << 3, // SchedNodeOp::GetState
        ALL        = USE | BIND_NOTIF | READ_STATE,
    };
    // RecvNotification
    enum class RecvNotification : std::uint16_t {
        NONE        = 0,
        WAIT        = 1 << 0, // RecvNotificationOp::Wait, Poll
        CREATE_SEND = 1 << 1, // RecvNotificationOp::CreateSendNotification, DeriveSendNotification
        BIND_PARENT = 1 << 2, // RecvNotificationOp::BindParent, UnbindParent
        ALL         = WAIT | CREATE_SEND | BIND_PARENT,
    };
    // IRQHandler
    enum class IRQHandler : std::uint16_t {
        NONE             = 0,
        CONFIGURE_BUDGET = 1 << 0, // IRQOp::ConfigureBudget, IRQOp::SetBudgetNotif
        TRIGGER          = 1 << 1, // IRQOp::Trigger
        SET_NOTIFICATION = 1 << 2, // IRQOp::SetNotification
        BIND_HW_IRQ      = 1 << 3, // DeviceOp::ConfigureMsi, DeviceControlOp::ConfigureLegacyIrq
        BIND_MSI         = BIND_HW_IRQ, // 互換エイリアス
        BIND_SCHED_NODE  = 1 << 4, // IRQOp::BindSchedNode
        ACK              = 1 << 5, // IRQOp::Ack
        ALL              = CONFIGURE_BUDGET | TRIGGER | SET_NOTIFICATION | BIND_HW_IRQ | BIND_SCHED_NODE | ACK,
    };
    // RecvEndpoint
    enum class RecvEndpoint : std::uint16_t {
        NONE        = 0,
        RECV        = 1 << 0, // Syscall::Recv / ReplyRecv
        CREATE_SEND = 1 << 1, // RecvEndpointOp::CreateSendEndpoint / DeriveSendEndpoint
        BIND_NOTIF  = 1 << 2, // RecvEndpointOp::BindNotification / UnbindNotification
        ALL         = RECV | CREATE_SEND | BIND_NOTIF,
    };
    // IommuGroup
    enum class IommuGroup : std::uint16_t {
        NONE            = 0,
        BIND_IOAS       = 1 << 0, // BindIOAS / UnbindIOAS
        CREATE_DEVICE   = 1 << 1, // CreateDevice
        SET_FAULT_NOTIF = 1 << 2, // SetFaultNotification / GetLastFault
        ALL             = BIND_IOAS | CREATE_DEVICE | SET_FAULT_NOTIF,
    };
    // Device
    enum class Device : std::uint16_t {
        NONE          = 0,
        CONFIG_READ   = 1 << 0, // ReadConfig
        CONFIG_WRITE  = 1 << 1, // WriteConfig
        MAP_BAR       = 1 << 2, // DeriveBarFrame
        BUS_MASTER    = 1 << 3, // SetBusMaster
        RESET         = 1 << 4, // Reset (FLR)
        CONFIGURE_IRQ = 1 << 5, // ConfigureMsi
        ALL           = CONFIG_READ | CONFIG_WRITE | MAP_BAR | BUS_MASTER | RESET | CONFIGURE_IRQ,
    };
    // DeviceControl
    enum class DeviceControl : std::uint16_t {
        NONE                 = 0,
        ENUMERATE            = 1 << 0, // GetGroupCount, GetGroupDeviceCount, GetGroupDeviceInfo, GetLegacyIrqInfo
        CREATE_GROUP         = 1 << 1, // CreateGroup
        CONFIGURE_LEGACY_IRQ = 1 << 2, // ConfigureLegacyIrq
        ALL                  = ENUMERATE | CREATE_GROUP | CONFIGURE_LEGACY_IRQ,
    };
    // CpuControl
    enum class CpuControl : std::uint16_t {
        NONE        = 0,
        READ_INFO   = 1 << 0, // GetCpuCount
        CREATE_CORE = 1 << 1, // CreateCore
        ALL         = READ_INFO | CREATE_CORE,
    };
    // CpuCore
    enum class CpuCore : std::uint16_t {
        NONE            = 0,
        READ_INFO       = 1 << 0, // GetInfo
        BIND_BASE_SCHED = 1 << 1, // BindBaseSched
        CREATE_IRQ      = 1 << 2, // CreateIrqHandler
        ALL             = READ_INFO | BIND_BASE_SCHED | CREATE_IRQ,
    };
} // namespace ObjectRights

template <> inline constexpr bool is_object_right_enum_v<ObjectRights::Memory>       = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::PageTable>    = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::IOPageTable>  = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::Tcb>          = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::CNode>        = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::Ram>          = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::IOPort>       = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::SchedNode>    = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::RecvNotification> = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::IRQHandler>   = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::RecvEndpoint> = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::IommuGroup>   = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::Device>       = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::DeviceControl> = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::CpuControl>   = true;
template <> inline constexpr bool is_object_right_enum_v<ObjectRights::CpuCore>      = true;

namespace ObjectRights {

template <ObjectRightEnum E>
inline constexpr E operator|(E a, E b) {
    return static_cast<E>(static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b)));
}

template <ObjectRightEnum E>
inline constexpr E operator&(E a, E b) {
    return static_cast<E>(static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b)));
}

template <ObjectRightEnum E>
inline constexpr E operator~(E a) {
    return static_cast<E>(static_cast<std::uint16_t>(~static_cast<std::uint16_t>(a)));
}

} // namespace ObjectRights

// 128-bit Notification signal mask POD
struct NotifMask {
    std::uint64_t lo{0};
    std::uint64_t hi{0};

    constexpr bool is_zero() const { return (lo | hi) == 0; }
    constexpr bool non_zero() const { return (lo | hi) != 0; }
    constexpr bool operator==(const NotifMask& other) const = default;
};

// 統合 CapRights (32-bit POD)
struct CapRights {
    SlotRights    slot{SlotRights::NONE};
    CommRights    comm{CommRights::NONE};
    std::uint16_t object{0};

    constexpr CapRights() = default;
    constexpr explicit CapRights(std::uint32_t val)
        : slot(static_cast<SlotRights>(val & 0xFF)),
          comm(static_cast<CommRights>((val >> 8) & 0xFF)),
          object(static_cast<std::uint16_t>((val >> 16) & 0xFFFF)) {}

    constexpr std::uint32_t raw() const {
        return static_cast<std::uint32_t>(slot) |
               (static_cast<std::uint32_t>(comm) << 8) |
               (static_cast<std::uint32_t>(object) << 16);
    }

    static constexpr CapRights from_raw(std::uint32_t val) {
        return CapRights(val);
    }

    constexpr explicit operator std::uint32_t() const {
        return raw();
    }
    constexpr explicit operator std::uint64_t() const {
        return static_cast<std::uint64_t>(raw());
    }

    constexpr bool has(SlotRights s) const {
        return (static_cast<std::uint8_t>(slot) & static_cast<std::uint8_t>(s)) == static_cast<std::uint8_t>(s);
    }
    constexpr bool has(CommRights c) const {
        return (static_cast<std::uint8_t>(comm) & static_cast<std::uint8_t>(c)) == static_cast<std::uint8_t>(c);
    }
    constexpr bool has(const CapRights& req) const {
        return req.is_subset_of(*this);
    }
    template <ObjectRightEnum E>
    constexpr bool has_object(E req) const {
        const auto mask = static_cast<std::uint16_t>(req);
        return (object & mask) == mask;
    }

    constexpr bool is_subset_of(const CapRights& parent) const {
        bool slot_ok   = (static_cast<std::uint8_t>(slot) & ~static_cast<std::uint8_t>(parent.slot)) == 0;
        bool comm_ok   = (static_cast<std::uint8_t>(comm) & ~static_cast<std::uint8_t>(parent.comm)) == 0;
        bool object_ok = (object & ~parent.object) == 0;
        return slot_ok && comm_ok && object_ok;
    }

    constexpr bool operator==(const CapRights& other) const = default;

    // 型安全ファクトリ
    template <ObjectRightEnum E>
    static constexpr CapRights make(SlotRights s, CommRights c, E obj) {
        return CapRights(s, c, static_cast<std::uint16_t>(obj));
    }
    static constexpr CapRights from_parts(SlotRights s, CommRights c, std::uint16_t obj) {
        return CapRights(s, c, obj);
    }
    static constexpr CapRights for_frame(SlotRights s, CommRights c, ObjectRights::Memory m) {
        return make(s, c, m);
    }
    static constexpr CapRights for_endpoint(SlotRights s, CommRights c) {
        return CapRights(s, c, 0);
    }
    static constexpr CapRights for_device_control(
        SlotRights s, CommRights c,
        ObjectRights::DeviceControl dc = ObjectRights::DeviceControl::ALL) {
        return make(s, c, dc);
    }
    static constexpr CapRights for_cpu_control(SlotRights s, CommRights c, ObjectRights::CpuControl cc) {
        return make(s, c, cc);
    }
    static constexpr CapRights for_cpu_core(SlotRights s, CommRights c, ObjectRights::CpuCore core) {
        return make(s, c, core);
    }
    static constexpr CapRights for_recv_endpoint(SlotRights s, CommRights c, ObjectRights::RecvEndpoint r) {
        return make(s, c, r);
    }
    static constexpr CapRights for_cnode(SlotRights s, CommRights c, ObjectRights::CNode cn) {
        return make(s, c, cn);
    }
    static constexpr CapRights for_ram(SlotRights s, CommRights c, ObjectRights::Ram r) {
        return make(s, c, r);
    }
    static constexpr CapRights for_ioport(SlotRights s, CommRights c, ObjectRights::IOPort p) {
        return make(s, c, p);
    }
    static constexpr CapRights for_pagetable(SlotRights s, CommRights c, ObjectRights::PageTable pt) {
        return make(s, c, pt);
    }
    static constexpr CapRights for_io_pagetable(SlotRights s, CommRights c, ObjectRights::IOPageTable iopt) {
        return make(s, c, iopt);
    }
    static constexpr CapRights for_tcb(SlotRights s, CommRights c, ObjectRights::Tcb t) {
        return make(s, c, t);
    }
    static constexpr CapRights for_sched_node(SlotRights s, CommRights c, ObjectRights::SchedNode sn) {
        return make(s, c, sn);
    }
    static constexpr CapRights for_recv_notification(SlotRights s, CommRights c, ObjectRights::RecvNotification n) {
        return make(s, c, n);
    }
    static constexpr CapRights for_send_notification(SlotRights s, CommRights c) {
        return CapRights(s, c, 0);
    }
    static constexpr CapRights for_irq_handler(SlotRights s, CommRights c, ObjectRights::IRQHandler irq) {
        return make(s, c, irq);
    }
    static constexpr CapRights for_iommu_group(SlotRights s, CommRights c, ObjectRights::IommuGroup g) {
        return make(s, c, g);
    }
    static constexpr CapRights for_device(SlotRights s, CommRights c, ObjectRights::Device d) {
        return make(s, c, d);
    }

    // 互換用静的定数の宣言
    static const CapRights NONE;
    static const CapRights DUPLICATE;
    static const CapRights REVOKE;

    static const CapRights GRANT;
    static const CapRights GRANT_REPLY;

    static const CapRights ALL;

private:
    constexpr CapRights(SlotRights s, CommRights c, std::uint16_t obj = 0)
        : slot(s), comm(c), object(obj) {}
};

// 互換用静的定数の実体
inline constexpr CapRights CapRights::NONE{SlotRights::NONE, CommRights::NONE, 0};
inline constexpr CapRights CapRights::DUPLICATE{SlotRights::DUPLICATE, CommRights::NONE, 0};
inline constexpr CapRights CapRights::REVOKE{SlotRights::REVOKE, CommRights::NONE, 0};

inline constexpr CapRights CapRights::GRANT{SlotRights::NONE, CommRights::GRANT, 0};
inline constexpr CapRights CapRights::GRANT_REPLY{SlotRights::NONE, CommRights::GRANT_REPLY, 0};

inline constexpr CapRights CapRights::ALL{SlotRights::ALL, CommRights::ALL, 0xFFFF};

inline constexpr CapRights operator|(CapRights a, CapRights b) {
    return CapRights::from_parts(a.slot | b.slot, a.comm | b.comm, static_cast<std::uint16_t>(a.object | b.object));
}

inline constexpr CapRights operator&(CapRights a, CapRights b) {
    return CapRights::from_parts(a.slot & b.slot, a.comm & b.comm, static_cast<std::uint16_t>(a.object & b.object));
}

inline constexpr CapRights operator~(CapRights a) {
    return CapRights::from_parts(~a.slot, ~a.comm, static_cast<std::uint16_t>(~a.object));
}

inline constexpr CapRights& operator|=(CapRights& a, CapRights b) {
    a = a | b;
    return a;
}

inline constexpr CapRights& operator&=(CapRights& a, CapRights b) {
    a = a & b;
    return a;
}

inline constexpr bool has_rights(CapRights val, CapRights req) {
    return req.is_subset_of(val);
}

enum class CapType : std::uint8_t {
    Null            = 0,
    Unknown         = 0, // 互換用エイリアス
    // インライン / 静的値型（ObjectHeader 参照なし）
    IOPort          = 2,
    IRQHandler      = 4,
    Frame           = 5,
    Placeholder     = 14, // カーネル内部専用: IPC 受信スロット予約プレースホルダ
    // ObjectHeader 参照型
    Ram             = 1,
    // 3: reserved (eliminated: ObjectSlab)
    PageTable       = 6,
    RecvEndpoint    = 7, // 受信エンドポイント (Invocation対応)
    SendEndpoint    = 8, // 送信エンドポイント (IPC専用・バッジ保持)
    RecvNotification = 9, // 受信・管理通知 (Wait/Poll/CreateSend/BindParent)
    SchedNode        = 10,
    TCB              = 11,
    VSpace           = 12,
    CNode            = 13,
    IOPageTable      = 15,
    DeviceControl    = 16,
    IommuGroup       = 17,
    Device           = 18,
    SendNotification    = 19, // 送信専用通知 (Signal・128-bit マスク保持)
    BoundThreadVSpace   = 20, // カーネル内部専用: Thread::vspace_cslot
    BoundThreadFaultEp  = 21, // カーネル内部専用: Thread::fault_ep_cslot
    BoundThreadOwnSched = 22, // カーネル内部専用: Thread::own_sched_cslot
    BoundSchedCallee    = 23, // カーネル内部専用: SchedNode::callee_cslot
    BoundIommuGroupIoas = 24, // カーネル内部専用: IommuGroupEntry::ioas_cslot
    BoundDeviceIrq      = 25, // カーネル内部専用: PciDeviceEntry::irq_cslots
    BoundIrqSched       = 26, // カーネル内部専用: IRQHandler::sched_cslot
    BoundSendWaiter     = 27, // カーネル内部専用: Thread::ipc_wait_cslot (BlockedOnCall)
    BoundRecvWaiter     = 28, // カーネル内部専用: Thread::ipc_wait_cslot (BlockedOnRecv)
    BoundNotifWaiter    = 29, // カーネル内部専用: Thread::ipc_wait_cslot (BlockedOnNotif)
    BoundSchedCaller    = 30, // カーネル内部専用: SchedNode::caller_cslot
    BoundSchedTcb       = 31, // カーネル内部専用: SchedNode::tcb_cslot
    CpuControl          = 32,
    CpuCore             = 33,
    BoundCpuBaseSched   = 34, // カーネル内部専用: CpuLocal::base_sched_cslot
    BoundLegacyIrq      = 35, // カーネル内部専用: IoApicGsiEntry::irq_cslot
    PtTableShadow       = 0xF0, // カーネル内部専用: L2〜L4 PageTableObject::table_shadow_slots()
    RamRoot         = 0xF1, // カーネル内部専用: RamObject::children_root_
    IoPtShadow      = 0xF2, // カーネル内部専用: L2〜L4 IOPageTableObject::table_shadow_slots()
    PtFrameShadow   = 0xF3, // カーネル内部専用: L1 PageTableObject::frame_shadow_slots()
    CdtRoot         = 0xF4, // カーネル内部専用: 親・兄弟を持たない純粋ルートアンカー
    RamMember       = 0xF5, // カーネル内部専用: ObjectHeader::ram_member_link_
    IoPtFrameShadow = 0xF6, // カーネル内部専用: L1 IOPageTableObject::frame_shadow_slots()
};

inline constexpr std::uint8_t CAP_TYPE_INTERNAL_BASE = 0xF0;

// カーネル内部専用 CapType かどうかを判定する
// （Placeholder=14, Bound* 20..31, および 0xF0..0xFF の CDT 専用ノード帯域）
inline constexpr bool is_internal_cap_type(CapType t) {
    if (static_cast<std::uint8_t>(t) >= CAP_TYPE_INTERNAL_BASE) {
        return true;
    }
    switch (t) {
        case CapType::Placeholder:
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
        case CapType::BoundIrqSched:
        case CapType::BoundSendWaiter:
        case CapType::BoundRecvWaiter:
        case CapType::BoundNotifWaiter:
        case CapType::BoundSchedCaller:
        case CapType::BoundSchedTcb:
        case CapType::BoundCpuBaseSched:
        case CapType::BoundLegacyIrq:
        case CapType::PtTableShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::PtFrameShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            return true;
        case CapType::Null:
        case CapType::Ram:
        case CapType::IOPort:
        case CapType::IRQHandler:
        case CapType::Frame:
        case CapType::PageTable:
        case CapType::RecvEndpoint:
        case CapType::SendEndpoint:
        case CapType::RecvNotification:
        case CapType::SchedNode:
        case CapType::TCB:
        case CapType::VSpace:
        case CapType::CNode:
        case CapType::IOPageTable:
        case CapType::DeviceControl:
        case CapType::IommuGroup:
        case CapType::Device:
        case CapType::SendNotification:
        case CapType::CpuControl:
        case CapType::CpuCore:
            return false;
    }
    return false;
}

inline constexpr std::uint8_t MAX_CNODE_SIZE_BITS = 20;

inline constexpr CapType to_retype_cap_type(std::uint32_t val) {
    switch (static_cast<CapType>(val)) {
        case CapType::Frame:
        case CapType::PageTable:
        case CapType::RecvEndpoint:
        case CapType::RecvNotification:
        case CapType::SchedNode:
        case CapType::TCB:
        case CapType::VSpace:
        case CapType::CNode:
        case CapType::IOPageTable:
            return static_cast<CapType>(val);
        default:
            return CapType::Null;
    }
}

// System reserved capability slots and well-known slots
constexpr CapID CAP_PREWIRED_START        = 1;
constexpr CapID CAP_PREWIRED_END          = 63;
constexpr CapID CAP_PT_DELEGATE_START     = 64;
constexpr CapID CAP_PT_DELEGATE_END       = 127;
constexpr CapID CAP_RESERVED_SYSTEM_START = 200;
constexpr CapID CAP_RESERVED_SYSTEM_END   = 249;

inline bool is_reserved_system_slot(CapID slot) {
    return (slot >= CAP_RESERVED_SYSTEM_START && slot <= CAP_RESERVED_SYSTEM_END);
}

enum class WellKnownSlot : CapID {
    SelfVSpace     = 0,
    CpuControl     = 237, // CPU コア制御ルート Capability
    ExitNotif      = 238, // プロセス終了通知用 SendNotification
    SelfTCB        = 239,
    Ram            = 240,
    DeviceControl  = 241,
    RootIOPortHigh = 242, // I/O ポート [0x0D00..0xFFFF] (0x0CF8..0x0CFF を除外)
    BootInfo       = 243,
    InitRd         = 244,
    SelfCNode      = 245,
    SelfCSpace     = SelfCNode,
    FrameBuffer    = 246,
    RootIOPort     = 247, // I/O ポート [0x0000..0x0CF7] (0x0CF8..0x0CFF を除外)
    RootSchedNode  = 248,
    IrqCNode       = 249, // 一時互換エイリアス (CPU 0 の IRQ 群; Issue 0144 で削除予定)
};

inline constexpr CapID CAP_SELF_VSPACE      = static_cast<CapID>(WellKnownSlot::SelfVSpace);
inline constexpr CapID CAP_CPU_CONTROL      = static_cast<CapID>(WellKnownSlot::CpuControl);
inline constexpr CapID CAP_EXIT_NOTIF       = static_cast<CapID>(WellKnownSlot::ExitNotif);
inline constexpr CapID CAP_SELF_TCB         = static_cast<CapID>(WellKnownSlot::SelfTCB);
inline constexpr CapID CAP_RAM              = static_cast<CapID>(WellKnownSlot::Ram);
inline constexpr CapID CAP_DEVICE_CONTROL   = static_cast<CapID>(WellKnownSlot::DeviceControl);
inline constexpr CapID CAP_ROOT_IOPORT_HIGH = static_cast<CapID>(WellKnownSlot::RootIOPortHigh);
inline constexpr CapID CAP_BOOTINFO         = static_cast<CapID>(WellKnownSlot::BootInfo);
inline constexpr CapID CAP_INITRD       = static_cast<CapID>(WellKnownSlot::InitRd);
inline constexpr CapID CAP_SELF_CNODE   = static_cast<CapID>(WellKnownSlot::SelfCNode);
inline constexpr CapID CAP_SELF_CSPACE  = CAP_SELF_CNODE;
inline constexpr CapID CAP_FRAMEBUFFER  = static_cast<CapID>(WellKnownSlot::FrameBuffer);
inline constexpr CapID CAP_ROOT_IOPORT  = static_cast<CapID>(WellKnownSlot::RootIOPort);
inline constexpr CapID CAP_ROOT_SCHED_NODE = static_cast<CapID>(WellKnownSlot::RootSchedNode);
inline constexpr CapID CAP_IRQ_CNODE    = static_cast<CapID>(WellKnownSlot::IrqCNode);
inline constexpr CapID CAP_NULL         = 0;
inline constexpr std::uint64_t EXIT_NOTIF_EXITED_BIT = (1ULL << 32);

struct CapInfo {
    std::uint8_t  type{0};
    std::uint8_t  level{0};
    std::uint8_t  is_mapped{0};
    std::uint8_t  padding{0};
    std::uint32_t rights{0};
    std::uint64_t size{0};
};
static_assert(__is_trivially_copyable(CapInfo));
static_assert(sizeof(CapInfo) == 16);

} // namespace oz
