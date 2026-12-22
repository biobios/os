#pragma once

#include "core/cap/CapData.hpp"
#include "core/cap/Cdt.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace oz {

inline void link_cdt_parent(CdtParentPtr parent, CdtLink* child) {
    if (!parent || !child) return;
    if (parent.header->is_cdt_root()) {
        cdt_insert_child(reinterpret_cast<CdtRoot*>(parent.header), child);
    } else {
        cdt_insert_child(reinterpret_cast<CdtNode*>(parent.header), child);
    }
}

class CapSlot;

template <ValidCapData DataType>
    requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
class CapSlotOf;

template <typename T>
struct is_cap_slot_of : std::false_type {};

template <ValidCapData DataType>
    requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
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
    ~CapSlot() { reset(); }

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

    template <ValidCapData DataType, typename... Args>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
    DataType* emplace_data(CapType explicit_type, CdtParentPtr parent, CapRights rights, Args&&... args) {
        if (!is_clean_null()) {
            kernel_panic("CapSlot::emplace_data: target slot is not clean null");
        }
        if (!CapTraits<DataType>::matches(explicit_type)) {
            kernel_panic("CapSlot::emplace_data: CapType does not match DataType");
        }
        auto* obj = std::construct_at(reinterpret_cast<DataType*>(data_), std::forward<Args>(args)...);
        init_header(explicit_type, rights);
        if (parent) {
            link_cdt_parent(parent, cdt_link());
        }
        return obj;
    }

    template <ValidCapData DataType, typename... Args>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
    DataType* emplace_data(CdtParentPtr parent, CapRights rights, Args&&... args) {
        return emplace_data<DataType>(
            CapTraits<DataType>::expected_type, parent, rights, std::forward<Args>(args)...);
    }

    void reset() {
        if (!is_null()) {
            cdt_remove_and_reparent(&cdt_);
        }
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

// 特定型 Capability スロット（64B, CdtNode コンポジション, 手動寿命管理）
template <ValidCapData DataType>
    requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
class alignas(64) CapSlotOf {
private:
    CdtNode cdt_{};                      // offset 0  (32B)
    alignas(8) std::uint8_t data_[32]{}; // offset 32 (32B)

public:
    using ValueType = DataType;

    CapSlotOf() = default;
    CapSlotOf(const CapSlotOf&) = delete;
    CapSlotOf& operator=(const CapSlotOf&) = delete;
    CapSlotOf(CapSlotOf&&) = delete;
    CapSlotOf& operator=(CapSlotOf&&) = delete;
    ~CapSlotOf() { reset(); }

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

    DataType* get() {
        return is_valid() ? std::launder(reinterpret_cast<DataType*>(data_)) : nullptr;
    }
    const DataType* get() const {
        return is_valid() ? std::launder(reinterpret_cast<const DataType*>(data_)) : nullptr;
    }

    void init_header(CapType t, CapRights r) {
        set_flags(static_cast<std::uint8_t>(t)
                  | (static_cast<std::uint64_t>(r.raw()) << 32));
    }

    template <typename... Args>
    DataType* emplace_data(CdtParentPtr parent, CapRights rights, Args&&... args) {
        if (!is_clean_null()) {
            kernel_panic("CapSlotOf::emplace_data: target slot is not clean null");
        }
        auto* obj = std::construct_at(reinterpret_cast<DataType*>(data_), std::forward<Args>(args)...);
        init_header(CapTraits<DataType>::expected_type, rights);
        if (parent) {
            link_cdt_parent(parent, cdt_link());
        }
        return obj;
    }

    void reset() {
        if (!is_null()) {
            cdt_remove_and_reparent(&cdt_);
        }
    }

    static constexpr bool verify_layout() {
        return __builtin_offsetof(CapSlotOf, cdt_) == 0 &&
               __builtin_offsetof(CapSlotOf, data_) == 32;
    }
};

using CNodeSlot          = CapSlotOf<CNodeData>;
using SendNotifSlot      = CapSlotOf<SendNotificationData>;
using BoundVSpaceSlot    = CapSlotOf<BoundVSpaceData>;
using BoundFaultEpSlot   = CapSlotOf<BoundFaultEpData>;
using BoundIoasSlot      = CapSlotOf<BoundIoasData>;
using BoundDeviceIrqSlot = CapSlotOf<BoundDeviceIrqData>;

static_assert(sizeof(CNodeSlot) == 64 && alignof(CNodeSlot) == 64 && __is_standard_layout(CNodeSlot) && CNodeSlot::verify_layout());
static_assert(sizeof(SendNotifSlot) == 64 && alignof(SendNotifSlot) == 64 && __is_standard_layout(SendNotifSlot) && SendNotifSlot::verify_layout());
static_assert(sizeof(BoundVSpaceSlot) == 64 && alignof(BoundVSpaceSlot) == 64 && __is_standard_layout(BoundVSpaceSlot) && BoundVSpaceSlot::verify_layout());
static_assert(sizeof(BoundFaultEpSlot) == 64 && alignof(BoundFaultEpSlot) == 64 && __is_standard_layout(BoundFaultEpSlot) && BoundFaultEpSlot::verify_layout());
static_assert(sizeof(BoundIoasSlot) == 64 && alignof(BoundIoasSlot) == 64 && __is_standard_layout(BoundIoasSlot) && BoundIoasSlot::verify_layout());
static_assert(sizeof(BoundDeviceIrqSlot) == 64 && alignof(BoundDeviceIrqSlot) == 64 && __is_standard_layout(BoundDeviceIrqSlot) && BoundDeviceIrqSlot::verify_layout());

#ifndef OZ_TESTING_KERNEL_CNODE
using BoundOwnSchedSlot    = CapSlotOf<BoundOwnSchedData>;
using BoundCalleeSchedSlot = CapSlotOf<BoundCalleeSchedData>;
using BoundIrqSchedSlot    = CapSlotOf<BoundIrqSchedData>;
static_assert(sizeof(BoundOwnSchedSlot) == 64 && alignof(BoundOwnSchedSlot) == 64 && __is_standard_layout(BoundOwnSchedSlot) && BoundOwnSchedSlot::verify_layout());
static_assert(sizeof(BoundCalleeSchedSlot) == 64 && alignof(BoundCalleeSchedSlot) == 64 && __is_standard_layout(BoundCalleeSchedSlot) && BoundCalleeSchedSlot::verify_layout());
static_assert(sizeof(BoundIrqSchedSlot) == 64 && alignof(BoundIrqSchedSlot) == 64 && __is_standard_layout(BoundIrqSchedSlot) && BoundIrqSchedSlot::verify_layout());
#endif

// CapSlot / CapSlotOf<T> の共通非所有ポインタビュー（CdtNode* 経由で strict aliasing UB を回避）
class CapSlotPtr {
private:
    CdtNode* node_{nullptr};

public:
    constexpr CapSlotPtr() = default;
    constexpr CapSlotPtr(std::nullptr_t) : node_(nullptr) {}
    CapSlotPtr(CapSlot* slot) : node_(slot ? slot->cdt_node() : nullptr) {}
    template <ValidCapData DataType>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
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

    template <ValidCapData DataType, typename... Args>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
    DataType* emplace_data(CapType explicit_type, CdtParentPtr parent, CapRights rights, Args&&... args) const {
        if (!node_ || !is_clean_null()) {
            kernel_panic("CapSlotPtr::emplace_data: target slot is not clean null");
        }
        if (!CapTraits<DataType>::matches(explicit_type)) {
            kernel_panic("CapSlotPtr::emplace_data: CapType does not match DataType");
        }
        auto* obj = std::construct_at(reinterpret_cast<DataType*>(raw_data_bytes()), std::forward<Args>(args)...);
        init_header(explicit_type, rights);
        if (parent) {
            link_cdt_parent(parent, cdt_link());
        }
        return obj;
    }

    template <ValidCapData DataType, typename... Args>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
    DataType* emplace_data(CdtParentPtr parent, CapRights rights, Args&&... args) const {
        return emplace_data<DataType>(
            CapTraits<DataType>::expected_type, parent, rights, std::forward<Args>(args)...);
    }

    void reset() const {
        if (node_ && !is_null()) {
            cdt_remove_and_reparent(node_);
        }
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
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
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

} // namespace oz
