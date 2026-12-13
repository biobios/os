#pragma once

#include <cstdint>
#include <cstddef>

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
        ALL       = 0xFFFF,
    };
    // PageTable
    enum class PageTable : std::uint16_t {
        NONE        = 0,
        MAP         = 1 << 0, // MapFrame / MapTable (親へのマッピング・子としての組込み許可)
        UNMAP       = 1 << 1, // Unmap (エントリ解除許可)
        BIND_VSPACE = 1 << 2, // TCBOp::SetVSpace (L4 VSpace としてのバインド許可)
        ALL         = 0xFFFF,
    };
    // IOPageTable
    enum class IOPageTable : std::uint16_t {
        NONE       = 0,
        MAP        = 1 << 0, // MapFrame / MapTable 許可
        UNMAP      = 1 << 1, // Unmap 許可
        BIND_GROUP = 1 << 2, // IommuGroupOp::BindIOAS でのルート IOAS バインド許可
        ALL        = 0xFFFF,
    };
    // TCB
    enum class Tcb : std::uint16_t {
        NONE        = 0,
        CONFIGURE   = 1 << 0, // SetCSpace, SetVSpace, SetFaultEp, SetFaultNotif, BindSchedNotif
        SET_CONTEXT = 1 << 1, // SetContext, ResumeFault
        BIND_BATON  = 1 << 2, // BindBaton
        CANCEL_IPC  = 1 << 3, // CancelIPC
        READ_STATE  = 1 << 4, // GetCPUTime, GetId
        ALL         = 0xFFFF,
    };
    // CNode
    enum class CNode : std::uint16_t {
        NONE   = 0,
        LOOKUP = 1 << 0, // 階層 CNode の走査・参照許可（旧 CapRights::READ 互換ビット）
        INSERT = 1 << 1, // 空スロットへの Cap 挿入許可（Copy / Mint / Derive / IPC Recv / Retype）
        REMOVE = 1 << 2, // スロットからの Cap 削除・移動許可（Delete / Move / Swap / IPC CopyDelete）
        REVOKE = 1 << 3, // 配下スロットの操作用（将来拡張）
        ALL    = 0xFFFF,
    };
    // Ram
    enum class Ram : std::uint16_t {
        NONE   = 0,
        RETYPE = 1 << 0,
        SLICE  = 1 << 1,
        RESET  = 1 << 2,
        ALL    = 0xFFFF,
    };
    // 3: reserved (eliminated: ObjectSlab)
    // IOPort
    enum class IOPort : std::uint16_t {
        NONE     = 0,
        PORT_IN  = 1 << 0,
        PORT_OUT = 1 << 1,
        ALL      = 0xFFFF,
    };
    // Baton
    enum class Baton : std::uint16_t {
        NONE       = 0,
        USE        = 1 << 0, // BatonOp::Switch, TCBOp::BindBaton
        INJECT     = 1 << 1, // BatonOp::Inject
        BIND_NOTIF = 1 << 2, // BatonOp::BindNotif
        ALL        = 0xFFFF,
    };
    // Notification
    enum class Notification : std::uint16_t {
        NONE  = 0,
        READ  = 1 << 0, // NotifOp::Wait, Poll
        WRITE = 1 << 1, // NotifOp::Signal, BindParent, UnbindParent, バインド対象通知先
        ALL   = 0xFFFF,
    };
    // IRQHandler
    enum class IRQHandler : std::uint16_t {
        NONE             = 0,
        CONFIGURE_BUDGET = 1 << 1, // IRQOp::ConfigureBudget (旧 CapRights::WRITE 互換)
        TRIGGER          = 1 << 1, // IRQOp::Trigger (旧 CapRights::WRITE 互換)
        SET_NOTIFICATION = 1 << 2, // IRQOp::SetNotification (旧 CapRights::BIND 互換)
        ALL              = 0xFFFF,
    };
    // RecvEndpoint
    enum class RecvEndpoint : std::uint16_t {
        NONE        = 0,
        RECV        = 1 << 0, // Syscall::Recv / ReplyRecv
        CREATE_SEND = 1 << 1, // RecvEndpointOp::CreateSendEndpoint / DeriveSendEndpoint
        BIND_NOTIF  = 1 << 2, // RecvEndpointOp::BindNotification / UnbindNotification
        ALL         = 0xFFFF,
    };
    // IommuGroup
    enum class IommuGroup : std::uint16_t {
        NONE            = 0,
        BIND_IOAS       = 1 << 0, // BindIOAS / UnbindIOAS
        CREATE_DEVICE   = 1 << 1, // CreateDevice
        SET_FAULT_NOTIF = 1 << 2, // SetFaultNotification / GetLastFault
        ALL             = 0xFFFF,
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
        ALL           = 0xFFFF,
    };

    inline constexpr Memory operator|(Memory a, Memory b) {
        return static_cast<Memory>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr Memory operator&(Memory a, Memory b) {
        return static_cast<Memory>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr PageTable operator|(PageTable a, PageTable b) {
        return static_cast<PageTable>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr PageTable operator&(PageTable a, PageTable b) {
        return static_cast<PageTable>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr IOPageTable operator|(IOPageTable a, IOPageTable b) {
        return static_cast<IOPageTable>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr IOPageTable operator&(IOPageTable a, IOPageTable b) {
        return static_cast<IOPageTable>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr Tcb operator|(Tcb a, Tcb b) {
        return static_cast<Tcb>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr Tcb operator&(Tcb a, Tcb b) {
        return static_cast<Tcb>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr CNode operator|(CNode a, CNode b) {
        return static_cast<CNode>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr CNode operator&(CNode a, CNode b) {
        return static_cast<CNode>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr Ram operator|(Ram a, Ram b) {
        return static_cast<Ram>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr Ram operator&(Ram a, Ram b) {
        return static_cast<Ram>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr IOPort operator|(IOPort a, IOPort b) {
        return static_cast<IOPort>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr IOPort operator&(IOPort a, IOPort b) {
        return static_cast<IOPort>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr RecvEndpoint operator|(RecvEndpoint a, RecvEndpoint b) {
        return static_cast<RecvEndpoint>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr RecvEndpoint operator&(RecvEndpoint a, RecvEndpoint b) {
        return static_cast<RecvEndpoint>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr Baton operator|(Baton a, Baton b) {
        return static_cast<Baton>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr Baton operator&(Baton a, Baton b) {
        return static_cast<Baton>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr Notification operator|(Notification a, Notification b) {
        return static_cast<Notification>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr Notification operator&(Notification a, Notification b) {
        return static_cast<Notification>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr IRQHandler operator|(IRQHandler a, IRQHandler b) {
        return static_cast<IRQHandler>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr IRQHandler operator&(IRQHandler a, IRQHandler b) {
        return static_cast<IRQHandler>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr IommuGroup operator|(IommuGroup a, IommuGroup b) {
        return static_cast<IommuGroup>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr IommuGroup operator&(IommuGroup a, IommuGroup b) {
        return static_cast<IommuGroup>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
    inline constexpr Device operator|(Device a, Device b) {
        return static_cast<Device>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
    }
    inline constexpr Device operator&(Device a, Device b) {
        return static_cast<Device>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
    }
}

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

    constexpr CapRights(SlotRights s, CommRights c, std::uint16_t obj = 0)
        : slot(s), comm(c), object(obj) {}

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
    constexpr bool has_object(std::uint16_t obj_mask) const {
        return (object & obj_mask) == obj_mask;
    }
    constexpr bool has_object(ObjectRights::CNode cn) const {
        return (object & static_cast<std::uint16_t>(cn)) == static_cast<std::uint16_t>(cn);
    }
    constexpr bool has_object(ObjectRights::Memory m) const {
        return (object & static_cast<std::uint16_t>(m)) == static_cast<std::uint16_t>(m);
    }
    constexpr bool has_object(ObjectRights::PageTable pt) const {
        return (object & static_cast<std::uint16_t>(pt)) == static_cast<std::uint16_t>(pt);
    }
    constexpr bool has_object(ObjectRights::IOPageTable iopt) const {
        return (object & static_cast<std::uint16_t>(iopt)) == static_cast<std::uint16_t>(iopt);
    }
    constexpr bool has_object(ObjectRights::RecvEndpoint r) const {
        return (object & static_cast<std::uint16_t>(r)) == static_cast<std::uint16_t>(r);
    }
    constexpr bool has_object(ObjectRights::Ram r) const {
        return (object & static_cast<std::uint16_t>(r)) == static_cast<std::uint16_t>(r);
    }
    constexpr bool has_object(ObjectRights::Tcb t) const {
        return (object & static_cast<std::uint16_t>(t)) == static_cast<std::uint16_t>(t);
    }
    constexpr bool has_object(ObjectRights::Baton b) const {
        return (object & static_cast<std::uint16_t>(b)) == static_cast<std::uint16_t>(b);
    }
    constexpr bool has_object(ObjectRights::Notification n) const {
        return (object & static_cast<std::uint16_t>(n)) == static_cast<std::uint16_t>(n);
    }
    constexpr bool has_object(ObjectRights::IRQHandler irq) const {
        return (object & static_cast<std::uint16_t>(irq)) == static_cast<std::uint16_t>(irq);
    }
    constexpr bool has_object(ObjectRights::IommuGroup g) const {
        return (object & static_cast<std::uint16_t>(g)) == static_cast<std::uint16_t>(g);
    }
    constexpr bool has_object(ObjectRights::Device d) const {
        return (object & static_cast<std::uint16_t>(d)) == static_cast<std::uint16_t>(d);
    }

    constexpr bool is_subset_of(const CapRights& parent) const {
        bool slot_ok   = (static_cast<std::uint8_t>(slot) & ~static_cast<std::uint8_t>(parent.slot)) == 0;
        bool comm_ok   = (static_cast<std::uint8_t>(comm) & ~static_cast<std::uint8_t>(parent.comm)) == 0;
        bool object_ok = (object & ~parent.object) == 0;
        return slot_ok && comm_ok && object_ok;
    }

    constexpr bool operator==(const CapRights& other) const = default;

    // 型安全ファクトリ
    static constexpr CapRights for_frame(SlotRights s, CommRights c, ObjectRights::Memory m) {
        return CapRights(s, c, static_cast<std::uint16_t>(m));
    }
    static constexpr CapRights for_endpoint(SlotRights s, CommRights c) {
        return CapRights(s, c, 0);
    }
    static constexpr CapRights for_recv_endpoint(SlotRights s, CommRights c, ObjectRights::RecvEndpoint r) {
        return CapRights(s, c, static_cast<std::uint16_t>(r));
    }
    static constexpr CapRights for_cnode(SlotRights s, CommRights c, ObjectRights::CNode cn) {
        return CapRights(s, c, static_cast<std::uint16_t>(cn));
    }
    static constexpr CapRights for_ram(SlotRights s, CommRights c, ObjectRights::Ram r) {
        return CapRights(s, c, static_cast<std::uint16_t>(r));
    }
    static constexpr CapRights for_pagetable(SlotRights s, CommRights c, ObjectRights::PageTable pt) {
        return CapRights(s, c, static_cast<std::uint16_t>(pt));
    }
    static constexpr CapRights for_io_pagetable(SlotRights s, CommRights c, ObjectRights::IOPageTable iopt) {
        return CapRights(s, c, static_cast<std::uint16_t>(iopt));
    }
    static constexpr CapRights for_tcb(SlotRights s, CommRights c, ObjectRights::Tcb t) {
        return CapRights(s, c, static_cast<std::uint16_t>(t));
    }
    static constexpr CapRights for_baton(SlotRights s, CommRights c, ObjectRights::Baton b) {
        return CapRights(s, c, static_cast<std::uint16_t>(b));
    }
    static constexpr CapRights for_notification(SlotRights s, CommRights c, ObjectRights::Notification n) {
        return CapRights(s, c, static_cast<std::uint16_t>(n));
    }
    static constexpr CapRights for_irq_handler(SlotRights s, CommRights c, ObjectRights::IRQHandler irq) {
        return CapRights(s, c, static_cast<std::uint16_t>(irq));
    }
    static constexpr CapRights for_iommu_group(SlotRights s, CommRights c, ObjectRights::IommuGroup g) {
        return CapRights(s, c, static_cast<std::uint16_t>(g));
    }
    static constexpr CapRights for_device(SlotRights s, CommRights c, ObjectRights::Device d) {
        return CapRights(s, c, static_cast<std::uint16_t>(d));
    }

    // 互換用静的定数の宣言
    static const CapRights NONE;
    static const CapRights DUPLICATE;
    static const CapRights REVOKE;
    static const CapRights DERIVE;

    static const CapRights GRANT;
    static const CapRights GRANT_REPLY;

    static const CapRights READ;
    static const CapRights WRITE;
    static const CapRights EXEC;
    static const CapRights CACHED;
    static const CapRights NOCACHE;
    static const CapRights SUB_FRAME;
    static const CapRights IN;
    static const CapRights OUT;
    static const CapRights BIND;
    static const CapRights ACK_WAIT;
    static const CapRights USE;

    static const CapRights ALL;
};

// 互換用静的定数の実体
inline constexpr CapRights CapRights::NONE{SlotRights::NONE, CommRights::NONE, 0};
inline constexpr CapRights CapRights::DUPLICATE{SlotRights::DUPLICATE, CommRights::NONE, 0};
inline constexpr CapRights CapRights::REVOKE{SlotRights::REVOKE, CommRights::NONE, 0};
inline constexpr CapRights CapRights::DERIVE{SlotRights::DUPLICATE, CommRights::NONE, 0};

inline constexpr CapRights CapRights::GRANT{SlotRights::NONE, CommRights::GRANT, 0};
inline constexpr CapRights CapRights::GRANT_REPLY{SlotRights::NONE, CommRights::GRANT_REPLY, 0};

inline constexpr CapRights CapRights::READ{SlotRights::NONE, CommRights::NONE, 1 << 0};
inline constexpr CapRights CapRights::WRITE{SlotRights::NONE, CommRights::NONE, 1 << 1};
inline constexpr CapRights CapRights::EXEC{SlotRights::NONE, CommRights::NONE, 1 << 2};
inline constexpr CapRights CapRights::CACHED{SlotRights::NONE, CommRights::NONE, 1 << 3};
inline constexpr CapRights CapRights::NOCACHE{SlotRights::NONE, CommRights::NONE, 1 << 4};
inline constexpr CapRights CapRights::SUB_FRAME{SlotRights::NONE, CommRights::NONE, 1 << 5};
inline constexpr CapRights CapRights::IN{SlotRights::NONE, CommRights::NONE, 1 << 0};
inline constexpr CapRights CapRights::OUT{SlotRights::NONE, CommRights::NONE, 1 << 1};
inline constexpr CapRights CapRights::BIND{SlotRights::NONE, CommRights::NONE, 1 << 2};
inline constexpr CapRights CapRights::ACK_WAIT{SlotRights::NONE, CommRights::NONE, 1 << 3};
inline constexpr CapRights CapRights::USE{SlotRights::NONE, CommRights::NONE, 1 << 5}; // 互換用

inline constexpr CapRights CapRights::ALL{SlotRights::ALL, CommRights::ALL, 0xFFFF};

inline constexpr CapRights operator|(CapRights a, CapRights b) {
    return CapRights(a.slot | b.slot, a.comm | b.comm, static_cast<std::uint16_t>(a.object | b.object));
}

inline constexpr CapRights operator&(CapRights a, CapRights b) {
    return CapRights(a.slot & b.slot, a.comm & b.comm, static_cast<std::uint16_t>(a.object & b.object));
}

inline constexpr CapRights operator~(CapRights a) {
    return CapRights(~a.slot, ~a.comm, static_cast<std::uint16_t>(~a.object));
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
    Notification    = 9,
    Baton           = 10,
    TCB             = 11,
    VSpace          = 12,
    CNode           = 13,
    IOPageTable     = 15,
    DeviceControl   = 16,
    IommuGroup      = 17,
    Device          = 18,
    PtShadow        = 0xF0, // カーネル内部専用: PageTableObject::shadow_slots()
    RamRoot         = 0xF1, // カーネル内部専用: RamObject::children_root_
    IoPtShadow      = 0xF2, // カーネル内部専用: IOPageTableObject::shadow_slots()
};

inline constexpr std::uint8_t MAX_CNODE_SIZE_BITS = 20;

// 互換性エイリアス: ObjectType を CapType と一本化
using ObjectType = CapType;
using KernelCapType = CapType;

inline constexpr CapType to_cap_type(CapType t) {
    return t;
}

inline constexpr CapType to_retype_cap_type(std::uint32_t val) {
    switch (static_cast<CapType>(val)) {
        case CapType::Frame:
        case CapType::PageTable:
        case CapType::RecvEndpoint:
        case CapType::Notification:
        case CapType::Baton:
        case CapType::TCB:
        case CapType::VSpace:
        case CapType::CNode:
        case CapType::IOPageTable:
            return static_cast<CapType>(val);
        default:
            return CapType::Null;
    }
}

inline constexpr CapType to_cap_type(std::uint32_t val) {
    return to_retype_cap_type(val);
}

inline constexpr ObjectType to_object_type(CapType t) {
    return t;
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
    ExitNotif      = 238, // プロセス終了通知用 Notification (WRITE 権限のみ)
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
    RootBaton      = 248,
    IrqCNode       = 249,
};

inline constexpr CapID CAP_SELF_VSPACE      = static_cast<CapID>(WellKnownSlot::SelfVSpace);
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
inline constexpr CapID CAP_ROOT_BATON   = static_cast<CapID>(WellKnownSlot::RootBaton);
inline constexpr CapID CAP_IRQ_CNODE    = static_cast<CapID>(WellKnownSlot::IrqCNode);
inline constexpr CapID CAP_NULL         = 0;
inline constexpr std::uint64_t EXIT_NOTIF_EXITED_BIT = (1ULL << 32);

inline constexpr std::uint8_t CAP_TYPE_FRAME     = static_cast<std::uint8_t>(CapType::Frame);
inline constexpr std::uint8_t CAP_TYPE_PAGETABLE = static_cast<std::uint8_t>(CapType::PageTable);

struct CapInfo {
    std::uint8_t  type{0};
    std::uint8_t  level{0};
    std::uint8_t  is_mapped{0};
    std::uint8_t  padding{0};
    std::uint32_t rights{0};
    std::uint64_t size{0};
};

} // namespace oz
