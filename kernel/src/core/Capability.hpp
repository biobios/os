#pragma once

#include <oz/CapabilityTypes.hpp>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <new>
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
struct CdtNode;
struct Capability;
struct ObjectHeader;
[[noreturn]] void kernel_panic(const char* msg);
void pt_shadow_release(CdtNode* node);
void io_pt_shadow_release(CdtNode* node);
void release_dead_object(ObjectHeader* obj);
bool is_in_destruction_drain();

enum class BindingSlotKind : std::uint8_t {
    None = 0,
    ThreadVSpace,
    ThreadFaultEp,
    ThreadFaultNotif,
    ThreadOwnSchedNode,
    NotifParent,
    EndpointBoundNotif,
    SchedNodeBoundNotif,
    SchedNodeCallee,
    IrqNotif,
    IommuGroupIoas,
    IommuGroupFaultNotif,
    DeviceIrq,
};

// 空の完全型プライマリテンプレート（`struct Capability` より前に宣言）
// BindingSlotKind::None 等はメンバ未定義のため呼び出しはコンパイルエラーになりつつ、
// `requires` ベースの負のコンパイル時テストでも SFINAE フレンドリに評価できる
template <BindingSlotKind K>
struct BindingTraits {};

enum class KernelObjectKind : std::uint8_t {
    RamObject       = 0,
    PageTableObject = 1,
    CNode           = 2,
    Endpoint        = 3,
    Notification    = 4,
    SchedNode             = 5,
    TCB               = 6,
    IOPageTableObject = 7,
};

struct ObjectHeader {
    ObjectHeader*    next_dead_{nullptr}; // 8B: 破棄キュー次ノード（タグなし純粋ポインタ）
    std::uint32_t    ref_count_{1};       // 4B: 参照カウント
    KernelObjectKind kind_{};             // 1B: 生存中・破棄中とも有効なオブジェクト種別
    [[maybe_unused]] std::uint8_t pad_[3]{0}; // 3B: 明示パディング

    explicit ObjectHeader(KernelObjectKind k) : kind_(k) {}

    KernelObjectKind kind() const { return kind_; }
    void add_ref() {
        if (ref_count_ == 0xFFFFFFFFu) kernel_panic("ObjectHeader: ref_count overflow");
        ++ref_count_;
    }
    bool release_ref() {
        if (ref_count_ == 0) kernel_panic("ObjectHeader: ref_count underflow");
        return --ref_count_ == 0;
    }
    void release() {
        if (release_ref()) {
            release_dead_object(this);
        }
    }
    std::uint32_t get_ref_count() const { return ref_count_; }
};
static_assert(sizeof(ObjectHeader) == 16, "ObjectHeader must be 16 bytes");

struct alignas(8) CdtNode {
private:
    static constexpr std::uint64_t PT_SHADOW_FLAG_DEVICE_OWNER = 1ULL << 32;

    CdtNode*      cdt_parent_{nullptr};       //  8 bytes
    union {
        CdtNode*           next_child_{nullptr};    //  8 bytes
        PageTableObject*   shadow_child_pt_;        //  8 bytes (CapType::PtShadow 専用)
        IOPageTableObject* shadow_child_iopt_;      //  8 bytes (CapType::IoPtShadow 専用)
        PciDeviceEntry*    shadow_owner_device_;    //  8 bytes (CapType::PtShadow && PT_SHADOW_FLAG_DEVICE_OWNER)
    };
    CdtNode*      cdt_next_sibling_{nullptr}; //  8 bytes
    std::uint64_t flags_{0};                  //  8 bytes
    //   [7:0]   CapType (including PtShadow = 0xF0, RamRoot = 0xF1)
    //   [15:8]  BindingSlotKind (0 = None; non-zero = kernel binding CSlot)
    //   [31:16] pt_entry_index (0..511, when type() == CapType::PtShadow; unused otherwise)
    //   [63:32] CapRights (Capability slots only)

public:
    CdtNode* parent() const { return cdt_parent_; }
    void set_parent(CdtNode* p) { cdt_parent_ = p; }
    CdtNode* next_sibling() const { return cdt_next_sibling_; }
    void set_next_sibling(CdtNode* s) { cdt_next_sibling_ = s; }
    std::uint64_t flags() const { return flags_; }
    void set_flags(std::uint64_t f) { flags_ = f; }
    void reset_node() {
        cdt_parent_       = nullptr;
        next_child_       = nullptr;
        cdt_next_sibling_ = nullptr;
        flags_            = 0;
    }

