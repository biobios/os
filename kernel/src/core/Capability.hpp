#pragma once

#include <oz/CapabilityTypes.hpp>
#include <cstdint>
#include <cstddef>
#include <type_traits>

namespace oz {

class PageTableObject;
class CNode;
class IRQHandler;
class Endpoint;
#ifndef OZ_TESTING_KERNEL_CNODE
using ChannelEndpoint = Endpoint;
class TCB;
class Notification;
class Baton;
#endif
struct Capability;
void relocate_pagetable_links_on_move(Capability* dest, Capability* src);

constexpr std::uint8_t SLOT_FLAG_HAS_KERNEL_OBJECT = 1 << 0;
constexpr std::uint8_t SLOT_FLAG_IN_REVOKE         = 1 << 1;
constexpr std::uint8_t SLOT_FLAG_PENDING_DELETE    = 1 << 2;
constexpr std::uint8_t SLOT_FLAG_IS_MAPPED         = 1 << 3;
constexpr std::uint8_t SLOT_FLAG_PT_BACKING        = 1 << 4;
constexpr std::uint8_t SLOT_FLAG_ORIGINAL          = 1 << 5;

class KernelObject {
protected:
    std::uint32_t ref_count_{1};
    ObjectType    obj_type_{ObjectType::Unknown};
    bool          is_untyped_backed_{true};
    bool          is_revoked_{false};

public:
    explicit KernelObject(ObjectType t = ObjectType::Unknown, bool untyped = true)
        : ref_count_(1), obj_type_(t), is_untyped_backed_(untyped), is_revoked_(false) {}

    virtual ~KernelObject() = default;

    ObjectType objectType() const { return obj_type_; }
    bool isUntypedBacked() const { return is_untyped_backed_; }
    void setUntypedBacked(bool untyped) { is_untyped_backed_ = untyped; }

    bool isRevoked() const { return is_revoked_; }
    void markRevoked() { is_revoked_ = true; }

    void add_ref() { ++ref_count_; }
    void release() {
        if (ref_count_ > 0 && --ref_count_ == 0) {
            destroy();
        }
    }
    std::uint32_t get_ref_count() const { return ref_count_; }

    virtual void destroy() {
        if (!is_untyped_backed_) {
            delete this;
        } else {
            this->~KernelObject();
        }
    }
};

struct alignas(64) Capability {
    alignas(8) std::uint8_t data[32]{};       // 32 bytes
    std::uint64_t flags{0};                  //  8 bytes
    Capability*   cdt_parent{nullptr};       //  8 bytes
    Capability*   cdt_next_child{nullptr};   //  8 bytes
    Capability*   cdt_next_sibling{nullptr}; //  8 bytes

    Capability() = default;
    Capability(const Capability&) = delete;
    Capability& operator=(const Capability&) = delete;
    Capability(Capability&&) = delete;
    Capability& operator=(Capability&&) = delete;
    ~Capability() = default;

    bool is_null() const { return type() == CapType::Null; }
    bool is_valid() const { return !is_null(); }

    CapType type() const { return static_cast<CapType>(flags & 0xFF); }
    void set_type(CapType t) {
        flags = (flags & ~0xFFULL) | static_cast<std::uint8_t>(t);
    }

    std::uint8_t slot_flags() const {
        return static_cast<std::uint8_t>((flags >> 8) & 0xFF);
    }
    bool has_slot_flag(std::uint8_t f) const {
        return (slot_flags() & f) != 0;
    }
    void set_slot_flag(std::uint8_t f) {
        flags |= (static_cast<std::uint64_t>(f) << 8);
    }
    void clear_slot_flag(std::uint8_t f) {
        flags &= ~(static_cast<std::uint64_t>(f) << 8);
    }

    std::uint16_t map_entry_index() const {
        return static_cast<std::uint16_t>((flags >> 16) & 0x1FFULL);
    }
    void set_map_entry_index(std::uint16_t idx) {
        flags = (flags & ~(0x1FFULL << 16)) | ((static_cast<std::uint64_t>(idx) & 0x1FFULL) << 16);
    }

