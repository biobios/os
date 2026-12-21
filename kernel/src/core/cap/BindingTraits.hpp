#pragma once

#include "core/cap/Capability.hpp"
#include <type_traits>

namespace oz {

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

template <ValidCapData DataType>
    requires (sizeof(DataType) == 32 && __is_standard_layout(DataType) && __is_trivially_copyable(DataType))
template <BindingSlotKind K>
    requires (requires { BindingTraits<K>::has_release_hook; } &&
              BindingTraits<K>::has_release_hook &&
              std::is_same_v<DataType, typename BindingTraits<K>::CapData>)
inline typename BindingTraits<K>::Owner* CapSlotOf<DataType>::binding_owner_as() const {
    static_assert(K != BindingSlotKind::None);
    if (binding_kind() != K || is_null()) {
        return nullptr;
    }
    return static_cast<typename BindingTraits<K>::Owner*>(data_.binding_owner);
}

} // namespace oz
