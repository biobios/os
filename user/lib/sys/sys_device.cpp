#include "syscall.hpp"
#include "detail/invoke_helpers.hpp"
#include "handle/device_handle.hpp"

namespace oz {

extern "C" {

int sys_irq_configure_budget(std::uint32_t irq_handler_cap, std::uint64_t budget_us, std::uint64_t per_irq_limit_us) {
    return static_cast<int>(IRQHandler::borrow(detail::root_slot_cptr(irq_handler_cap))
                                .configure_budget(budget_us, per_irq_limit_us));
}

int sys_irq_trigger(std::uint32_t irq_handler_cap) {
    return static_cast<int>(IRQHandler::borrow(detail::root_slot_cptr(irq_handler_cap)).trigger());
}

int sys_irq_get(std::uint32_t irq_cnode_cap, std::uint8_t vector, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, 12);
    std::uint64_t src_cptr = compose_cptr(detail::root_slot_cptr(irq_cnode_cap), vector, 8);
    if (dest_cptr == CPTR_NULL || src_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Copy), dest_cptr, src_cptr, CapRights::ALL.raw()));
}

int sys_irq_set_notification(std::uint32_t irq_handler_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    return static_cast<int>(IRQHandler::borrow(detail::root_slot_cptr(irq_handler_cap))
                                .set_notification(detail::optional_slot_cptr(notif_cap), mask_lo, mask_hi));
}

int sys_irq_set_budget_notif(std::uint32_t irq_handler_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    return static_cast<int>(IRQHandler::borrow(detail::root_slot_cptr(irq_handler_cap))
                                .set_budget_notif(detail::optional_slot_cptr(notif_cap), mask_lo, mask_hi));
}

int sys_irq_bind_sched_node(std::uint32_t irq_handler_cap, std::uint32_t sched_cap) {
    return static_cast<int>(IRQHandler::borrow(detail::root_slot_cptr(irq_handler_cap))
                                .bind_sched_node(detail::optional_slot_cptr(sched_cap)));
}

int sys_irq_ack(std::uint32_t irq_handler_cap) {
    return static_cast<int>(IRQHandler::borrow(detail::root_slot_cptr(irq_handler_cap)).ack());
}

int sys_ioport_create(std::uint32_t parent_ioport_cap, std::uint16_t base_port, std::uint32_t port_count, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(IOPortHandle::borrow(detail::root_slot_cptr(parent_ioport_cap))
                                .create(base_port, port_count, dest_cptr));
}

std::uint64_t sys_ioport_read(std::uint32_t ioport_cap, std::uint16_t port, std::uint32_t width) {
    auto res = detail::invoke_call(detail::root_slot_cptr(ioport_cap), static_cast<std::uint64_t>(IOPortOp::In), port, width);
    return (res.code == 0 && res.rsi == 0) ? res.rdx : 0;
}

int sys_ioport_write(std::uint32_t ioport_cap, std::uint16_t port, std::uint64_t value, std::uint32_t width) {
    return static_cast<int>(IOPortHandle::borrow(detail::root_slot_cptr(ioport_cap)).out(port, width, value));
}

int sys_device_control_get_group_count(std::uint32_t dev_ctrl_cap, std::uint32_t* out_count,
                                       std::uint8_t* out_pt_levels, bool* out_iommu_enabled) {
    auto res = detail::invoke_call(detail::root_slot_cptr(dev_ctrl_cap),
                                   static_cast<std::uint64_t>(DeviceControlOp::GetGroupCount));
    std::int64_t st = detail::unpack_status(res);
    if (st != 0) return static_cast<int>(st);
    if (out_count) *out_count = static_cast<std::uint32_t>(res.rdx);
    if (out_pt_levels) *out_pt_levels = static_cast<std::uint8_t>(res.r10);
    if (out_iommu_enabled) *out_iommu_enabled = (res.r8 != 0);
    return 0;
}

int sys_device_control_get_group_device_count(std::uint32_t dev_ctrl_cap, std::uint32_t group_id, std::uint32_t* out_count) {
    auto res = detail::invoke_call(detail::root_slot_cptr(dev_ctrl_cap),
                                   static_cast<std::uint64_t>(DeviceControlOp::GetGroupDeviceCount),
                                   group_id);
    std::int64_t st = detail::unpack_status(res);
    if (st != 0) return static_cast<int>(st);
    if (out_count) *out_count = static_cast<std::uint32_t>(res.rdx);
    return 0;
}