    CapRights rights() const {
        return CapRights::from_raw(static_cast<std::uint32_t>((flags >> 32) & 0xFFFFFFFF));
    }
    void set_rights(CapRights r) {
        flags = (flags & 0x00000000FFFFFFFFULL) | (static_cast<std::uint64_t>(r.raw()) << 32);
    }
    bool has_rights(CapRights r) const {
        return r.is_subset_of(rights());
    }
    bool can_duplicate() const {
        return is_valid() && rights().has(SlotRights::DUPLICATE);
    }

    KernelObject* object() const {
        if (has_slot_flag(SLOT_FLAG_HAS_KERNEL_OBJECT)) {
            return *reinterpret_cast<KernelObject* const*>(data);
        }
        return nullptr;
    }

    void clear_without_release() {
        __builtin_memset(data, 0, sizeof(data));
        flags = 0;
        cdt_parent = nullptr;
        cdt_next_child = nullptr;
        cdt_next_sibling = nullptr;
    }

    void release_and_clear();
};
static_assert(sizeof(Capability) == 64, "Capability slot must be exactly 64 bytes");

// Type-safe Capability Data Layouts (32 bytes each)
struct FrameData {
    std::uintptr_t   phys_addr;
    PageTableObject* parent_pt;   // バインド中またはマップ先の親PT
    Capability*      map_next;    // 双方向リスト next
    Capability*      map_prev;    // 双方向リスト prev
};

struct PageTableData {
    PageTableObject* self_pt;         // 自身の PageTableObject
    PageTableObject* parent_pt;       // 親 PageTableObject
    Capability*      parent_map_next; // 親の mapped_slots_head_ リスト next
    Capability*      self_map_next;   // 自身の self_mapped_slots_head_ リスト next
};

struct UntypedData {
    std::uintptr_t phys_base;
    std::size_t    size_bytes;
    std::size_t    watermark;
    std::uint64_t  is_device; // 0: 通常RAM, 1: デバイスメモリ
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
    std::uint64_t reserved[2];
};

// 権限専用キャパビリティ用（データなし・32B予約）
struct IRQBatonControlData {
    std::uint64_t reserved[4];
};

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
    std::uint64_t reserved;      // 将来の拡張用 (8 bytes)
};
static_assert(sizeof(SendEndpointData) == 32);

using EndpointData = SendEndpointData; // 互換用

struct NotificationData {
    Notification* notification;
    std::uint64_t badge;
    std::uint64_t reserved[2];
};

struct BatonData {
    Baton*        baton;
    std::uint64_t badge;
    std::uint64_t reserved[2];
};

static_assert(sizeof(FrameData) == 32);
static_assert(sizeof(PageTableData) == 32);
static_assert(sizeof(UntypedData) == 32);
static_assert(sizeof(IOPortData) == 32);
static_assert(sizeof(IRQHandlerData) == 32);
static_assert(sizeof(IRQBatonControlData) == 32);
static_assert(sizeof(CNodeData) == 32);
static_assert(sizeof(TcbData) == 32);
static_assert(sizeof(RecvEndpointData) == 32);
static_assert(sizeof(SendEndpointData) == 32);
static_assert(sizeof(NotificationData) == 32);
static_assert(sizeof(BatonData) == 32);

template <typename T>
concept ValidCapData = (sizeof(std::remove_const_t<T>) <= 32) && (alignof(std::remove_const_t<T>) <= 8);

template <CapType ExpectedType>
struct CapTraitsBase {
    static constexpr CapType expected_type = ExpectedType;
    static constexpr bool matches(CapType t) {
        return t == ExpectedType;
    }
};

template <typename T>
struct CapTraits;