    CapType type() const { return static_cast<CapType>(flags_ & 0xFF); }

    CdtNode* first_child() const {
        return is_shadow_node() ? nullptr : next_child_;
    }
    void set_first_child(CdtNode* c) {
        if (is_shadow_node()) kernel_panic("CdtNode: shadow node cannot have CDT children");
        next_child_ = c;
    }

    bool has_shadow_owner_device() const {
        return is_pt_shadow() && (flags_ & PT_SHADOW_FLAG_DEVICE_OWNER) != 0;
    }

    void set_shadow_child_pt(PageTableObject* child_pt) {
        if (!is_pt_shadow()) kernel_panic("CdtNode: set_shadow_child_pt on non-PT_SHADOW");
        flags_ &= ~PT_SHADOW_FLAG_DEVICE_OWNER;
        shadow_child_pt_ = child_pt;
    }
    PageTableObject* take_shadow_child_pt() {
        if (!is_pt_shadow()) kernel_panic("CdtNode: take_shadow_child_pt on non-PT_SHADOW");
        if (has_shadow_owner_device()) return nullptr;
        PageTableObject* pt = shadow_child_pt_;
        shadow_child_pt_ = nullptr;
        return pt;
    }

    void set_shadow_owner_device(PciDeviceEntry* dev) {
        if (!is_pt_shadow()) kernel_panic("CdtNode: set_shadow_owner_device on non-PT_SHADOW");
        flags_ |= PT_SHADOW_FLAG_DEVICE_OWNER;
        shadow_owner_device_ = dev;
    }
    PciDeviceEntry* take_shadow_owner_device() {
        if (!is_pt_shadow()) kernel_panic("CdtNode: take_shadow_owner_device on non-PT_SHADOW");
        if (!has_shadow_owner_device()) return nullptr;
        PciDeviceEntry* dev = shadow_owner_device_;
        shadow_owner_device_ = nullptr;
        flags_ &= ~PT_SHADOW_FLAG_DEVICE_OWNER;
        return dev;
    }

    void set_shadow_child_iopt(IOPageTableObject* child_iopt) {
        if (!is_io_pt_shadow()) kernel_panic("CdtNode: set_shadow_child_iopt on non-IO_PT_SHADOW");
        shadow_child_iopt_ = child_iopt;
    }
    IOPageTableObject* take_shadow_child_iopt() {
        if (!is_io_pt_shadow()) kernel_panic("CdtNode: take_shadow_child_iopt on non-IO_PT_SHADOW");
        IOPageTableObject* pt = shadow_child_iopt_;
        shadow_child_iopt_ = nullptr;
        return pt;
    }

    std::size_t pt_shadow_index() const {
        return static_cast<std::size_t>((flags_ >> 16) & 0xFFFFULL);
    }

    BindingSlotKind binding_kind() const {
        return static_cast<BindingSlotKind>((flags_ >> 8) & 0xFF);
    }
    void set_binding_kind(BindingSlotKind kind) {
        flags_ = (flags_ & ~0x000000000000FF00ULL) | (static_cast<std::uint64_t>(kind) << 8);
    }
    bool is_kernel_binding() const {
        return binding_kind() != BindingSlotKind::None;
    }

    bool is_pt_shadow()    const { return type() == CapType::PtShadow; }
    bool is_io_pt_shadow() const { return type() == CapType::IoPtShadow; }
    bool is_shadow_node()  const { return is_pt_shadow() || is_io_pt_shadow(); }
    bool is_ram_root()     const { return type() == CapType::RamRoot; }
    bool is_internal_cdt_node() const {
        return static_cast<std::uint8_t>(flags_ & 0xFF) >= 0xF0;
    }
    bool is_null_node() const {
        return type() == CapType::Null;
    }
    void init_internal_node(CapType node_type, std::uint16_t aux = 0) {
        cdt_parent_ = nullptr;
        next_child_ = nullptr;
        cdt_next_sibling_ = nullptr;
        flags_ = static_cast<std::uint64_t>(node_type)
               | (static_cast<std::uint64_t>(aux) << 16);
    }
};
static_assert(sizeof(CdtNode) == 32, "CdtNode must be exactly 32 bytes");
static_assert(__is_standard_layout(CdtNode), "CdtNode must be standard-layout");

