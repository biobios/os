#pragma once

#include "core/cap/CapData.hpp"
#include "core/cap/Cdt.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
// ozlib's <bits/exception_helper.hpp> leaves msg unused under -fno-exceptions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <optional>
#pragma GCC diagnostic pop
#include <type_traits>
#include <utility>

namespace oz {

class DetachedCapSlot;

// 汎用 Capability スロット（64B, CdtNode コンポジション）
class alignas(64) CapSlot {
private:
    CdtNode cdt_{};                   // offset 0  (32B)
    alignas(8) std::byte data_[32]{}; // offset 32 (32B)

public:
    CapSlot() = default;
    CapSlot(const CapSlot&) = delete;
    CapSlot& operator=(const CapSlot&) = delete;
    CapSlot(CapSlot&& other) noexcept;
    CapSlot& operator=(CapSlot&& other) noexcept;
    ~CapSlot() { reset(); }

    const CdtNode& cdt() const { return cdt_; }

    // CapSlot-class lock (forbidden on internal bound CSlots and internal CDT nodes)
    ByteSpinlockRef<LockClass::CapSlot> slot_lock() noexcept {
        if (cdt_.is_internal_cdt_node() || is_bound_cap_type(type())) {
            kernel_panic("CapSlot::slot_lock: forbidden on internal or bound slot");
        }
        return ByteSpinlockRef<LockClass::CapSlot>(cdt_.link_.header_.raw_lock());
    }

    // CDT 変更操作の安全なラッパー（非 const CdtNode& は外部非公開）
    void splice_children_for_revoke_locked() noexcept {
        if (!is_null()) {
            detail::cdt_splice_children_to_revoke_root(cdt_.cdt_header());
        }
    }
    void revoke_children();
    bool is_descendant_of(const CapSlot& ancestor) const {
        return cdt_.is_descendant_of(ancestor.cdt_);
    }
    template <typename T>
        requires (sizeof(T) <= 8 && alignof(T) <= 8 && __is_standard_layout(T))
    [[nodiscard]] CdtLeaf<T> create_child_leaf(CapType node_type, std::uint16_t aux_val, T val) {
        return cdt_.create_child_leaf<T>(node_type, aux_val, std::move(val));
    }

    // 任意親（CdtParentPtr: CdtRoot* / CdtNode*）または自身を親とした子 CapSlot 生成
    template <ValidCapData DataType, typename... Args>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
    [[nodiscard]] static CapSlot create(
        CdtParentPtr parent, CapType explicit_type, CapRights rights, Args&&... args) {
        if (!CapTraits<DataType>::matches(explicit_type)) {
            kernel_panic("CapSlot::create: CapType does not match DataType");
        }
        CapSlot slot{};
        std::construct_at(reinterpret_cast<DataType*>(slot.data_), std::forward<Args>(args)...);
        slot.cdt_ = parent
            ? parent.create_child_node(explicit_type, rights)
            : CdtNode::create_rootless(explicit_type, rights);
        return slot;
    }

    template <ValidCapData DataType, typename... Args>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
    [[nodiscard]] static CapSlot create(
        CdtParentPtr parent, CapRights rights, Args&&... args) {
        return create<DataType>(
            parent, CapTraits<DataType>::expected_type, rights, std::forward<Args>(args)...);
    }

    template <ValidCapData DataType, typename... Args>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
    [[nodiscard]] CapSlot create_child(CapType explicit_type, CapRights rights, Args&&... args) {
        return create<DataType>(&cdt_, explicit_type, rights, std::forward<Args>(args)...);
    }

    template <ValidCapData DataType, typename... Args>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
    [[nodiscard]] CapSlot create_child(CapRights rights, Args&&... args) {
        return create_child<DataType>(
            CapTraits<DataType>::expected_type, rights, std::forward<Args>(args)...);
    }

    template <ValidCapData DataType, typename... Args>
        requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
    [[nodiscard]] CapSlotOf<DataType> create_child_of(CapRights rights, Args&&... args);

    // 1. 自己派生（requested_rights == CapRights::ALL の場合は自身の rights() を引き継ぐ）
    [[nodiscard]] std::optional<CapSlot> derive(
        CapRights requested_rights = CapRights::ALL,
        std::uint64_t badge = 0,
        std::uint64_t badge_hi = 0);

    // 2. レシーバ（CNode または同一カーネルオブジェクト Cap）経由の派生
    [[nodiscard]] std::optional<CapSlot> derive_via(
        const CapSlot& receiver,
        CapRights requested_rights,
        std::uint64_t badge = 0,
        std::uint64_t badge_hi = 0);

