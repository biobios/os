#pragma once

#include "core/cap/CapData.hpp"
#include "core/cap/Cdt.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>

namespace oz {

// 空の完全型プライマリテンプレート（CapSlotOf より前に宣言）
// BindingSlotKind::None 等はメンバ未定義のため呼び出しはコンパイルエラーになりつつ、
// `requires` ベースの負のコンパイル時テストでも SFINAE フレンドリに評価できる
template <BindingSlotKind K>
struct BindingTraits {};

class CapSlot;

template <ValidCapData DataType>
    requires (sizeof(DataType) == 32 && __is_standard_layout(DataType) && __is_trivially_copyable(DataType))
class CapSlotOf;

template <typename T>
struct is_cap_slot_of : std::false_type {};

template <ValidCapData DataType>
    requires (sizeof(DataType) == 32 && __is_standard_layout(DataType) && __is_trivially_copyable(DataType))
struct is_cap_slot_of<CapSlotOf<DataType>> : std::true_type {};

template <typename T>
inline constexpr bool is_cap_slot_of_v = is_cap_slot_of<std::remove_cv_t<T>>::value;

template <typename T>
concept CapSlotLike = std::is_same_v<std::remove_cv_t<T>, CapSlot> || is_cap_slot_of_v<T>;

// 汎用 Capability スロット（64B, CdtNode コンポジション）
class alignas(64) CapSlot {
private:
    CdtNode cdt_{};                      // offset 0  (32B)
    alignas(8) std::uint8_t data_[32]{}; // offset 32 (32B)

public:
    CapSlot() = default;
    CapSlot(const CapSlot&) = delete;
    CapSlot& operator=(const CapSlot&) = delete;
    CapSlot(CapSlot&&) = delete;
    CapSlot& operator=(CapSlot&&) = delete;
    ~CapSlot();

    CdtNode* cdt_node() { return &cdt_; }
    const CdtNode* cdt_node() const { return &cdt_; }
    CdtLink* cdt_link() { return cdt_.cdt_link(); }
    const CdtLink* cdt_link() const { return cdt_.cdt_link(); }
    CdtHeader* cdt_header() { return cdt_.cdt_header(); }
    const CdtHeader* cdt_header() const { return cdt_.cdt_header(); }

    CdtHeader* parent() const { return cdt_.parent(); }
    CdtLink* first_child() const { return cdt_.first_child(); }
    CdtLink* next_sibling() const { return cdt_.next_sibling(); }

    std::uint64_t flags() const { return cdt_.flags(); }
    void set_flags(std::uint64_t f) { cdt_.set_flags(f); }

    CapType type() const { return cdt_.type(); }
    void set_type(CapType t) { cdt_.link_.set_type(t); }

    BindingSlotKind binding_kind() const { return cdt_.binding_kind(); }
    void set_binding_kind(BindingSlotKind kind) { cdt_.set_binding_kind(kind); }
    bool is_kernel_binding() const { return cdt_.is_kernel_binding(); }

    bool is_null() const { return type() == CapType::Null; }
    bool is_valid() const { return !is_null(); }
    bool is_clean_null() const {
        return is_null() && flags() == 0 &&
               parent() == nullptr && first_child() == nullptr && next_sibling() == nullptr;
    }

    CapRights rights() const { return cdt_.link_.rights(); }
    void set_rights(CapRights r) { cdt_.link_.set_rights(r); }
    bool has_rights(CapRights r) const { return r.is_subset_of(rights()); }
    bool can_duplicate() const {
        return is_valid() && rights().has(SlotRights::DUPLICATE);
    }

    void init_header(CapType t, CapRights r) {
        set_flags(static_cast<std::uint8_t>(t)
                  | (static_cast<std::uint64_t>(r.raw()) << 32));
    }

    template <ValidCapData DataType>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType) && __is_trivially_copyable(DataType))
    DataType* emplace_data(const DataType& value) {
        if (!is_clean_null()) {
            kernel_panic("CapSlot::emplace_data: target slot is not clean null");
        }
        return std::construct_at(reinterpret_cast<DataType*>(data_), value);
    }

    static constexpr bool verify_layout() {
        return __builtin_offsetof(CapSlot, cdt_) == 0 &&
               __builtin_offsetof(CapSlot, data_) == 32;
    }
};
static_assert(sizeof(CapSlot) == 64 && alignof(CapSlot) == 64 && __is_standard_layout(CapSlot),
              "CapSlot must be 64 bytes, 64B aligned, and standard-layout");