template <> struct CapTraits<FrameData>           : CapTraitsBase<CapType::Frame> {};
template <> struct CapTraits<UntypedData>         : CapTraitsBase<CapType::UntypedMemory> {};
template <> struct CapTraits<IOPortData>          : CapTraitsBase<CapType::IOPort> {};
template <> struct CapTraits<IRQHandlerData>      : CapTraitsBase<CapType::IRQHandler> {};
template <> struct CapTraits<IRQBatonControlData> : CapTraitsBase<CapType::IRQBatonControl> {};
template <> struct CapTraits<CNodeData>           : CapTraitsBase<CapType::CNode> {};
template <> struct CapTraits<TcbData>             : CapTraitsBase<CapType::TCB> {};
template <> struct CapTraits<RecvEndpointData>    : CapTraitsBase<CapType::RecvEndpoint> {};
template <> struct CapTraits<SendEndpointData>    : CapTraitsBase<CapType::SendEndpoint> {};
template <> struct CapTraits<NotificationData>    : CapTraitsBase<CapType::Notification> {};
template <> struct CapTraits<BatonData>           : CapTraitsBase<CapType::Baton> {};

// PageTableData: PageTable と VSpace (Level 4) の両方に合致
template <>
struct CapTraits<PageTableData> {
    static constexpr CapType expected_type = CapType::PageTable;
    static constexpr bool matches(CapType t) {
        return t == CapType::PageTable || t == CapType::VSpace;
    }
};

template <ValidCapData DataType>
class TypedCap {
private:
    using RawDataType = std::remove_const_t<DataType>;
    using SlotPtr = std::conditional_t<std::is_const_v<DataType>, const Capability*, Capability*>;
    SlotPtr slot_{nullptr};

public:
    TypedCap() = default;
    explicit TypedCap(SlotPtr slot) : slot_(slot) {}

    // Converting constructor from non-const TypedCap
    template <typename OtherDataType>
        requires (std::is_same_v<std::remove_const_t<OtherDataType>, RawDataType> && std::is_const_v<DataType>)
    TypedCap(const TypedCap<OtherDataType>& other) : slot_(other.raw_slot()) {}

    // Capability* からの構築
    static TypedCap from(Capability* slot) requires (!std::is_const_v<DataType>) {
        if (!slot || slot->is_null()) return TypedCap(nullptr);
        if constexpr (requires { CapTraits<RawDataType>::matches(slot->type()); }) {
            if (!CapTraits<RawDataType>::matches(slot->type())) {
                return TypedCap(nullptr);
            }
        }
        return TypedCap(slot);
    }

    // const Capability* からの構築
    static TypedCap<const DataType> from(const Capability* slot) {
        if (!slot || slot->is_null()) return TypedCap<const DataType>(nullptr);
        if constexpr (requires { CapTraits<RawDataType>::matches(slot->type()); }) {
            if (!CapTraits<RawDataType>::matches(slot->type())) {
                return TypedCap<const DataType>(nullptr);
            }
        }
        return TypedCap<const DataType>(slot);
    }

    bool is_valid() const { return slot_ != nullptr; }
    explicit operator bool() const { return is_valid(); }

    DataType* operator->() const { return reinterpret_cast<DataType*>(const_cast<std::uint8_t*>(slot_->data)); }
    DataType& operator*() const  { return *reinterpret_cast<DataType*>(const_cast<std::uint8_t*>(slot_->data)); }

    SlotPtr raw_slot() const { return slot_; }
    CapRights rights() const { return slot_->rights(); }
    bool has_rights(CapRights r) const { return slot_->has_rights(r); }
};

template <typename DataType>
using ConstTypedCap = TypedCap<const DataType>;

void cdt_insert_child(Capability* parent, Capability* child);
bool cdt_move_slot(Capability* dest, Capability* src);
void cdt_remove_and_reparent(Capability* target);
void cdt_revoke_subtree(Capability* root);