struct ShadowSlotArray {
    CdtNode slots[512];
};
static_assert(sizeof(ShadowSlotArray) == 512 * sizeof(CdtNode), "ShadowSlotArray must be 16 KiB");
static_assert(__is_trivially_destructible(ShadowSlotArray), "ShadowSlotArray must be trivially destructible");
static_assert(__is_standard_layout(ShadowSlotArray), "ShadowSlotArray must be standard-layout");

template <typename HwTable>
struct alignas(4096) ShadowedTableBody {
    HwTable         hw;      // +0x0000 .. +0x0FFF (4 KiB)
    ShadowSlotArray shadow;  // +0x1000 .. +0x4FFF (16 KiB, 512 x CdtNode)

    static constexpr std::uintptr_t SHADOW_OFFSET = sizeof(HwTable);
    static constexpr std::size_t    BODY_SIZE     = sizeof(HwTable) + sizeof(ShadowSlotArray);
    static constexpr std::size_t    BODY_PAGES    = BODY_SIZE / 4096ULL;

    static HwTable* hw_from_shadow_node(CdtNode* node, std::size_t idx) {
        static_assert(sizeof(HwTable) == 4096 && alignof(HwTable) == 4096);
        static_assert(__is_standard_layout(HwTable));
        static_assert(__is_standard_layout(ShadowedTableBody));
        static_assert(__builtin_offsetof(ShadowedTableBody, hw) == 0);
        static_assert(__builtin_offsetof(ShadowedTableBody, shadow) == 0x1000);
        static_assert(sizeof(ShadowedTableBody) == 0x5000);

        CdtNode* shadow_base = node - idx;
        auto* body = std::launder(reinterpret_cast<ShadowedTableBody*>(
            reinterpret_cast<std::uintptr_t>(shadow_base)
            - __builtin_offsetof(ShadowedTableBody, shadow)));
        return &body->hw;
    }
};

struct alignas(64) Capability : public CdtNode {
    alignas(8) std::uint8_t data[32]{};       // 32 bytes

    Capability() = default;
    Capability(const Capability&) = delete;
    Capability& operator=(const Capability&) = delete;
    Capability(Capability&&) = delete;
    Capability& operator=(Capability&&) = delete;
    ~Capability();

    bool is_null() const { return type() == CapType::Null; }
    bool is_valid() const { return !is_null(); }

    void set_type(CapType t) {
        set_flags((flags() & ~0xFFULL) | static_cast<std::uint8_t>(t));
    }

    CapRights rights() const {
        return CapRights::from_raw(static_cast<std::uint32_t>((flags() >> 32) & 0xFFFFFFFF));
    }
    void set_rights(CapRights r) {
        set_flags((flags() & 0x00000000FFFFFFFFULL) | (static_cast<std::uint64_t>(r.raw()) << 32));
    }
    bool has_rights(CapRights r) const {
        return r.is_subset_of(rights());
    }
    bool can_duplicate() const {
        return is_valid() && rights().has(SlotRights::DUPLICATE);
    }

    template <BindingSlotKind K>
        requires (requires { BindingTraits<K>::has_release_hook; } &&
                  BindingTraits<K>::has_release_hook)
    typename BindingTraits<K>::Owner* binding_owner_as() const;

    void clear_without_release() {
        __builtin_memset(data, 0, sizeof(data));
        reset_node();
    }

    void init_header(CapType t, CapRights r) {
        set_flags(static_cast<std::uint8_t>(t)
                  | (static_cast<std::uint64_t>(r.raw()) << 32));
    }

    void release_and_clear();
};
static_assert(sizeof(Capability) == 64, "Capability slot must be exactly 64 bytes");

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

template <ValidCapData DataType>
class TypedCap {
private:
    using RawDataType = std::remove_const_t<DataType>;
    using SlotPtr = std::conditional_t<std::is_const_v<DataType>, const Capability*, Capability*>;
    SlotPtr slot_{nullptr};

public:
    using ObjectRight = typename CapTraits<RawDataType>::ObjectRight;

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

    DataType* operator->() const {
        return std::launder(reinterpret_cast<DataType*>(const_cast<std::uint8_t*>(slot_->data)));
    }
    DataType& operator*() const {
        return *std::launder(reinterpret_cast<DataType*>(const_cast<std::uint8_t*>(slot_->data)));
    }