static_assert(CapSlot::verify_layout(),
              "CapSlot must place cdt_ at offset 0 and data_ at offset 32");

// 特定型 Capability スロット（64B, CdtNode コンポジション）
template <ValidCapData DataType>
    requires (sizeof(DataType) == 32 && __is_standard_layout(DataType) && __is_trivially_copyable(DataType))
class alignas(64) CapSlotOf {
private:
    CdtNode  cdt_{};  // offset 0  (32B)
    DataType data_{}; // offset 32 (32B)

public:
    using ValueType = DataType;

    CapSlotOf() = default;
    CapSlotOf(const CapSlotOf&) = delete;
    CapSlotOf& operator=(const CapSlotOf&) = delete;
    CapSlotOf(CapSlotOf&&) = delete;
    CapSlotOf& operator=(CapSlotOf&&) = delete;
    ~CapSlotOf();

    CdtNode* cdt_node() { return &cdt_; }
    const CdtNode* cdt_node() const { return &cdt_; }
    CdtLink* cdt_link() { return cdt_.cdt_link(); }
    const CdtLink* cdt_link() const { return cdt_.cdt_link(); }
    CdtHeader* cdt_header() { return cdt_.cdt_header(); }
    const CdtHeader* cdt_header() const { return cdt_.cdt_header(); }

    CdtHeader* parent() const { return cdt_.parent(); }
    CdtLink* first_child() const { return cdt_.first_child(); }
    CdtLink* next_sibling() const { return cdt_.next_sibling(); }

    std::uint64_t flags() const { return cdt_.flags(); }
    void set_flags(std::uint64_t f) { cdt_.set_flags(f); }

    CapType type() const { return cdt_.type(); }
    void set_type(CapType t) { cdt_.link_.set_type(t); }

    BindingSlotKind binding_kind() const { return cdt_.binding_kind(); }
    void set_binding_kind(BindingSlotKind kind) { cdt_.set_binding_kind(kind); }
    bool is_kernel_binding() const { return cdt_.is_kernel_binding(); }

    bool is_null() const { return type() == CapType::Null; }
    bool is_valid() const { return !is_null(); }
    bool is_clean_null() const {
        return is_null() && flags() == 0 &&
               parent() == nullptr && first_child() == nullptr && next_sibling() == nullptr;
    }

    CapRights rights() const { return cdt_.link_.rights(); }
    void set_rights(CapRights r) { cdt_.link_.set_rights(r); }
    bool has_rights(CapRights r) const { return r.is_subset_of(rights()); }
    bool can_duplicate() const {
        return is_valid() && rights().has(SlotRights::DUPLICATE);
    }

    DataType* get() { return is_valid() ? &data_ : nullptr; }
    const DataType* get() const { return is_valid() ? &data_ : nullptr; }

    template <BindingSlotKind K>
        requires (requires { BindingTraits<K>::has_release_hook; } &&
                  BindingTraits<K>::has_release_hook &&
                  std::is_same_v<DataType, typename BindingTraits<K>::CapData>)
    typename BindingTraits<K>::Owner* binding_owner_as() const;

    void init_header(CapType t, CapRights r) {
        set_flags(static_cast<std::uint8_t>(t)
                  | (static_cast<std::uint64_t>(r.raw()) << 32));
    }

    void set_data(const DataType& value) {
        if (!is_clean_null()) {
            kernel_panic("CapSlotOf::set_data: target slot is not clean null");
        }
        data_ = value;
    }

    static constexpr bool verify_layout() {
        return __builtin_offsetof(CapSlotOf, cdt_) == 0 &&
               __builtin_offsetof(CapSlotOf, data_) == 32;
    }
};

using CNodeSlot       = CapSlotOf<CNodeData>;
using PageTableSlot   = CapSlotOf<PageTableData>;
using IOPageTableSlot = CapSlotOf<IOPageTableData>;
using SendEpSlot      = CapSlotOf<SendEndpointData>;
using SendNotifSlot   = CapSlotOf<SendNotificationData>;
using SchedNodeSlot   = CapSlotOf<SchedNodeData>;
using IRQHandlerSlot  = CapSlotOf<IRQHandlerData>;