// Helper functions to initialize capability slots
inline void init_tcb_slot(Capability* slot, TCB* tcb, CapRights rights, std::uint64_t badge = 0) {
    slot->clear_without_release();
    auto cap = TypedCap<TcbData>(slot);
    *cap = TcbData{
        .tcb = tcb,
        .badge = badge,
        .reserved = {0, 0}
    };
    slot->flags = static_cast<std::uint8_t>(CapType::TCB)
                | (static_cast<std::uint64_t>(SLOT_FLAG_HAS_KERNEL_OBJECT) << 8)
                | (static_cast<std::uint64_t>(rights.raw()) << 32);
}

void init_recv_endpoint_slot(Capability* slot, Endpoint* ep, CapRights rights = CapRights::ALL);
void init_send_endpoint_slot(Capability* slot, Endpoint* ep, CapRights rights = CapRights::ALL, std::uint64_t badge = 0, std::uint64_t mode = 0);
inline void init_endpoint_slot(Capability* slot, Endpoint* ep, CapRights rights = CapRights::ALL, std::uint64_t badge = 0, std::uint64_t mode = 0) {
    init_send_endpoint_slot(slot, ep, rights, badge, mode);
}

inline void init_notification_slot(Capability* slot, Notification* notif, CapRights rights, std::uint64_t badge = 0) {
    slot->clear_without_release();
    auto cap = TypedCap<NotificationData>(slot);
    *cap = NotificationData{
        .notification = notif,
        .badge = badge,
        .reserved = {0, 0}
    };
    slot->flags = static_cast<std::uint8_t>(CapType::Notification)
                | (static_cast<std::uint64_t>(SLOT_FLAG_HAS_KERNEL_OBJECT) << 8)
                | (static_cast<std::uint64_t>(rights.raw()) << 32);
}

inline void init_baton_slot(Capability* slot, Baton* baton, CapRights rights, std::uint64_t badge = 0) {
    slot->clear_without_release();
    auto cap = TypedCap<BatonData>(slot);
    *cap = BatonData{
        .baton = baton,
        .badge = badge,
        .reserved = {0, 0}
    };
    slot->flags = static_cast<std::uint8_t>(CapType::Baton)
                | (static_cast<std::uint64_t>(SLOT_FLAG_HAS_KERNEL_OBJECT) << 8)
                | (static_cast<std::uint64_t>(rights.raw()) << 32);
}

inline void init_cnode_slot(Capability* slot, CNode* cnode, CapRights rights = CapRights::ALL,
                            std::uint64_t guard_val = 0, std::uint8_t guard_size = 0) {
    slot->clear_without_release();
    auto cap = TypedCap<CNodeData>(slot);
    *cap = CNodeData{
        .cnode = cnode,
        .guard_val = guard_val,
        .guard_size = guard_size,
        .reserved_pad = {0, 0, 0, 0, 0, 0, 0},
        .reserved = 0
    };
    CapRights default_r = (rights == CapRights::ALL) ? CapRights::ALL : rights;
    slot->flags = static_cast<std::uint8_t>(CapType::CNode)
                | (static_cast<std::uint64_t>(SLOT_FLAG_HAS_KERNEL_OBJECT) << 8)
                | (static_cast<std::uint64_t>(default_r.raw()) << 32);
}

inline void init_untyped_slot(Capability* slot, std::uintptr_t phys_base, std::size_t size_bytes, bool is_device = false) {
    slot->clear_without_release();
    auto cap = TypedCap<UntypedData>(slot);
    *cap = UntypedData{
        .phys_base = phys_base,
        .size_bytes = size_bytes,
        .watermark = 0,
        .is_device = is_device ? 1ULL : 0ULL
    };
    CapRights r = CapRights(SlotRights::TRANSFER | SlotRights::REVOKE, CommRights::ALL, static_cast<std::uint16_t>(ObjectRights::Untyped::RETYPE)) | CapRights::WRITE;
    slot->flags = static_cast<std::uint8_t>(CapType::UntypedMemory)
                | (static_cast<std::uint64_t>(r.raw()) << 32);
}

