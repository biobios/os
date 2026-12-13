#pragma once

#include <oz/CapabilityTypes.hpp>
#include <cstdint>
#include <cstddef>
#include <type_traits>

namespace oz {

class PageTableObject;
class RamObject;
class ObjectSlab;
class CNode;
class IRQHandler;
class Endpoint;
class Thread;
#ifndef OZ_TESTING_KERNEL_CNODE
class TCB;
class Notification;
class Baton;
#endif
struct CdtNode;
struct Capability;
class KernelObject;
[[noreturn]] void kernel_panic(const char* msg);
void release_slab_backed_object(KernelObject* obj);
void pt_shadow_release(CdtNode* node);

// Node / Slot flags stored in CdtNode::flags bits [15:8]
constexpr std::uint8_t SLOT_FLAG_HAS_KERNEL_OBJECT = 1 << 0;
constexpr std::uint8_t SLOT_FLAG_IN_REVOKE         = 1 << 1;
constexpr std::uint8_t SLOT_FLAG_PENDING_DELETE    = 1 << 2;
constexpr std::uint8_t NODE_FLAG_PT_SHADOW         = 1 << 3;
constexpr std::uint8_t NODE_FLAG_RAM_ROOT          = 1 << 4;
constexpr std::uint8_t NODE_FLAG_SLAB_ROOT         = 1 << 5;
constexpr std::uint8_t SLOT_FLAG_KERNEL_BINDING    = 1 << 6;

enum class BindingSlotKind : std::uint8_t {
    None = 0,
    ThreadVSpace,
    ThreadFaultEp,
    ThreadFaultNotif,
    ThreadSchedNotif,
    ThreadOwnBaton,
    NotifParent,
    EndpointBoundNotif,
    BatonBoundNotif,
    IrqNotif,
};

void dispatch_binding_cslot_release(BindingSlotKind kind, void* owner, void* target);

class KernelObject {
protected:
    std::uint32_t ref_count_{1};
    ObjectType    obj_type_{ObjectType::Unknown};
    bool          is_placement_backed_{true};
    bool          is_revoked_{false};
    bool          is_slab_backed_{false};

public:
    explicit KernelObject(ObjectType t = ObjectType::Unknown, bool placement_backed = true, bool slab_backed = false)
        : ref_count_(1), obj_type_(t), is_placement_backed_(placement_backed), is_revoked_(false), is_slab_backed_(slab_backed) {}

    virtual ~KernelObject() = default;

    ObjectType objectType() const { return obj_type_; }
    bool isPlacementBacked() const { return is_placement_backed_; }
    void setPlacementBacked(bool placement_backed) { is_placement_backed_ = placement_backed; }
    bool isSlabBacked() const { return is_slab_backed_; }
    void setSlabBacked(bool slab_backed) { is_slab_backed_ = slab_backed; }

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
        if (is_slab_backed_) {
            release_slab_backed_object(this);
            return;
        }
        if (!is_placement_backed_) {
            delete this;
        } else {
            this->~KernelObject();
        }
    }
};
static_assert(sizeof(KernelObject) == 16, "KernelObject must stay 16 bytes");

struct alignas(8) CdtNode {
    CdtNode*      cdt_parent{nullptr};       //  8 bytes
private:
    union {
        CdtNode*         next_child_{nullptr};    //  8 bytes
        PageTableObject* shadow_child_pt_;        //  8 bytes (NODE_FLAG_PT_SHADOW 専用)
    };
protected:
    void clear_cdt_links() {
        cdt_parent = nullptr;
        next_child_ = nullptr;
        cdt_next_sibling = nullptr;
    }
public:
    CdtNode*      cdt_next_sibling{nullptr}; //  8 bytes
    std::uint64_t flags{0};                  //  8 bytes
    //   [7:0]   CapType
    //   [15:8]  node_flags (SLOT_FLAG_* / NODE_FLAG_*)
    //   [23:16] BindingSlotKind (when SLOT_FLAG_KERNEL_BINDING is set)
    //   [31:16] pt_entry_index (0..511, when NODE_FLAG_PT_SHADOW is set; mutually exclusive with BindingSlotKind)
    //   [31:24] reserved
    //   [63:32] CapRights (Capability slots only)