static_assert(sizeof(CNodeSlot) == 64 && alignof(CNodeSlot) == 64 && __is_standard_layout(CNodeSlot) && CNodeSlot::verify_layout());
static_assert(sizeof(PageTableSlot) == 64 && alignof(PageTableSlot) == 64 && __is_standard_layout(PageTableSlot) && PageTableSlot::verify_layout());
static_assert(sizeof(IOPageTableSlot) == 64 && alignof(IOPageTableSlot) == 64 && __is_standard_layout(IOPageTableSlot) && IOPageTableSlot::verify_layout());
static_assert(sizeof(SendEpSlot) == 64 && alignof(SendEpSlot) == 64 && __is_standard_layout(SendEpSlot) && SendEpSlot::verify_layout());
static_assert(sizeof(SendNotifSlot) == 64 && alignof(SendNotifSlot) == 64 && __is_standard_layout(SendNotifSlot) && SendNotifSlot::verify_layout());
static_assert(sizeof(SchedNodeSlot) == 64 && alignof(SchedNodeSlot) == 64 && __is_standard_layout(SchedNodeSlot) && SchedNodeSlot::verify_layout());
static_assert(sizeof(IRQHandlerSlot) == 64 && alignof(IRQHandlerSlot) == 64 && __is_standard_layout(IRQHandlerSlot) && IRQHandlerSlot::verify_layout());

// CapSlot / CapSlotOf<T> の共通非所有ポインタビュー（CdtNode* 経由で strict aliasing UB を回避）
class CapSlotPtr {
private:
    CdtNode* node_{nullptr};

public:
    constexpr CapSlotPtr() = default;
    constexpr CapSlotPtr(std::nullptr_t) : node_(nullptr) {}
    CapSlotPtr(CapSlot* slot) : node_(slot ? slot->cdt_node() : nullptr) {}
    template <ValidCapData DataType>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType) && __is_trivially_copyable(DataType))
    CapSlotPtr(CapSlotOf<DataType>* slot) : node_(slot ? slot->cdt_node() : nullptr) {}

    explicit constexpr operator bool() const { return node_ != nullptr; }
    constexpr bool operator==(const CapSlotPtr& other) const = default;
    constexpr bool operator==(std::nullptr_t) const { return node_ == nullptr; }

    operator CdtParentPtr() const { return CdtParentPtr(node_); }

    const CapSlotPtr* operator->() const { return this; }

    CdtNode* cdt_node() const { return node_; }
    CdtLink* cdt_link() const { return node_ ? node_->cdt_link() : nullptr; }
    CdtHeader* cdt_header() const { return node_ ? node_->cdt_header() : nullptr; }

    std::uint8_t* raw_data_bytes() const {
        return reinterpret_cast<std::uint8_t*>(node_) + 32;
    }

    std::uint64_t flags() const { return node_->flags(); }
    void set_flags(std::uint64_t f) const { node_->set_flags(f); }
    CapType type() const { return node_->type(); }
    void set_type(CapType t) const { node_->link_.set_type(t); }
    BindingSlotKind binding_kind() const { return node_->binding_kind(); }
    void set_binding_kind(BindingSlotKind kind) const { node_->set_binding_kind(kind); }
    bool is_kernel_binding() const { return node_->is_kernel_binding(); }

    bool is_null() const { return type() == CapType::Null; }
    bool is_valid() const { return !is_null(); }
    bool is_clean_null() const {
        return is_null() && flags() == 0 &&
               node_->parent() == nullptr && node_->first_child() == nullptr && node_->next_sibling() == nullptr;
    }

    CapRights rights() const { return node_->link_.rights(); }
    void set_rights(CapRights r) const { node_->link_.set_rights(r); }
    bool has_rights(CapRights r) const { return r.is_subset_of(rights()); }
    bool can_duplicate() const {
        return is_valid() && rights().has(SlotRights::DUPLICATE);
    }

    void init_header(CapType t, CapRights r) const {
        set_flags(static_cast<std::uint8_t>(t)
                  | (static_cast<std::uint64_t>(r.raw()) << 32));
    }
};