inline void init_frame_slot(Capability* slot, std::uintptr_t phys_addr, CapRights rights = CapRights::ALL, bool is_original = true) {
    slot->clear_without_release();
    auto cap = TypedCap<FrameData>(slot);
    *cap = FrameData{
        .phys_addr = phys_addr,
        .parent_pt = nullptr,
        .map_next = nullptr,
        .map_prev = nullptr
    };
    CapRights default_r = (rights == CapRights::ALL) ? CapRights::ALL : rights;
    slot->flags = static_cast<std::uint8_t>(CapType::Frame)
                | (static_cast<std::uint64_t>(default_r.raw()) << 32);
    if (is_original) {
        slot->set_slot_flag(SLOT_FLAG_ORIGINAL);
    }
}

inline void init_frame_slot(Capability* slot, std::uintptr_t phys_addr, std::size_t /*size_bytes*/, CapRights rights = CapRights::ALL) {
    init_frame_slot(slot, phys_addr, rights, true);
}

inline void init_frame_slot(Capability* slot, std::uintptr_t phys_addr, std::size_t /*size_bytes*/, CapRights rights, bool is_original) {
    init_frame_slot(slot, phys_addr, rights, is_original);
}

inline void init_pagetable_object_slot(Capability* slot, PageTableObject* pt_obj, std::uint8_t level, CapRights rights = CapRights::ALL) {
    slot->clear_without_release();
    auto cap = TypedCap<PageTableData>(slot);
    *cap = PageTableData{
        .self_pt = pt_obj,
        .parent_pt = nullptr,
        .parent_map_next = nullptr,
        .self_map_next = nullptr
    };
    CapRights default_r = (rights == CapRights::ALL) ? CapRights::ALL : rights;
    CapType t = (level == 4) ? CapType::VSpace : CapType::PageTable;
    slot->flags = static_cast<std::uint8_t>(t)
                | (static_cast<std::uint64_t>(SLOT_FLAG_HAS_KERNEL_OBJECT) << 8)
                | (static_cast<std::uint64_t>(default_r.raw()) << 32);
}

inline void init_ioport_slot(Capability* slot, std::uint16_t base_port, std::uint32_t port_count) {
    slot->clear_without_release();
    auto cap = TypedCap<IOPortData>(slot);
    *cap = IOPortData{
        .base_port = base_port,
        .reserved16 = 0,
        .port_count = port_count,
        .reserved64 = {0, 0, 0}
    };
    CapRights r = CapRights(SlotRights::TRANSFER | SlotRights::REVOKE, CommRights::ALL,
                            static_cast<std::uint16_t>(ObjectRights::IOPort::PORT_IN | ObjectRights::IOPort::PORT_OUT));
    slot->flags = static_cast<std::uint8_t>(CapType::IOPort)
                | (static_cast<std::uint64_t>(r.raw()) << 32);
}

inline void init_irq_control_slot(Capability* slot) {
    slot->clear_without_release();
    auto cap = TypedCap<IRQBatonControlData>(slot);
    *cap = IRQBatonControlData{
        .reserved = {0, 0, 0, 0}
    };
    CapRights r = CapRights::ALL;
    slot->flags = static_cast<std::uint8_t>(CapType::IRQBatonControl)
                | (static_cast<std::uint64_t>(r.raw()) << 32);
}

inline void init_irq_handler_slot(Capability* slot, std::uint8_t vector, IRQHandler* handler) {
    slot->clear_without_release();
    auto cap = TypedCap<IRQHandlerData>(slot);
    *cap = IRQHandlerData{
        .vector = vector,
        .handler = handler,
        .reserved = {0, 0}
    };
    CapRights r = CapRights::ALL;
    slot->flags = static_cast<std::uint8_t>(CapType::IRQHandler)
                | (static_cast<std::uint64_t>(r.raw()) << 32);
}

} // namespace oz