    SlotPtr raw_slot() const { return slot_; }
    CapRights rights() const { return slot_->rights(); }
    bool has_rights(CapRights r) const { return slot_->has_rights(r); }
    bool has_slot_right(SlotRights r) const {
        return slot_ && slot_->rights().has(r);
    }
    bool has_comm_right(CommRights r) const {
        return slot_ && slot_->rights().has(r);
    }

    template <typename R = ObjectRight>
        requires (!std::is_void_v<R> && std::is_same_v<R, ObjectRight>)
    bool has_right(R r) const {
        return slot_ && slot_->rights().has_object(r);
    }
};

template <typename DataType>
using ConstTypedCap = TypedCap<const DataType>;

// `<concepts>` 非依存（`<type_traits>` のみで freestanding 完結）
template <typename T>
concept SimpleBindingCapData =
    ValidCapData<T> &&
    __is_standard_layout(T) &&
    __is_trivially_copyable(T) &&
    (sizeof(T) == 32);

template <typename T>
concept BindingCapData =
    SimpleBindingCapData<T> &&
    requires(T& d) {
        d.binding_owner;
    } &&
    std::is_same_v<decltype(T::binding_owner), void*>;

static_assert(BindingCapData<PageTableData> && sizeof(PageTableData) == 32);
static_assert(BindingCapData<IOPageTableData> && sizeof(IOPageTableData) == 32);
static_assert(BindingCapData<IRQHandlerData> && sizeof(IRQHandlerData) == 32);
static_assert(BindingCapData<SendEndpointData> && sizeof(SendEndpointData) == 32);
static_assert(SimpleBindingCapData<SendNotificationData> && sizeof(SendNotificationData) == 32);
static_assert(!BindingCapData<SendNotificationData>);
static_assert(BindingCapData<SchedNodeData> && sizeof(SchedNodeData) == 32);

template <typename T>
consteval bool check_binding_owner_offset() {
    if constexpr (BindingCapData<T>) {
        return __builtin_offsetof(T, binding_owner) == 24;
    }
    return false;
}

template <typename OwnerT, SimpleBindingCapData CapDataT, typename TargetT,
          bool AllowMaskOverride = false, bool HasReleaseHook = false>
    requires (!HasReleaseHook || BindingCapData<CapDataT>)
struct BindingTraitsBase {
    using Owner   = OwnerT;
    using CapData = CapDataT;
    using Target  = TargetT;
    static constexpr bool allow_mask_override = AllowMaskOverride;
    static constexpr bool has_release_hook    = HasReleaseHook;

    static_assert(sizeof(CapDataT) == 32, "Binding CapData must be 32 bytes");
    static_assert(!HasReleaseHook || check_binding_owner_offset<CapDataT>(),
                  "CapData::binding_owner must reside at byte offset 24");

    static constexpr bool matches_type(CapType t) {
        return CapTraits<CapData>::matches(t);
    }
    static void on_release(Owner*, Target*) {}
};

template <> struct BindingTraits<BindingSlotKind::ThreadVSpace>
    : BindingTraitsBase<Thread, PageTableData, PageTableObject, false, true> {
    static void on_release(Thread* owner, PageTableObject* target);
};
template <> struct BindingTraits<BindingSlotKind::ThreadFaultEp>
    : BindingTraitsBase<Thread, SendEndpointData, Endpoint, false, true> {
    static void on_release(Thread* owner, Endpoint* target);
};
template <> struct BindingTraits<BindingSlotKind::ThreadFaultNotif>
    : BindingTraitsBase<Thread, SendNotificationData, Notification, true, false> {};
template <> struct BindingTraits<BindingSlotKind::ThreadOwnSchedNode>
    : BindingTraitsBase<Thread, SchedNodeData, SchedNode, false, true> {
    static void on_release(Thread* owner, SchedNode* target);
};
template <> struct BindingTraits<BindingSlotKind::NotifParent>
    : BindingTraitsBase<Notification, SendNotificationData, Notification, true, false> {};
template <> struct BindingTraits<BindingSlotKind::EndpointBoundNotif>
    : BindingTraitsBase<Endpoint, SendNotificationData, Notification, true, false> {};
template <> struct BindingTraits<BindingSlotKind::SchedNodeBoundNotif>
    : BindingTraitsBase<SchedNode, SendNotificationData, Notification, true, false> {};