class ConstCapSlotPtr {
private:
    const CdtNode* node_{nullptr};

public:
    constexpr ConstCapSlotPtr() = default;
    constexpr ConstCapSlotPtr(std::nullptr_t) : node_(nullptr) {}
    ConstCapSlotPtr(CapSlotPtr p) : node_(p.cdt_node()) {}
    ConstCapSlotPtr(const CapSlot* slot) : node_(slot ? slot->cdt_node() : nullptr) {}
    template <ValidCapData DataType>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType) && __is_trivially_copyable(DataType))
    ConstCapSlotPtr(const CapSlotOf<DataType>* slot) : node_(slot ? slot->cdt_node() : nullptr) {}

    explicit constexpr operator bool() const { return node_ != nullptr; }
    constexpr bool operator==(const ConstCapSlotPtr& other) const = default;
    constexpr bool operator==(std::nullptr_t) const { return node_ == nullptr; }

    const ConstCapSlotPtr* operator->() const { return this; }

    const CdtNode* cdt_node() const { return node_; }
    const CdtLink* cdt_link() const { return node_ ? node_->cdt_link() : nullptr; }
    const CdtHeader* cdt_header() const { return node_ ? node_->cdt_header() : nullptr; }

    const std::uint8_t* raw_data_bytes() const {
        return reinterpret_cast<const std::uint8_t*>(node_) + 32;
    }

    std::uint64_t flags() const { return node_->flags(); }
    CapType type() const { return node_->type(); }
    BindingSlotKind binding_kind() const { return node_->binding_kind(); }
    bool is_kernel_binding() const { return node_->is_kernel_binding(); }

    bool is_null() const { return type() == CapType::Null; }
    bool is_valid() const { return !is_null(); }
    bool is_clean_null() const {
        return is_null() && flags() == 0 &&
               node_->parent() == nullptr && node_->first_child() == nullptr && node_->next_sibling() == nullptr;
    }

    CapRights rights() const { return node_->link_.rights(); }
    bool has_rights(CapRights r) const { return r.is_subset_of(rights()); }
    bool can_duplicate() const {
        return is_valid() && rights().has(SlotRights::DUPLICATE);
    }
};

// CDT 操作の型安全オーバーロード（親には CdtRoot* / CdtNode* / CapSlotLike* / CapSlotPtr のみ許可）
template <CapSlotLike P>
inline void cdt_insert_child(P* parent, CdtLink* child) {
    cdt_insert_child(parent ? parent->cdt_node() : nullptr, child);
}
template <CapSlotLike P>
inline void cdt_insert_child(P* parent, CdtNode* child) {
    cdt_insert_child(parent ? parent->cdt_node() : nullptr, child);
}
template <CapSlotLike P, typename T>
inline void cdt_insert_child(P* parent, CdtLeaf<T>* child) {
    cdt_insert_child(parent ? parent->cdt_node() : nullptr, child);
}
template <CapSlotLike P, CapSlotLike C>
inline void cdt_insert_child(P* parent, C* child) {
    cdt_insert_child(parent ? parent->cdt_node() : nullptr, child ? child->cdt_link() : nullptr);
}
template <CapSlotLike C>
inline void cdt_insert_child(CdtRoot* parent, C* child) {
    cdt_insert_child(parent, child ? child->cdt_link() : nullptr);
}
template <CapSlotLike C>
inline void cdt_insert_child(CdtNode* parent, C* child) {
    cdt_insert_child(parent, child ? child->cdt_link() : nullptr);
}
inline void cdt_insert_child(CapSlotPtr parent, CdtLink* child) {
    cdt_insert_child(parent.cdt_node(), child);
}
inline void cdt_insert_child(CapSlotPtr parent, CdtNode* child) {
    cdt_insert_child(parent.cdt_node(), child);
}
template <typename T>
inline void cdt_insert_child(CapSlotPtr parent, CdtLeaf<T>* child) {
    cdt_insert_child(parent.cdt_node(), child);
}
template <CapSlotLike C>
inline void cdt_insert_child(CapSlotPtr parent, C* child) {
    cdt_insert_child(parent.cdt_node(), child ? child->cdt_link() : nullptr);
}
inline void cdt_insert_child(CapSlotPtr parent, CapSlotPtr child) {
    cdt_insert_child(parent.cdt_node(), child.cdt_link());
}
inline void cdt_insert_child(CdtRoot* parent, CapSlotPtr child) {
    cdt_insert_child(parent, child.cdt_link());
}
inline void cdt_insert_child(CdtNode* parent, CapSlotPtr child) {
    cdt_insert_child(parent, child.cdt_link());
}
template <CapSlotLike P>
inline void cdt_insert_child(P* parent, CapSlotPtr child) {
    cdt_insert_child(parent ? parent->cdt_node() : nullptr, child.cdt_link());
}