    // 3. 権限チェックなし内部派生（IPC 転送用）
    [[nodiscard]] std::optional<CapSlot> derive_unchecked();

    CapType type() const { return cdt_.type(); }
    CapRights rights() const { return cdt_.link_.rights(); }
    bool is_null() const { return type() == CapType::Null; }
    bool is_valid() const { return !is_null(); }
    bool is_clean_null() const {
        return is_null() && cdt_.is_metadata_zero() &&
               !cdt_.is_linked() && cdt_.first_child() == nullptr && cdt_.next_sibling() == nullptr;
    }

    bool has_rights(CapRights r) const { return r.is_subset_of(rights()); }
    bool has_slot_right(SlotRights r) const { return is_valid() && rights().has(r); }
    bool has_comm_right(CommRights r) const { return is_valid() && rights().has(r); }

    template <ValidCapData DataType>
    DataType* as() {
        using RawDataType = std::remove_const_t<DataType>;
        if (is_null() || !CapTraits<RawDataType>::matches(type())) return nullptr;
        return std::launder(reinterpret_cast<DataType*>(data_));
    }

    template <ValidCapData DataType>
    const DataType* as() const {
        using RawDataType = std::remove_const_t<DataType>;
        if (is_null() || !CapTraits<RawDataType>::matches(type())) return nullptr;
        return std::launder(reinterpret_cast<const DataType*>(data_));
    }

    void reset();

    // Unlink under caller's Rank 6 cdt_lock and move raw 32B payload into `out`,
    // leaving this slot clean-null so ~DataT() / ~RefPtr() runs AFTER all locks unlock.
    void detach_into(DetachedCapSlot& out) noexcept;

    static constexpr bool verify_layout() {
        return __builtin_offsetof(CapSlot, cdt_) == 0 &&
               __builtin_offsetof(CapSlot, data_) == 32;
    }
};
static_assert(sizeof(CapSlot) == 64 && alignof(CapSlot) == 64 && __is_standard_layout(CapSlot),
              "CapSlot must be 64 bytes, 64B aligned, and standard-layout");
static_assert(CapSlot::verify_layout(),
              "CapSlot must place cdt_ at offset 0 and data_ at offset 32");

// 特定型 Capability スロット（64B, CapSlot コンポジション）
template <typename DataType>
class alignas(64) CapSlotOf {
    static_assert(ValidCapData<DataType> && sizeof(DataType) == 32 && __is_standard_layout(DataType),
                  "CapSlotOf<DataType> requires 32-byte standard-layout ValidCapData");

private:
    CapSlot slot_{}; // offset 0 (64B), standard-layout かつ CdtNode と pointer-interconvertible

public:
    using ValueType = DataType;

    CapSlotOf() = default;
    explicit CapSlotOf(CapSlot&& slot) noexcept : slot_(std::move(slot)) {
        if (slot_.is_valid() && !CapTraits<DataType>::matches(slot_.type())) {
            kernel_panic("CapSlotOf: CapType does not match DataType");
        }
    }
    CapSlotOf(const CapSlotOf&) = delete;
    CapSlotOf& operator=(const CapSlotOf&) = delete;
    CapSlotOf(CapSlotOf&&) noexcept = default;
    CapSlotOf& operator=(CapSlotOf&&) noexcept = default;
    ~CapSlotOf() = default;

    template <typename... Args>
    [[nodiscard]] static CapSlotOf create(CdtParentPtr parent, CapRights rights, Args&&... args) {
        return CapSlotOf(CapSlot::create<DataType>(parent, rights, std::forward<Args>(args)...));
    }

    CapSlot& slot() { return slot_; }
    const CapSlot& slot() const { return slot_; }
    operator CapSlot() && noexcept { return std::move(slot_); } // 暗黙変換

    const CdtNode& cdt() const { return slot_.cdt(); }
    void revoke_children() { slot_.revoke_children(); }

    bool is_null() const { return slot_.is_null(); }
    bool is_valid() const { return slot_.is_valid(); }
    bool is_clean_null() const { return slot_.is_clean_null(); }
    CapType type() const { return slot_.type(); }
    CapRights rights() const { return slot_.rights(); }
    void reset() { slot_.reset(); }
    void detach_into(DetachedCapSlot& out) noexcept { slot_.detach_into(out); }

    DataType* get() { return slot_.as<DataType>(); }
    const DataType* get() const { return slot_.as<DataType>(); }

