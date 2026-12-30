#include "core/syscall/InvocationHelpers.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/device/IoApic.hpp"
#include "hardware/IOMMU.hpp"

namespace oz {

InvocationOutcome dispatch_device_control_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<DeviceControlData, DeviceControlOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<DeviceControlData>& dc_cap, DeviceControlOp op) -> InvocationOutcome {
            DeviceManager& dm = DeviceManager::instance();
            switch (op) {
                case DeviceControlOp::GetGroupCount: {
                    if (!dc_cap.has_right(ObjectRights::DeviceControl::ENUMERATE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    return InvocationOutcome::payloadOnly(IpcPayload(
                        0,
                        static_cast<std::uint64_t>(dm.group_count()),
                        static_cast<std::uint64_t>(iommu::pt_levels()),
                        iommu::is_enabled() ? 1ULL : 0ULL));
                }

                case DeviceControlOp::GetGroupDeviceCount: {
                    if (!dc_cap.has_right(ObjectRights::DeviceControl::ENUMERATE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] > 0xFFFFFFFFULL) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    IommuGroupEntry* grp = dm.get_group(static_cast<std::uint32_t>(args.payload[0]));
                    if (!grp) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(grp->device_count)));
                }

                case DeviceControlOp::GetGroupDeviceInfo: {
                    if (!dc_cap.has_right(ObjectRights::DeviceControl::ENUMERATE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] > 0xFFFFFFFFULL) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    IommuGroupEntry* grp = dm.get_group(static_cast<std::uint32_t>(args.payload[0]));
                    std::uint64_t idx = args.payload[1];
                    if (!grp || idx >= grp->device_count || !grp->devices[idx]) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    const PciDeviceEntry* dev = grp->devices[idx];
                    std::uint64_t vid_did = static_cast<std::uint64_t>(dev->vendor_id)
                                          | (static_cast<std::uint64_t>(dev->device_id) << 16);
                    std::uint64_t cls = (static_cast<std::uint64_t>(dev->base_class) << 16)
                                      | (static_cast<std::uint64_t>(dev->sub_class) << 8)
                                      | static_cast<std::uint64_t>(dev->prog_if);
                    std::uint64_t dev_flags = 0;
                    if (dev->is_pcie && dev->has_flr && dev->pcie_cap_offset != 0) {
                        dev_flags |= DeviceInfoFlags::FLR_CAPABLE;
                    }
                    if (dev->is_pcie) {
                        dev_flags |= DeviceInfoFlags::IS_PCIE;
                    }
                    if (dev->msi.present) {
                        dev_flags |= DeviceInfoFlags::HAS_MSI;
                    }
                    if (dev->msix.present) {
                        dev_flags |= DeviceInfoFlags::HAS_MSIX;
                    }
                    return InvocationOutcome::payloadOnly(IpcPayload(
                        0, static_cast<std::uint64_t>(dev->segment_bdf()), vid_did, cls, dev_flags));
                }

                case DeviceControlOp::CreateGroup: {
                    auto out = resolve_invocation_output_slot(ctx, args, true);
                    if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

                    if (!dc_cap.has_right(ObjectRights::DeviceControl::CREATE_GROUP) ||
                        !dc_cap.has_slot_right(SlotRights::DUPLICATE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] > 0xFFFFFFFFULL) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    IommuGroupEntry* grp = dm.get_group(static_cast<std::uint32_t>(args.payload[0]));
                    if (!grp) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    CapRights parent_r = dc_cap.rights();
                    CapRights child_rights = CapRights::for_iommu_group(
                        parent_r.slot, parent_r.comm, ObjectRights::IommuGroup::ALL);
                    CapSlot* parent_slot = receiver.cdt_parent_slot();
                    auto g_slots = lock_set_ordered(
                        "dc_create_grp_slots",
                        parent_slot->slot_lock(), out.slot->slot_lock());
                    if (!out.slot->is_null()) return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
                    if (parent_slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    SpinlockGuard g_cdt(dm.device_cdt_lock(), "dc_create_grp_cdt");
                    *out.slot = parent_slot->create_child<IommuGroupData>(
                        child_rights, retain_embedded(grp), grp->group_id);
                    return InvocationOutcome::capAttached();
                }

                case DeviceControlOp::GetLegacyIrqInfo: {
                    if (!dc_cap.has_right(ObjectRights::DeviceControl::ENUMERATE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    const IoApicManager& ioapic = IoApicManager::instance();
                    return InvocationOutcome::payloadOnly(IpcPayload(
                        0,
                        static_cast<std::uint64_t>(ioapic.ioapic_count()),
                        static_cast<std::uint64_t>(ioapic.max_gsi_exclusive())));
                }

                case DeviceControlOp::ConfigureLegacyIrq: {
                    auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
                    if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
                    if (!dc_cap.has_right(ObjectRights::DeviceControl::CONFIGURE_LEGACY_IRQ)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] > 0xFFFFFFFFULL) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    const int res = IoApicManager::instance().configure_legacy_irq(
                        static_cast<std::uint32_t>(args.payload[0]),
                        args.payload[1],
                        in.slot_ptr());
                    return InvocationOutcome::payloadOnly(IpcPayload(res));
                }

                default:
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
        });
}

InvocationOutcome dispatch_iommu_group_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<IommuGroupData, IommuGroupOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<IommuGroupData>& grp_cap, IommuGroupOp op) -> InvocationOutcome {
            if (!grp_cap->group) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            IommuGroupEntry* grp = grp_cap->group.get();

            switch (op) {
                case IommuGroupOp::BindIOAS: {
                    auto in = resolve_invocation_input_cap(ctx, receiver, args, true);
                    if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

                    if (!grp_cap.has_right(ObjectRights::IommuGroup::BIND_IOAS)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    int res = grp->bind_ioas(in.slot_ptr());
                    return InvocationOutcome::payloadOnly(IpcPayload(res));
                }

                case IommuGroupOp::UnbindIOAS: {
                    if (!grp_cap.has_right(ObjectRights::IommuGroup::BIND_IOAS)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    return InvocationOutcome::payloadOnly(IpcPayload(grp->unbind_ioas()));
                }

                case IommuGroupOp::CreateDevice: {
                    auto out = resolve_invocation_output_slot(ctx, args, true);
                    if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

                    if (!grp_cap.has_right(ObjectRights::IommuGroup::CREATE_DEVICE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] > 0xFFFFFFFFULL) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    std::uint32_t target_bdf = static_cast<std::uint32_t>(args.payload[0]);
                    PciDeviceEntry* target_dev = nullptr;
                    for (std::size_t i = 0; i < grp->device_count; ++i) {
                        if (grp->devices[i] && grp->devices[i]->segment_bdf() == target_bdf) {
                            target_dev = grp->devices[i];
                            break;
                        }
                    }
                    if (!target_dev) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    CapRights parent_r = grp_cap.rights();
                    CapRights child_rights = CapRights::for_device(
                        parent_r.slot, parent_r.comm, ObjectRights::Device::ALL);
                    CapSlot* parent_slot = receiver.cdt_parent_slot();
                    auto g_slots = lock_set_ordered(
                        "grp_create_dev_slots",
                        parent_slot->slot_lock(), out.slot->slot_lock());
                    if (!out.slot->is_null()) return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
                    if (parent_slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    SpinlockGuard g_cdt(DeviceManager::instance().device_cdt_lock(), "grp_create_dev_cdt");
                    *out.slot = parent_slot->create_child<DeviceData>(
                        child_rights, retain_embedded(target_dev), target_dev->segment_bdf());
                    return InvocationOutcome::capAttached();
                }

                case IommuGroupOp::SetFaultNotification: {
                    auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
                    if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
                    if (!grp_cap.has_right(ObjectRights::IommuGroup::SET_FAULT_NOTIF)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    return InvocationOutcome::payloadOnly(IpcPayload(
                        grp->set_fault_notification(in.slot_ptr(), NotifMask{args.payload[0], args.payload[1]})));
                }

                case IommuGroupOp::GetLastFault: {
                    if (!grp_cap.has_right(ObjectRights::IommuGroup::SET_FAULT_NOTIF)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    SpinlockGuard g(grp->state_lock());
                    std::uint64_t addr = grp->last_fault_addr;
                    std::uint64_t info = grp->last_fault_info;
                    grp->last_fault_info &= ~(1ULL << 63);
                    return InvocationOutcome::payloadOnly(IpcPayload(0, addr, info));
                }

                default:
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
        });
}

InvocationOutcome dispatch_device_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<DeviceData, DeviceOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<DeviceData>& dev_cap, DeviceOp op) -> InvocationOutcome {
            if (!dev_cap->device) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            PciDeviceEntry* dev = dev_cap->device.get();

            switch (op) {
                case DeviceOp::SetBusMaster: {
                    if (!dev_cap.has_right(ObjectRights::Device::BUS_MASTER)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    bool enable = (args.payload[0] != 0);
                    if (enable) {
                        if (!dev->group) {
                            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                        }
                        SpinlockGuard g_grp(dev->group->state_lock());
                        if (dev->group->ioas_cslot.is_null()) {
                            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                        }
                        // Ensure pending Context/IOTLB updates are visible before device begins DMA
                        iommu::flush_iotlb_if_pending();
                        SpinlockGuard g_dev(dev->state_lock());
                        if (dev->flr_in_progress) {
                            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                        }
                        dev->set_bus_master_locked(true);
                        return InvocationOutcome::payloadOnly(IpcPayload(0));
                    }
                    SpinlockGuard g_dev(dev->state_lock());
                    if (dev->flr_in_progress) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                    }
                    dev->set_bus_master_locked(false);
                    return InvocationOutcome::payloadOnly(IpcPayload(0));
                }

                case DeviceOp::DeriveBarFrame: {
                    auto out = resolve_invocation_output_slot(ctx, args, true);
                    if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

                    if (!dev_cap.has_right(ObjectRights::Device::MAP_BAR)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    std::uint64_t bar_idx = args.payload[0];
                    if (bar_idx >= 6) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    CapSlot* parent_slot = receiver.cdt_parent_slot();
                    auto g_slots = lock_set_ordered(
                        "dev_bar_slots",
                        parent_slot->slot_lock(), out.slot->slot_lock());
                    if (!out.slot->is_null()) return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
                    if (parent_slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    SpinlockGuard g_cdt(DeviceManager::instance().device_cdt_lock(), "dev_bar_cdt");
                    int res = dev->derive_bar_frame(static_cast<std::size_t>(bar_idx), parent_slot, out.slot);
                    return (res == 0) ? InvocationOutcome::capAttached() : InvocationOutcome::payloadOnly(IpcPayload(res));
                }

                case DeviceOp::ReadConfig: {
                    if (!dev_cap.has_right(ObjectRights::Device::CONFIG_READ)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] >= 4096 || (args.payload[1] != 1 && args.payload[1] != 2 && args.payload[1] != 4)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    std::uint32_t val = 0;
                    int res = dev->read_config(static_cast<std::uint16_t>(args.payload[0]),
                                               static_cast<std::uint8_t>(args.payload[1]), val);
                    return InvocationOutcome::payloadOnly(IpcPayload(res, val));
                }

                case DeviceOp::WriteConfig: {
                    if (!dev_cap.has_right(ObjectRights::Device::CONFIG_WRITE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] >= 4096 || (args.payload[1] != 1 && args.payload[1] != 2 && args.payload[1] != 4)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    int res = dev->write_config(static_cast<std::uint16_t>(args.payload[0]),
                                                static_cast<std::uint8_t>(args.payload[1]),
                                                static_cast<std::uint32_t>(args.payload[2]));
                    return InvocationOutcome::payloadOnly(IpcPayload(res));
                }

                case DeviceOp::Reset: {
                    if (!dev_cap.has_right(ObjectRights::Device::RESET)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    int res = dev->reset_flr(args.payload[0]);
                    return InvocationOutcome::payloadOnly(IpcPayload(res));
                }

                case DeviceOp::ConfigureMsi: {
                    auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
                    if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
                    if (!dev_cap.has_right(ObjectRights::Device::CONFIGURE_IRQ)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] >= MAX_DEVICE_IRQS) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    int res = dev->configure_msi(static_cast<std::size_t>(args.payload[0]), in.slot_ptr());
                    return InvocationOutcome::payloadOnly(IpcPayload(res));
                }

                default:
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
        });
}

} // namespace oz