template <CapSlotLike S>
inline void cdt_remove_and_reparent(S* target) {
    cdt_remove_and_reparent(target ? target->cdt_link() : nullptr);
}
inline void cdt_remove_and_reparent(CapSlotPtr target) {
    cdt_remove_and_reparent(target.cdt_link());
}

template <CapSlotLike S>
inline void cdt_revoke_children(S* root) {
    cdt_revoke_children(root ? root->cdt_node() : nullptr);
}
inline void cdt_revoke_children(CapSlotPtr root) {
    cdt_revoke_children(root.cdt_node());
}

template <CapSlotLike S>
inline void cdt_revoke_subtree(S* root) {
    cdt_revoke_subtree(root ? root->cdt_node() : nullptr);
}
inline void cdt_revoke_subtree(CapSlotPtr root) {
    cdt_revoke_subtree(root.cdt_node());
}

inline bool is_descendant_of(ConstCapSlotPtr node, ConstCapSlotPtr ancestor) {
    return is_descendant_of(node.cdt_link(), ancestor.cdt_node());
}
template <CapSlotLike A, CapSlotLike B>
inline bool is_descendant_of(const A* node, const B* ancestor) {
    return is_descendant_of(node ? node->cdt_link() : nullptr, ancestor ? ancestor->cdt_node() : nullptr);
}
template <CapSlotLike B>
inline bool is_descendant_of(ConstCapSlotPtr node, const B* ancestor) {
    return is_descendant_of(node.cdt_link(), ancestor ? ancestor->cdt_node() : nullptr);
}
template <CapSlotLike A>
inline bool is_descendant_of(const A* node, ConstCapSlotPtr ancestor) {
    return is_descendant_of(node ? node->cdt_link() : nullptr, ancestor.cdt_node());
}

inline CapSlot::~CapSlot() {
    if (!is_null()) {
        cdt_remove_and_reparent(&cdt_);
    }
}

template <ValidCapData DataType>
    requires (sizeof(DataType) == 32 && __is_standard_layout(DataType) && __is_trivially_copyable(DataType))
inline CapSlotOf<DataType>::~CapSlotOf() {
    if (!is_null()) {
        cdt_remove_and_reparent(&cdt_);
    }
}

template <ValidCapData DataType>
class TypedCap {
private:
    using RawDataType = std::remove_const_t<DataType>;
    using SlotPtr = std::conditional_t<std::is_const_v<DataType>, ConstCapSlotPtr, CapSlotPtr>;
    SlotPtr slot_{nullptr};

public:
    using ObjectRight = typename CapTraits<RawDataType>::ObjectRight;

    TypedCap() = default;
    explicit TypedCap(SlotPtr slot) : slot_(slot) {}

    // Converting constructor from non-const TypedCap
    template <typename OtherDataType>
        requires (std::is_same_v<std::remove_const_t<OtherDataType>, RawDataType> && std::is_const_v<DataType>)
    TypedCap(const TypedCap<OtherDataType>& other) : slot_(other.raw_slot()) {}

    // 非 const スロットビューからの構築
    static TypedCap from(CapSlotPtr slot) requires (!std::is_const_v<DataType>) {
        if (!slot || slot->is_null()) return TypedCap(nullptr);
        if constexpr (requires { CapTraits<RawDataType>::matches(slot->type()); }) {
            if (!CapTraits<RawDataType>::matches(slot->type())) {
                return TypedCap(nullptr);
            }
        }
        return TypedCap(slot);
    }

    template <CapSlotLike S>
        requires (!std::is_const_v<DataType> && !std::is_const_v<S>)
    static TypedCap from(S* slot) {
        return from(CapSlotPtr(slot));
    }

    // const スロットビューからの構築
    static TypedCap<const DataType> from(ConstCapSlotPtr slot) {
        if (!slot || slot->is_null()) return TypedCap<const DataType>(nullptr);
        if constexpr (requires { CapTraits<RawDataType>::matches(slot->type()); }) {
            if (!CapTraits<RawDataType>::matches(slot->type())) {
                return TypedCap<const DataType>(nullptr);
            }
        }
        return TypedCap<const DataType>(slot);
    }