    static constexpr bool verify_layout() {
        return __builtin_offsetof(CapSlotOf, slot_) == 0;
    }
};

template <ValidCapData DataType, typename... Args>
    requires (sizeof(DataType) == 32 && __is_standard_layout(DataType))
[[nodiscard]] inline CapSlotOf<DataType> CapSlot::create_child_of(CapRights rights, Args&&... args) {
    return CapSlotOf<DataType>(create_child<DataType>(rights, std::forward<Args>(args)...));
}

using CNodeSlot          = CapSlotOf<CNodeData>;
using SendNotifSlot      = CapSlotOf<SendNotificationData>;
using BoundVSpaceSlot    = CapSlotOf<BoundVSpaceData>;
using BoundFaultEpSlot   = CapSlotOf<BoundFaultEpData>;
using BoundIoasSlot      = CapSlotOf<BoundIoasData>;
using BoundDeviceIrqSlot    = CapSlotOf<BoundDeviceIrqData>;
using BoundCpuBaseSchedSlot = CapSlotOf<BoundCpuBaseSchedData>;
using BoundLegacyIrqSlot    = CapSlotOf<BoundLegacyIrqData>;

static_assert(sizeof(CNodeSlot) == 64 && alignof(CNodeSlot) == 64 && __is_standard_layout(CNodeSlot) && CNodeSlot::verify_layout());
static_assert(sizeof(SendNotifSlot) == 64 && alignof(SendNotifSlot) == 64 && __is_standard_layout(SendNotifSlot) && SendNotifSlot::verify_layout());
static_assert(sizeof(BoundVSpaceSlot) == 64 && alignof(BoundVSpaceSlot) == 64 && __is_standard_layout(BoundVSpaceSlot) && BoundVSpaceSlot::verify_layout());
static_assert(sizeof(BoundFaultEpSlot) == 64 && alignof(BoundFaultEpSlot) == 64 && __is_standard_layout(BoundFaultEpSlot) && BoundFaultEpSlot::verify_layout());
static_assert(sizeof(BoundIoasSlot) == 64 && alignof(BoundIoasSlot) == 64 && __is_standard_layout(BoundIoasSlot) && BoundIoasSlot::verify_layout());
static_assert(sizeof(BoundDeviceIrqSlot) == 64 && alignof(BoundDeviceIrqSlot) == 64 && __is_standard_layout(BoundDeviceIrqSlot) && BoundDeviceIrqSlot::verify_layout());
static_assert(sizeof(BoundCpuBaseSchedSlot) == 64 && alignof(BoundCpuBaseSchedSlot) == 64 && __is_standard_layout(BoundCpuBaseSchedSlot) && BoundCpuBaseSchedSlot::verify_layout());
static_assert(sizeof(BoundLegacyIrqSlot) == 64 && alignof(BoundLegacyIrqSlot) == 64 && __is_standard_layout(BoundLegacyIrqSlot) && BoundLegacyIrqSlot::verify_layout());

using BoundOwnSchedSlot    = CapSlotOf<BoundOwnSchedData>;
using BoundCalleeSchedSlot = CapSlotOf<BoundCalleeSchedData>;
using BoundCallerSchedSlot = CapSlotOf<BoundCallerSchedData>;
using BoundSchedTcbSlot    = CapSlotOf<BoundSchedTcbData>;
using BoundIrqSchedSlot    = CapSlotOf<BoundIrqSchedData>;
using BoundSendWaiterSlot  = CapSlotOf<BoundSendWaiterData>;
using BoundRecvWaiterSlot  = CapSlotOf<BoundRecvWaiterData>;
using BoundNotifWaiterSlot = CapSlotOf<BoundNotifWaiterData>;
static_assert(sizeof(BoundOwnSchedSlot) == 64 && alignof(BoundOwnSchedSlot) == 64 && __is_standard_layout(BoundOwnSchedSlot) && BoundOwnSchedSlot::verify_layout());
static_assert(sizeof(BoundCalleeSchedSlot) == 64 && alignof(BoundCalleeSchedSlot) == 64 && __is_standard_layout(BoundCalleeSchedSlot) && BoundCalleeSchedSlot::verify_layout());
static_assert(sizeof(BoundCallerSchedSlot) == 64 && alignof(BoundCallerSchedSlot) == 64 && __is_standard_layout(BoundCallerSchedSlot) && BoundCallerSchedSlot::verify_layout());
static_assert(sizeof(BoundSchedTcbSlot) == 64 && alignof(BoundSchedTcbSlot) == 64 && __is_standard_layout(BoundSchedTcbSlot) && BoundSchedTcbSlot::verify_layout());
static_assert(sizeof(BoundIrqSchedSlot) == 64 && alignof(BoundIrqSchedSlot) == 64 && __is_standard_layout(BoundIrqSchedSlot) && BoundIrqSchedSlot::verify_layout());
static_assert(sizeof(BoundSendWaiterSlot) == 64 && alignof(BoundSendWaiterSlot) == 64 && __is_standard_layout(BoundSendWaiterSlot) && BoundSendWaiterSlot::verify_layout());
static_assert(sizeof(BoundRecvWaiterSlot) == 64 && alignof(BoundRecvWaiterSlot) == 64 && __is_standard_layout(BoundRecvWaiterSlot) && BoundRecvWaiterSlot::verify_layout());
static_assert(sizeof(BoundNotifWaiterSlot) == 64 && alignof(BoundNotifWaiterSlot) == 64 && __is_standard_layout(BoundNotifWaiterSlot) && BoundNotifWaiterSlot::verify_layout());

// 型一致検証済みの非所有スロット参照
template <typename DataType>
class CapSlotRefOf {
    static_assert(ValidCapData<DataType>, "CapSlotRefOf<DataType> requires ValidCapData");

private:
    using RawDataType = std::remove_const_t<DataType>;
    using SlotPtr     = std::conditional_t<std::is_const_v<DataType>, const CapSlot*, CapSlot*>;