    CdtNode* first_child() const {
        return is_pt_shadow() ? nullptr : next_child_;
    }
    void set_first_child(CdtNode* c) {
        if (is_pt_shadow()) kernel_panic("CdtNode: PT_SHADOW cannot have CDT children");
        next_child_ = c;
    }

    void set_shadow_child_pt(PageTableObject* child_pt) {
        if (!is_pt_shadow()) kernel_panic("CdtNode: set_shadow_child_pt on non-PT_SHADOW");
        shadow_child_pt_ = child_pt;
    }
    PageTableObject* take_shadow_child_pt() {
        if (!is_pt_shadow()) kernel_panic("CdtNode: take_shadow_child_pt on non-PT_SHADOW");
        PageTableObject* pt = shadow_child_pt_;
        shadow_child_pt_ = nullptr;
        return pt;
    }

    std::uint16_t pt_shadow_index() const {
        return static_cast<std::uint16_t>((flags >> 16) & 0xFFFFU);
    }

    BindingSlotKind binding_kind() const {
        return static_cast<BindingSlotKind>((flags >> 16) & 0xFF);
    }
    void set_binding_kind(BindingSlotKind kind) {
        flags = (flags & ~0x0000000000FF0000ULL) | (static_cast<std::uint64_t>(kind) << 16);
    }

    std::uint8_t node_flags() const {
        return static_cast<std::uint8_t>((flags >> 8) & 0xFF);
    }
    bool has_node_flag(std::uint8_t f) const {
        return (node_flags() & f) != 0;
    }
    void set_node_flag(std::uint8_t f) {
        flags |= (static_cast<std::uint64_t>(f) << 8);
    }
    void clear_node_flag(std::uint8_t f) {
        flags &= ~(static_cast<std::uint64_t>(f) << 8);
    }

    bool is_pt_shadow() const { return has_node_flag(NODE_FLAG_PT_SHADOW); }
    bool is_ram_root()  const { return has_node_flag(NODE_FLAG_RAM_ROOT); }
    bool is_slab_root() const { return has_node_flag(NODE_FLAG_SLAB_ROOT); }
    bool is_internal_cdt_node() const {
        return has_node_flag(NODE_FLAG_PT_SHADOW | NODE_FLAG_RAM_ROOT | NODE_FLAG_SLAB_ROOT);
    }
    bool is_null_node() const {
        return !is_internal_cdt_node() && static_cast<CapType>(flags & 0xFF) == CapType::Null;
    }
    void init_internal_node(std::uint8_t type_flag, std::uint16_t aux = 0) {
        cdt_parent = nullptr;
        next_child_ = nullptr;
        cdt_next_sibling = nullptr;
        flags = (static_cast<std::uint64_t>(type_flag) << 8)
              | (static_cast<std::uint64_t>(aux) << 16);
    }
};
static_assert(sizeof(CdtNode) == 32, "CdtNode must be exactly 32 bytes");

struct alignas(64) Capability : public CdtNode {
    alignas(8) std::uint8_t data[32]{};       // 32 bytes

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

    std::uint8_t slot_flags() const { return node_flags(); }
    bool has_slot_flag(std::uint8_t f) const { return has_node_flag(f); }
    void set_slot_flag(std::uint8_t f) { set_node_flag(f); }
    void clear_slot_flag(std::uint8_t f) { clear_node_flag(f); }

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

    void* binding_owner() const {
        if (has_slot_flag(SLOT_FLAG_KERNEL_BINDING)) {
            return reinterpret_cast<void* const*>(data)[3];
        }
        return nullptr;
    }