    template <CapSlotLike S>
    static TypedCap<const DataType> from(const S* slot) {
        return from(ConstCapSlotPtr(slot));
    }

    bool is_valid() const { return static_cast<bool>(slot_); }
    explicit operator bool() const { return is_valid(); }

    DataType* operator->() const {
        return std::launder(reinterpret_cast<DataType*>(
            const_cast<std::uint8_t*>(slot_.raw_data_bytes())));
    }
    DataType& operator*() const {
        return *std::launder(reinterpret_cast<DataType*>(
            const_cast<std::uint8_t*>(slot_.raw_data_bytes())));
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

inline void link_cdt_parent(CdtParentPtr parent, CdtLink* child) {
    if (!parent || !child) return;
    if (parent.header->is_cdt_root()) {
        cdt_insert_child(reinterpret_cast<CdtRoot*>(parent.header), child);
    } else {
        cdt_insert_child(reinterpret_cast<CdtNode*>(parent.header), child);
    }
}

// Helper functions to initialize capability slots
#ifdef OZ_TESTING_KERNEL_CNODE
template <typename CNodeT>
    requires std::is_same_v<CNodeT, CNode>
inline void adopt_new_object_slot(CapSlot* slot, CdtParentPtr cdt_parent, CNodeT* cnode,
                                  CapRights rights = CapRights::ALL,
                                  std::uint64_t guard_val = 0, std::uint8_t guard_size = 0) {
    if (!slot || !slot->is_clean_null()) {
        kernel_panic("adopt_new_object_slot: target slot is not null");
    }
    if (!cnode || cnode->get_ref_count() != 1) {
        kernel_panic("adopt_new_object_slot: expected fresh object with ref_count == 1");
    }
    slot->emplace_data(CNodeData{
        .cnode = cnode,
        .guard_val = guard_val,
        .guard_size = guard_size,
        .reserved_pad = {0, 0, 0, 0, 0, 0, 0},
        .reserved = 0
    });
    slot->init_header(CapType::CNode, rights);
    if (cdt_parent) {
        link_cdt_parent(cdt_parent, slot->cdt_link());
    }
}
#else
void adopt_new_object_slot(CapSlot* slot, CdtParentPtr cdt_parent, TCB* tcb,
                           CapRights rights, std::uint64_t badge = 0);
void adopt_new_recv_endpoint_slot(CapSlot* slot, CdtParentPtr cdt_parent, Endpoint* ep,
                                  CapRights rights = CapRights::ALL);
void adopt_new_recv_notification_slot(CapSlot* slot, CdtParentPtr cdt_parent, Notification* notif,
                                      CapRights rights = CapRights::ALL);
void adopt_new_object_slot(CapSlot* slot, CdtParentPtr cdt_parent, SchedNode* sched_node,
                           CapRights rights, std::uint64_t badge = 0);
void adopt_new_object_slot(CapSlot* slot, CdtParentPtr cdt_parent, CNode* cnode,
                           CapRights rights = CapRights::ALL,
                           std::uint64_t guard_val = 0, std::uint8_t guard_size = 0);
void adopt_new_object_slot(CNodeSlot* slot, CdtParentPtr cdt_parent, CNode* cnode,
                           CapRights rights = CapRights::ALL,
                           std::uint64_t guard_val = 0, std::uint8_t guard_size = 0);
void adopt_new_object_slot(CapSlot* slot, CdtParentPtr cdt_parent, RamObject* ram,
                           CapRights rights = CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL));
void adopt_new_object_slot(CapSlot* slot, CdtParentPtr cdt_parent, PageTableObject* pt_obj,
                           std::uint8_t level,
                           CapRights rights = CapRights::for_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::PageTable::ALL));
void adopt_new_object_slot(CapSlot* slot, CdtParentPtr cdt_parent, IOPageTableObject* iopt_obj,
                           CapRights rights = CapRights::for_io_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::IOPageTable::ALL));

void mint_object_cap_slot(CapSlot* slot, CdtParentPtr cdt_parent, TCB* tcb,
                          CapRights rights, std::uint64_t badge = 0);
void mint_recv_endpoint_slot(CapSlot* slot, CdtParentPtr cdt_parent, Endpoint* ep,
                             CapRights rights = CapRights::ALL);