    SlotPtr   slot_; // 非 null 不変条件
    DataType* data_; // 非 null 不変条件

    CapSlotRefOf(SlotPtr slot, DataType* data) : slot_(slot), data_(data) {}

public:
    using ObjectRight = typename CapTraits<RawDataType>::ObjectRight;

    static std::optional<CapSlotRefOf> try_from(
        std::conditional_t<std::is_const_v<DataType>, const CapSlot&, CapSlot&> slot) {
        DataType* d = slot.template as<RawDataType>();
        if (!d) return std::nullopt;
        return CapSlotRefOf(&slot, d);
    }

    static std::optional<CapSlotRefOf> try_from(SlotPtr slot) {
        return slot ? try_from(*slot) : std::nullopt;
    }

    // non-const → const への暗黙変換
    template <typename Other>
        requires (std::is_same_v<std::remove_const_t<Other>, RawDataType> &&
                  std::is_const_v<DataType> && !std::is_const_v<Other>)
    CapSlotRefOf(const CapSlotRefOf<Other>& other)
        : slot_(&other.slot()), data_(&other.data()) {}

    auto& slot() const { return *slot_; }
    DataType& data() const { return *data_; }
    DataType* operator->() const { return data_; }
    DataType& operator*() const { return *data_; }

    CapRights rights() const { return slot_->rights(); }
    bool has_rights(CapRights r) const { return slot_->has_rights(r); }
    bool has_slot_right(SlotRights r) const { return slot_->has_slot_right(r); }
    bool has_comm_right(CommRights r) const { return slot_->has_comm_right(r); }

    template <typename R = ObjectRight>
        requires (!std::is_void_v<R> && std::is_same_v<R, ObjectRight>)
    bool has_right(R r) const {
        return slot_->is_valid() && slot_->rights().has_object(r);
    }
};

// 非 CDT ピン留めハンドル（Tx 0 の RefPtr・権限・メタデータ値コピー、40B）
class alignas(8) PinnedCap {
private:
    CapType                type_{CapType::Null};      // offset 0 (1B)
    CapRights              rights_{CapRights::NONE};  // offset 4 (4B)
    alignas(8) std::byte   data_[32]{};               // offset 8 (32B)

public:
    PinnedCap() = default;
    PinnedCap(const PinnedCap&) = delete;
    PinnedCap& operator=(const PinnedCap&) = delete;
    PinnedCap(PinnedCap&& other) noexcept;
    PinnedCap& operator=(PinnedCap&& other) noexcept;
    ~PinnedCap() { reset(); }

    [[nodiscard]] static std::optional<PinnedCap> try_from(const CapSlot& slot) noexcept;
    [[nodiscard]] static std::optional<PinnedCap> try_from(const CapSlot* slot) noexcept {
        return slot ? try_from(*slot) : std::nullopt;
    }

    CapType type() const noexcept { return type_; }
    CapRights rights() const noexcept { return rights_; }
    bool is_null() const noexcept { return type_ == CapType::Null; }
    bool is_valid() const noexcept { return !is_null(); }

    bool has_rights(CapRights r) const noexcept { return r.is_subset_of(rights_); }
    bool has_slot_right(SlotRights r) const noexcept { return is_valid() && rights_.has(r); }
    bool has_comm_right(CommRights r) const noexcept { return is_valid() && rights_.has(r); }

