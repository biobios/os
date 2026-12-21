#pragma once

#include "core/cap/CapData.hpp"
#include "core/cap/Cdt.hpp"
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>

namespace oz {

// 空の完全型プライマリテンプレート（`struct Capability` より前に宣言）
// BindingSlotKind::None 等はメンバ未定義のため呼び出しはコンパイルエラーになりつつ、
// `requires` ベースの負のコンパイル時テストでも SFINAE フレンドリに評価できる
template <BindingSlotKind K>
struct BindingTraits {};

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