template <> struct BindingTraits<BindingSlotKind::SchedNodeCallee>
    : BindingTraitsBase<SchedNode, SchedNodeData, SchedNode, false, true> {
    static void on_release(SchedNode* owner, SchedNode* target);
};
template <> struct BindingTraits<BindingSlotKind::IrqNotif>
    : BindingTraitsBase<IRQHandler, SendNotificationData, Notification, true, false> {};
template <> struct BindingTraits<BindingSlotKind::IommuGroupIoas>
    : BindingTraitsBase<IommuGroupEntry, IOPageTableData, IOPageTableObject, false, true> {
    static void on_release(IommuGroupEntry* owner, IOPageTableObject* target);
};
template <> struct BindingTraits<BindingSlotKind::IommuGroupFaultNotif>
    : BindingTraitsBase<IommuGroupEntry, SendNotificationData, Notification, true, false> {};
template <> struct BindingTraits<BindingSlotKind::DeviceIrq>
    : BindingTraitsBase<PciDeviceEntry, IRQHandlerData, IRQHandler, false, true> {
    static void on_release(PciDeviceEntry* owner, IRQHandler* target);
};

template <BindingSlotKind K>
    requires (requires { BindingTraits<K>::has_release_hook; } &&
              BindingTraits<K>::has_release_hook)
inline typename BindingTraits<K>::Owner* Capability::binding_owner_as() const {
    static_assert(K != BindingSlotKind::None);
    if (binding_kind() != K) {
        return nullptr;
    }
    using CapData = typename BindingTraits<K>::CapData;
    if (auto p = TypedCap<CapData>::from(this)) {
        return static_cast<typename BindingTraits<K>::Owner*>(p->binding_owner);
    }
    return nullptr;
}

void cdt_insert_child(CdtNode* parent, CdtNode* child);
void cdt_remove_and_reparent(CdtNode* target);
void cdt_revoke_subtree(CdtNode* root);
void cdt_revoke_children(CdtNode* root);

inline Capability::~Capability() {
    if (!is_null()) {
        cdt_remove_and_reparent(this);
    }
}

// Helper functions to initialize capability slots
#ifdef OZ_TESTING_KERNEL_CNODE
template <typename CNodeT>
    requires std::is_same_v<CNodeT, CNode>
inline void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, CNodeT* cnode,
                                  CapRights rights = CapRights::ALL,
                                  std::uint64_t guard_val = 0, std::uint8_t guard_size = 0) {
    if (!slot || !slot->is_null()) {
        kernel_panic("adopt_new_object_slot: target slot is not null");
    }
    if (!cnode || cnode->get_ref_count() != 1) {
        kernel_panic("adopt_new_object_slot: expected fresh object with ref_count == 1");
    }
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<CNodeData*>(slot->data), CNodeData{
        .cnode = cnode,
        .guard_val = guard_val,
        .guard_size = guard_size,
        .reserved_pad = {0, 0, 0, 0, 0, 0, 0},
        .reserved = 0
    });
    slot->init_header(CapType::CNode, rights);
    if (cdt_parent) {
        cdt_insert_child(cdt_parent, slot);
    }
}
#else
void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, TCB* tcb,
                           CapRights rights, std::uint64_t badge = 0);
void adopt_new_recv_endpoint_slot(Capability* slot, CdtNode* cdt_parent, Endpoint* ep,
                                  CapRights rights = CapRights::ALL);
void adopt_new_recv_notification_slot(Capability* slot, CdtNode* cdt_parent, Notification* notif,
                                      CapRights rights = CapRights::ALL);
void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, SchedNode* sched_node,
                           CapRights rights, std::uint64_t badge = 0);
void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, CNode* cnode,
                           CapRights rights = CapRights::ALL,
                           std::uint64_t guard_val = 0, std::uint8_t guard_size = 0);
void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, RamObject* ram,
                           CapRights rights = CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL));
void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, PageTableObject* pt_obj,
                           std::uint8_t level,
                           CapRights rights = CapRights::for_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::PageTable::ALL));
void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, IOPageTableObject* iopt_obj,
                           CapRights rights = CapRights::for_io_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::IOPageTable::ALL));

void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, TCB* tcb,
                          CapRights rights, std::uint64_t badge = 0);