    template <ValidCapData DataType>
    DataType* as() noexcept {
        using RawDataType = std::remove_const_t<DataType>;
        if (is_null() || !CapTraits<RawDataType>::matches(type_)) return nullptr;
        return std::launder(reinterpret_cast<DataType*>(data_));
    }

    template <ValidCapData DataType>
    const DataType* as() const noexcept {
        using RawDataType = std::remove_const_t<DataType>;
        if (is_null() || !CapTraits<RawDataType>::matches(type_)) return nullptr;
        return std::launder(reinterpret_cast<const DataType*>(data_));
    }

    void reset() noexcept;
};
static_assert(sizeof(PinnedCap) == 40 && alignof(PinnedCap) == 8 && __is_standard_layout(PinnedCap),
              "PinnedCap must be 40 bytes, 8B aligned, and standard-layout");

// 型一致検証済みの非 CDT ピン留め参照
template <typename DataType>
class PinnedCapRefOf {
    static_assert(ValidCapData<DataType>, "PinnedCapRefOf<DataType> requires ValidCapData");

private:
    using RawDataType = std::remove_const_t<DataType>;

    const PinnedCap*    pin_;  // 非 null 不変条件
    const RawDataType*  data_; // 非 null 不変条件

    PinnedCapRefOf(const PinnedCap* pin, const RawDataType* data) noexcept
        : pin_(pin), data_(data) {}

public:
    using ObjectRight = typename CapTraits<RawDataType>::ObjectRight;

    static std::optional<PinnedCapRefOf> try_from(const PinnedCap& pin) noexcept {
        const RawDataType* d = pin.template as<RawDataType>();
        if (!d) return std::nullopt;
        return PinnedCapRefOf(&pin, d);
    }

    static std::optional<PinnedCapRefOf> try_from(const PinnedCap* pin) noexcept {
        return pin ? try_from(*pin) : std::nullopt;
    }

    const PinnedCap& pinned() const noexcept { return *pin_; }
    const RawDataType& data() const noexcept { return *data_; }
    const RawDataType* operator->() const noexcept { return data_; }
    const RawDataType& operator*() const noexcept { return *data_; }

    CapRights rights() const noexcept { return pin_->rights(); }
    bool has_rights(CapRights r) const noexcept { return pin_->has_rights(r); }
    bool has_slot_right(SlotRights r) const noexcept { return pin_->has_slot_right(r); }
    bool has_comm_right(CommRights r) const noexcept { return pin_->has_comm_right(r); }

    template <typename R = ObjectRight>
        requires (!std::is_void_v<R> && std::is_same_v<R, ObjectRight>)
    bool has_right(R r) const noexcept {
        return pin_->is_valid() && pin_->rights().has_object(r);
    }
};

// Non-CDT stack holder for deferring CapSlot payload destruction (hooks, ~RefPtr,
// destruction drain) until after all kernel locks are released.
class alignas(8) DetachedCapSlot {
private:
    CapType              type_{CapType::Null};
    alignas(8) std::byte data_[32]{};

    friend class CapSlot;

public:
    DetachedCapSlot() noexcept = default;
    DetachedCapSlot(const DetachedCapSlot&) = delete;
    DetachedCapSlot& operator=(const DetachedCapSlot&) = delete;
    DetachedCapSlot(DetachedCapSlot&& other) noexcept;
    DetachedCapSlot& operator=(DetachedCapSlot&& other) noexcept;
    ~DetachedCapSlot() { reset(); }

    CapType type() const noexcept { return type_; }
    bool is_null() const noexcept { return type_ == CapType::Null; }
    bool is_valid() const noexcept { return type_ != CapType::Null; }

    void reset() noexcept;
};
static_assert(sizeof(DetachedCapSlot) == 40 && alignof(DetachedCapSlot) == 8 && __is_standard_layout(DetachedCapSlot),
              "DetachedCapSlot must be 40 bytes, 8B aligned, and standard-layout");

inline ByteSpinlockRef<LockClass::CapSlot> maybe_slot_lock(CapSlot* slot) noexcept {
    return slot ? slot->slot_lock() : ByteSpinlockRef<LockClass::CapSlot>{};
}

CdtRoot* ioport_cdt_root_ptr() noexcept;
CdtRoot* boot_frame_cdt_root_ptr() noexcept;
CdtRoot* cpu_irq_cdt_root_ptr() noexcept;
CdtRoot* cdt_root_for_slot(const CapSlot& slot) noexcept;
ByteSpinlockRef<LockClass::CdtRoot> cdt_lock_for_slot(const CapSlot& slot) noexcept;

} // namespace oz