    void clear_without_release() {
        __builtin_memset(data, 0, sizeof(data));
        flags = 0;
        clear_cdt_links();
    }

    void init_header(CapType t, std::uint8_t sflags, CapRights r) {
        flags = static_cast<std::uint8_t>(t)
              | (static_cast<std::uint64_t>(sflags) << 8)
              | (static_cast<std::uint64_t>(r.raw()) << 32);
    }

    void release_and_clear();
};
static_assert(sizeof(Capability) == 64, "Capability slot must be exactly 64 bytes");

constexpr std::uint32_t FRAME_FLAG_IS_DEVICE = 1u << 0;

// Type-safe Capability Data Layouts (32 bytes each)
struct FrameData {
    std::uintptr_t phys_base;   // 8 bytes: 4KB aligned physical base address
    std::uint32_t  page_count;  // 4 bytes: contiguous 4KB page count
    std::uint32_t  frame_flags; // 4 bytes: bit0 = FRAME_FLAG_IS_DEVICE
    std::uint64_t  reserved[2]; // 16 bytes
};

struct PageTableData {
    PageTableObject* self_pt;      // 8 bytes: PageTableObject*
    std::uint64_t    reserved[3];  // 24 bytes
};

struct RamData {
    RamObject*    ram;          // 8 bytes: RamObject*
    std::uint64_t reserved[3];  // 24 bytes
};

struct SlabData {
    ObjectSlab*   slab;         // 8 bytes: ObjectSlab*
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
    std::uint64_t reserved[2];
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

struct PlaceholderData {
    Thread*       owner_thread;
    CNode*        parent_cnode;
    std::uint64_t reserved[2];
};

static_assert(sizeof(FrameData) == 32);
static_assert(sizeof(PageTableData) == 32);
static_assert(sizeof(RamData) == 32);
static_assert(sizeof(SlabData) == 32);
static_assert(sizeof(IOPortData) == 32);
static_assert(sizeof(IRQHandlerData) == 32);
static_assert(sizeof(CNodeData) == 32);
static_assert(sizeof(TcbData) == 32);
static_assert(sizeof(RecvEndpointData) == 32);
static_assert(sizeof(SendEndpointData) == 32);
static_assert(sizeof(NotificationData) == 32);
static_assert(sizeof(BatonData) == 32);
static_assert(sizeof(PlaceholderData) == 32);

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
template <> struct CapTraits<RamData>             : CapTraitsBase<CapType::Ram> {};
template <> struct CapTraits<SlabData>            : CapTraitsBase<CapType::ObjectSlab> {};
template <> struct CapTraits<IOPortData>          : CapTraitsBase<CapType::IOPort> {};
template <> struct CapTraits<IRQHandlerData>      : CapTraitsBase<CapType::IRQHandler> {};
template <> struct CapTraits<CNodeData>           : CapTraitsBase<CapType::CNode> {};
template <> struct CapTraits<TcbData>             : CapTraitsBase<CapType::TCB> {};
template <> struct CapTraits<RecvEndpointData>    : CapTraitsBase<CapType::RecvEndpoint> {};
template <> struct CapTraits<SendEndpointData>    : CapTraitsBase<CapType::SendEndpoint> {};
template <> struct CapTraits<NotificationData>    : CapTraitsBase<CapType::Notification> {};
template <> struct CapTraits<BatonData>           : CapTraitsBase<CapType::Baton> {};
template <> struct CapTraits<PlaceholderData>     : CapTraitsBase<CapType::Placeholder> {};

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

void cdt_insert_child(CdtNode* parent, CdtNode* child);
void cdt_remove_and_reparent(CdtNode* target);
void cdt_revoke_subtree(CdtNode* root);
void cdt_revoke_children(CdtNode* root);

// Helper functions to initialize capability slots
inline void init_tcb_slot(Capability* slot, TCB* tcb, CapRights rights, std::uint64_t badge = 0) {
    slot->clear_without_release();
    auto cap = TypedCap<TcbData>(slot);
    *cap = TcbData{
        .tcb = tcb,
        .badge = badge,
        .reserved = {0, 0}
    };
    slot->init_header(CapType::TCB, SLOT_FLAG_HAS_KERNEL_OBJECT, rights);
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
    slot->init_header(CapType::Notification, SLOT_FLAG_HAS_KERNEL_OBJECT, rights);
}

inline void init_baton_slot(Capability* slot, Baton* baton, CapRights rights, std::uint64_t badge = 0) {
    slot->clear_without_release();
    auto cap = TypedCap<BatonData>(slot);
    *cap = BatonData{
        .baton = baton,
        .badge = badge,
        .reserved = {0, 0}
    };
    slot->init_header(CapType::Baton, SLOT_FLAG_HAS_KERNEL_OBJECT, rights);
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
    slot->init_header(CapType::CNode, SLOT_FLAG_HAS_KERNEL_OBJECT, rights);
}

inline void init_ram_slot(Capability* slot, RamObject* ram,
                          CapRights rights = CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL)) {
    slot->clear_without_release();
    auto cap = TypedCap<RamData>(slot);
    *cap = RamData{
        .ram = ram,
        .reserved = {0, 0, 0}
    };
    slot->init_header(CapType::Ram, SLOT_FLAG_HAS_KERNEL_OBJECT, rights);
}