int sys_device_control_get_group_device_info(std::uint32_t dev_ctrl_cap, std::uint32_t group_id, std::uint32_t index,
                                             std::uint32_t* out_segment_bdf, std::uint32_t* out_vendor_device_id,
                                             std::uint32_t* out_class_code) {
    auto res = detail::invoke_call(detail::root_slot_cptr(dev_ctrl_cap),
                                   static_cast<std::uint64_t>(DeviceControlOp::GetGroupDeviceInfo),
                                   group_id,
                                   index);
    std::int64_t st = detail::unpack_status(res);
    if (st != 0) return static_cast<int>(st);
    if (out_segment_bdf) *out_segment_bdf = static_cast<std::uint32_t>(res.rdx);
    if (out_vendor_device_id) *out_vendor_device_id = static_cast<std::uint32_t>(res.r10);
    if (out_class_code) *out_class_code = static_cast<std::uint32_t>(res.r8);
    return 0;
}

int sys_device_control_create_group(std::uint32_t dev_ctrl_cap, std::uint32_t group_id,
                                    std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(DeviceControlHandle::borrow(detail::root_slot_cptr(dev_ctrl_cap))
                                .create_group(group_id, dest_cptr));
}

int sys_iommu_group_bind_ioas(std::uint32_t group_cap, std::uint32_t root_iopt_cap) {
    if (root_iopt_cap == INVALID_CAP_ID) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(IommuGroupHandle::borrow(detail::root_slot_cptr(group_cap))
                                .bind_ioas(detail::root_slot_cptr(root_iopt_cap)));
}

int sys_iommu_group_unbind_ioas(std::uint32_t group_cap) {
    return static_cast<int>(IommuGroupHandle::borrow(detail::root_slot_cptr(group_cap)).unbind_ioas());
}

int sys_iommu_group_create_device(std::uint32_t group_cap, std::uint32_t segment_bdf,
                                  std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(IommuGroupHandle::borrow(detail::root_slot_cptr(group_cap))
                                .create_device(segment_bdf, dest_cptr));
}

int sys_iommu_group_set_fault_notification(std::uint32_t group_cap, std::uint32_t notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    return static_cast<int>(IommuGroupHandle::borrow(detail::root_slot_cptr(group_cap))
                                .set_fault_notification(detail::optional_slot_cptr(notif_cap), mask_lo, mask_hi));
}

int sys_iommu_group_get_last_fault(std::uint32_t group_cap, std::uint64_t* out_addr, std::uint64_t* out_info) {
    auto res = detail::invoke_call(detail::root_slot_cptr(group_cap),
                                   static_cast<std::uint64_t>(IommuGroupOp::GetLastFault));
    std::int64_t st = detail::unpack_status(res);
    if (st != 0) return static_cast<int>(st);
    if (out_addr) *out_addr = res.rdx;
    if (out_info) *out_info = res.r10;
    return 0;
}

int sys_device_set_bus_master(std::uint32_t device_cap, bool enable) {
    return static_cast<int>(DeviceHandle::borrow(detail::root_slot_cptr(device_cap)).set_bus_master(enable));
}

int sys_device_derive_bar_frame(std::uint32_t device_cap, std::uint32_t bar_idx,
                                std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(DeviceHandle::borrow(detail::root_slot_cptr(device_cap))
                                .derive_bar_frame(bar_idx, dest_cptr));
}

int sys_device_read_config(std::uint32_t device_cap, std::uint16_t offset, std::uint8_t width, std::uint32_t* out_val) {
    auto res = detail::invoke_call(detail::root_slot_cptr(device_cap),
                                   static_cast<std::uint64_t>(DeviceOp::ReadConfig),
                                   offset,
                                   width);
    std::int64_t st = detail::unpack_status(res);
    if (st != 0) return static_cast<int>(st);
    if (out_val) *out_val = static_cast<std::uint32_t>(res.rdx);
    return 0;
}

int sys_device_write_config(std::uint32_t device_cap, std::uint16_t offset, std::uint8_t width, std::uint32_t val) {
    return static_cast<int>(sys_invoke(detail::root_slot_cptr(device_cap), static_cast<std::uint64_t>(DeviceOp::WriteConfig), offset, width, val));
}

int sys_device_reset(std::uint32_t device_cap, std::uint64_t phase) {
    return static_cast<int>(sys_invoke(detail::root_slot_cptr(device_cap), static_cast<std::uint64_t>(DeviceOp::Reset), phase));
}

int sys_device_configure_msi(std::uint32_t device_cap, std::uint32_t msi_index, std::uint32_t irq_handler_cap) {
    return static_cast<int>(DeviceHandle::borrow(detail::root_slot_cptr(device_cap))
                                .configure_msi(msi_index, detail::optional_slot_cptr(irq_handler_cap)));
}

} // extern "C"

} // namespace oz