void mint_send_endpoint_slot(CapSlot* slot, CdtParentPtr cdt_parent, Endpoint* ep,
                             CapRights rights = CapRights::ALL,
                             std::uint64_t badge = 0, std::uint64_t mode = 0);
void mint_recv_notification_slot(CapSlot* slot, CdtParentPtr cdt_parent, Notification* notif,
                                 CapRights rights = CapRights::ALL);
void mint_send_notification_slot(CapSlot* slot, CdtParentPtr cdt_parent, Notification* notif,
                                 CapRights rights = CapRights::ALL,
                                 std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0);
void mint_object_cap_slot(CapSlot* slot, CdtParentPtr cdt_parent, SchedNode* sched_node,
                          CapRights rights, std::uint64_t badge = 0);
void mint_object_cap_slot(CapSlot* slot, CdtParentPtr cdt_parent, CNode* cnode,
                          CapRights rights = CapRights::ALL,
                          std::uint64_t guard_val = 0, std::uint8_t guard_size = 0);
void mint_object_cap_slot(CapSlot* slot, CdtParentPtr cdt_parent, RamObject* ram,
                          CapRights rights = CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL));
void mint_object_cap_slot(CapSlot* slot, CdtParentPtr cdt_parent, PageTableObject* pt_obj,
                          std::uint8_t level,
                          CapRights rights = CapRights::for_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::PageTable::ALL));
void mint_object_cap_slot(CapSlot* slot, CdtParentPtr cdt_parent, IOPageTableObject* iopt_obj,
                          CapRights rights = CapRights::for_io_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::IOPageTable::ALL));
#endif

#ifdef OZ_TESTING_KERNEL_CNODE
inline void init_frame_slot(CapSlot* slot, std::uintptr_t phys_base, std::uint32_t page_count,
                            CapRights rights = CapRights::ALL, std::uint32_t frame_flags = 0,
                            PciDeviceEntry* owner_device = nullptr) {
    if (!slot || !slot->is_clean_null()) {
        kernel_panic("init_frame_slot: target slot is not null");
    }
    slot->emplace_data(FrameData{
        .phys_base = phys_base,
        .page_count = page_count,
        .frame_flags = frame_flags,
        .owner_device = owner_device,
        .reserved = 0
    });
    slot->init_header(CapType::Frame, rights);
}
#else
void init_frame_slot(CapSlot* slot, std::uintptr_t phys_base, std::uint32_t page_count,
                     CapRights rights = CapRights::ALL, std::uint32_t frame_flags = 0,
                     PciDeviceEntry* owner_device = nullptr);
#endif

inline void init_ioport_slot(CapSlot* slot, std::uint16_t base_port, std::uint32_t port_count) {
    if (!slot || !slot->is_clean_null()) {
        kernel_panic("init_ioport_slot: target slot is not null");
    }
    slot->emplace_data(IOPortData{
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

void init_irq_handler_slot(CapSlot* slot, std::uint8_t vector, IRQHandler* handler);
void on_irq_handler_cap_created(CapSlotPtr slot);

inline void init_placeholder_slot(CapSlot* slot, Thread* owner_thread) {
    if (!slot || !slot->is_clean_null()) {
        kernel_panic("init_placeholder_slot: target slot is not null");
    }
    slot->emplace_data(PlaceholderData{
        .owner_thread = owner_thread,
        .reserved = {0, 0, 0}
    });
    slot->init_header(CapType::Placeholder, CapRights::NONE);
}

inline void init_device_control_slot(CapSlot* slot, CapRights rights = CapRights::ALL) {
    if (!slot || !slot->is_clean_null()) {
        kernel_panic("init_device_control_slot: target slot is not null");
    }
    slot->emplace_data(DeviceControlData{});
    slot->init_header(CapType::DeviceControl, rights);
}

void init_iommu_group_slot(CapSlot* slot, IommuGroupEntry* group,
                           CapRights rights = CapRights::for_iommu_group(SlotRights::ALL, CommRights::ALL, ObjectRights::IommuGroup::ALL));
void init_device_slot(CapSlot* slot, PciDeviceEntry* dev,
                      CapRights rights = CapRights::for_device(SlotRights::ALL, CommRights::ALL, ObjectRights::Device::ALL));

} // namespace oz