inline void init_slab_slot(Capability* slot, ObjectSlab* slab,
                           CapRights rights = CapRights::for_slab(SlotRights::ALL, CommRights::ALL, ObjectRights::Slab::ALL)) {
    slot->clear_without_release();
    auto cap = TypedCap<SlabData>(slot);
    *cap = SlabData{
        .slab = slab,
        .reserved = {0, 0, 0}
    };
    slot->init_header(CapType::ObjectSlab, SLOT_FLAG_HAS_KERNEL_OBJECT, rights);
}

inline void init_frame_slot(Capability* slot, std::uintptr_t phys_base, std::uint32_t page_count,
                            CapRights rights = CapRights::ALL, std::uint32_t frame_flags = 0) {
    slot->clear_without_release();
    auto cap = TypedCap<FrameData>(slot);
    *cap = FrameData{
        .phys_base = phys_base,
        .page_count = page_count,
        .frame_flags = frame_flags,
        .reserved = {0, 0}
    };
    slot->init_header(CapType::Frame, 0, rights);
}

inline void init_pagetable_object_slot(Capability* slot, PageTableObject* pt_obj, std::uint8_t level,
                                       CapRights rights = CapRights::for_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::PageTable::ALL)) {
    slot->clear_without_release();
    auto cap = TypedCap<PageTableData>(slot);
    *cap = PageTableData{
        .self_pt = pt_obj,
        .reserved = {0, 0, 0}
    };
    CapType t = (level == 4) ? CapType::VSpace : CapType::PageTable;
    slot->init_header(t, SLOT_FLAG_HAS_KERNEL_OBJECT, rights);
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
    CapRights r = CapRights(SlotRights::DUPLICATE | SlotRights::REVOKE, CommRights::ALL,
                            static_cast<std::uint16_t>(ObjectRights::IOPort::PORT_IN | ObjectRights::IOPort::PORT_OUT));
    slot->init_header(CapType::IOPort, 0, r);
}

void init_irq_handler_slot(Capability* slot, std::uint8_t vector, IRQHandler* handler);
void on_irq_handler_cap_created(Capability* slot);

inline void init_placeholder_slot(Capability* slot, Thread* owner_thread, CNode* parent_cnode) {
    slot->clear_without_release();
    auto cap = TypedCap<PlaceholderData>(slot);
    *cap = PlaceholderData{
        .owner_thread = owner_thread,
        .parent_cnode = parent_cnode,
        .reserved = {0, 0}
    };
    slot->init_header(CapType::Placeholder, 0, CapRights::NONE);
}

} // namespace oz
