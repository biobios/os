#pragma once

#include <oz/CapabilityTypes.hpp>
#include <cstddef>
#include <cstdint>
#include <new>

namespace oz {

class PageTableObject;
class IOPageTableObject;
struct PciDeviceEntry;
struct CdtNode;
struct Capability;
struct ObjectHeader;

[[noreturn]] void kernel_panic(const char* msg);
void pt_shadow_release(CdtNode* node);
void io_pt_shadow_release(CdtNode* node);
void release_dead_object(ObjectHeader* obj);
void destroy_dead_object(ObjectHeader* obj);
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

void cdt_insert_child(CdtNode* parent, CdtNode* child);
void cdt_remove_and_reparent(CdtNode* target);
void cdt_revoke_subtree(CdtNode* root);
void cdt_revoke_children(CdtNode* root);

} // namespace oz