void mint_recv_endpoint_slot(Capability* slot, CdtNode* cdt_parent, Endpoint* ep,
                             CapRights rights = CapRights::ALL);
void mint_send_endpoint_slot(Capability* slot, CdtNode* cdt_parent, Endpoint* ep,
                             CapRights rights = CapRights::ALL,
                             std::uint64_t badge = 0, std::uint64_t mode = 0);
void mint_recv_notification_slot(Capability* slot, CdtNode* cdt_parent, Notification* notif,
                                 CapRights rights = CapRights::ALL);
void mint_send_notification_slot(Capability* slot, CdtNode* cdt_parent, Notification* notif,
                                 CapRights rights = CapRights::ALL,
                                 std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0);
void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, SchedNode* sched_node,
                          CapRights rights, std::uint64_t badge = 0);
void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, CNode* cnode,
                          CapRights rights = CapRights::ALL,
                          std::uint64_t guard_val = 0, std::uint8_t guard_size = 0);
void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, RamObject* ram,
                          CapRights rights = CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL));
void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, PageTableObject* pt_obj,
                          std::uint8_t level,
                          CapRights rights = CapRights::for_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::PageTable::ALL));
void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, IOPageTableObject* iopt_obj,
                          CapRights rights = CapRights::for_io_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::IOPageTable::ALL));
#endif

#ifdef OZ_TESTING_KERNEL_CNODE
inline void init_frame_slot(Capability* slot, std::uintptr_t phys_base, std::uint32_t page_count,
                            CapRights rights = CapRights::ALL, std::uint32_t frame_flags = 0,
                            PciDeviceEntry* owner_device = nullptr) {
    if (!slot || !slot->is_null()) {
        kernel_panic("init_frame_slot: target slot is not null");
    }
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<FrameData*>(slot->data), FrameData{
        .phys_base = phys_base,
        .page_count = page_count,
        .frame_flags = frame_flags,
        .owner_device = owner_device,
        .reserved = 0
    });
    slot->init_header(CapType::Frame, rights);
}
#else
void init_frame_slot(Capability* slot, std::uintptr_t phys_base, std::uint32_t page_count,
                     CapRights rights = CapRights::ALL, std::uint32_t frame_flags = 0,
                     PciDeviceEntry* owner_device = nullptr);
#endif

inline void init_ioport_slot(Capability* slot, std::uint16_t base_port, std::uint32_t port_count) {
    if (!slot || !slot->is_null()) {
        kernel_panic("init_ioport_slot: target slot is not null");
    }
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<IOPortData*>(slot->data), IOPortData{
        .base_port = base_port,
        .reserved16 = 0,
        .port_count = port_count,
        .reserved64 = {0, 0, 0}
    });
    CapRights r = CapRights::for_ioport(
        SlotRights::DUPLICATE | SlotRights::REVOKE,
        CommRights::ALL,
        ObjectRights::IOPort::PORT_IN | ObjectRights::IOPort::PORT_OUT);
    slot->init_header(CapType::IOPort, r);
}

void init_irq_handler_slot(Capability* slot, std::uint8_t vector, IRQHandler* handler);
void on_irq_handler_cap_created(Capability* slot);

inline void init_placeholder_slot(Capability* slot, Thread* owner_thread) {
    if (!slot || !slot->is_null()) {
        kernel_panic("init_placeholder_slot: target slot is not null");
    }
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<PlaceholderData*>(slot->data), PlaceholderData{
        .owner_thread = owner_thread,
        .reserved = {0, 0, 0}
    });
    slot->init_header(CapType::Placeholder, CapRights::NONE);
}

inline void init_device_control_slot(Capability* slot, CapRights rights = CapRights::ALL) {
    if (!slot || !slot->is_null()) {
        kernel_panic("init_device_control_slot: target slot is not null");
    }
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<DeviceControlData*>(slot->data), DeviceControlData{});
    slot->init_header(CapType::DeviceControl, rights);
}

void init_iommu_group_slot(Capability* slot, IommuGroupEntry* group,
                           CapRights rights = CapRights::for_iommu_group(SlotRights::ALL, CommRights::ALL, ObjectRights::IommuGroup::ALL));
void init_device_slot(Capability* slot, PciDeviceEntry* dev,
                      CapRights rights = CapRights::for_device(SlotRights::ALL, CommRights::ALL, ObjectRights::Device::ALL));

} // namespace oz
