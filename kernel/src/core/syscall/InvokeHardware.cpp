#include "core/syscall/InvocationHelpers.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/device/DeviceManager.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

InvocationOutcome dispatch_irq_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IRQHandler) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto irq_opt = CapSlotRefOf<IRQHandlerData>::try_from(resolved.slot);
    if (!irq_opt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    auto irq_cap = *irq_opt;
    std::uint8_t vector = static_cast<std::uint8_t>(irq_cap->vector);
    IRQHandler& handler = irq_cap->handler ? *irq_cap->handler : oz::g_irq_handlers[vector];

    auto op = static_cast<IRQOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == IRQOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case IRQOp::SetNotification: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!irq_cap.has_right(ObjectRights::IRQHandler::SET_NOTIFICATION)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto notif_val = validate_notification_binding(in.slot, args.payload[0], args.payload[1]);
            if (notif_val.error != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
            }
            const bool was_registered = handler.isRegistered();
            if (in.slot != nullptr) {
                if (!oz::irq::isValidUserVector(handler.vector)) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                if (!was_registered && !handler.registerHandler()) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                }
            }
            if (!handler.setNotification(in.slot, notif_val.effective_mask)) {
                if (in.slot != nullptr && !was_registered) {
                    handler.unregisterHandler();
                }
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::ConfigureBudget: {
            if (!irq_cap.has_right(ObjectRights::IRQHandler::CONFIGURE_BUDGET)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!oz::irq::isValidUserVector(handler.vector)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            if (handler.is_domain_active()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            }
            const std::uint64_t budget_us = args.payload[0];
            const std::uint64_t per_irq_limit_us = args.payload[1];

            if (budget_us == 0) {
                handler.virtual_sched.set_remaining_time(0);
                handler.per_irq_limit_us = per_irq_limit_us;
                handler.mask();
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }

            if (!handler.registerHandler()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            }
            handler.virtual_sched.set_remaining_time(budget_us);
            handler.per_irq_limit_us = per_irq_limit_us;
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::Trigger: {
            if (!irq_cap.has_right(ObjectRights::IRQHandler::TRIGGER)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!oz::irq::isValidUserVector(handler.vector)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            oz::x86_64::sendLAPICIPI(handler.vector);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::SetBudgetNotif: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!irq_cap.has_right(ObjectRights::IRQHandler::CONFIGURE_BUDGET)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto notif_val = validate_notification_binding(in.slot, args.payload[0], args.payload[1]);
            if (notif_val.error != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
            }
            if (!handler.setBudgetNotif(in.slot, notif_val.effective_mask)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::BindSchedNode: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!irq_cap.has_right(ObjectRights::IRQHandler::BIND_SCHED_NODE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (handler.is_domain_active()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            }
            if (!in.slot) {
                handler.sched_cslot.reset();
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }
            auto sched_opt = CapSlotRefOf<SchedNodeData>::try_from(in.slot);
            if (!sched_opt) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            auto sched_cap = *sched_opt;
            if (!sched_cap.has_right(ObjectRights::SchedNode::USE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!sched_cap->sched_node) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            if (!oz::irq::isValidUserVector(handler.vector)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            const bool was_registered = handler.isRegistered();
            if (!was_registered && !handler.registerHandler()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            }
            if (!handler.bindSchedNode(in.slot)) {
                if (!was_registered) {
                    handler.unregisterHandler();
                }
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::Ack: {
            if (!irq_cap.has_right(ObjectRights::IRQHandler::ACK)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!handler.isRegistered()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            handler.unmask();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_ioport_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IOPort) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto io_opt = CapSlotRefOf<IOPortData>::try_from(resolved.slot);
    if (!io_opt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    auto io_cap = *io_opt;

    std::uint16_t base_port = io_cap->base_port;
    std::uint32_t port_count = io_cap->port_count;

    auto op = static_cast<IOPortOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == IOPortOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap(args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case IOPortOp::Create: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!io_cap.has_slot_right(SlotRights::DUPLICATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            std::uint16_t parent_base = base_port;
            std::uint32_t parent_count = port_count;

            if (args.payload[0] > 0xFFFFULL || args.payload[1] > 0x10000ULL) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint16_t new_base_port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint32_t new_port_count = static_cast<std::uint32_t>(args.payload[1]);

            std::uint64_t req_end = static_cast<std::uint64_t>(new_base_port) + static_cast<std::uint64_t>(new_port_count);
            std::uint64_t parent_end = static_cast<std::uint64_t>(parent_base) + static_cast<std::uint64_t>(parent_count);
            if (new_port_count == 0 || new_base_port < parent_base || req_end > parent_end) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            *out.slot = resolved.slot->create_child<IOPortData>(
                resolved.slot->rights(), new_base_port, new_port_count);
            return InvocationOutcome::capAttached();
        }

        case IOPortOp::In: {
            if (!io_cap.has_right(ObjectRights::IOPort::PORT_IN)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            if (args.payload[0] > 0xFFFFULL) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint16_t port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint64_t size = args.payload[1];

            if (port < base_port || static_cast<std::uint64_t>(port) + size > static_cast<std::uint64_t>(base_port) + static_cast<std::uint64_t>(port_count)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            if (size == 1) {
                return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(oz::x86_64::readIO8(port))));
            } else if (size == 2) {
                return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(oz::x86_64::readIO16(port))));
            } else if (size == 4) {
                return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(oz::x86_64::readIO32(port))));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
        }

        case IOPortOp::Out: {
            if (!io_cap.has_right(ObjectRights::IOPort::PORT_OUT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            if (args.payload[0] > 0xFFFFULL) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint16_t port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint64_t size = args.payload[1];
            std::uint64_t value = args.payload[2];

            if (port < base_port || static_cast<std::uint64_t>(port) + size > static_cast<std::uint64_t>(base_port) + static_cast<std::uint64_t>(port_count)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            if (size == 1) {
                oz::x86_64::writeIO8(port, static_cast<std::uint8_t>(value));
            } else if (size == 2) {
                oz::x86_64::writeIO16(port, static_cast<std::uint16_t>(value));
            } else if (size == 4) {
                oz::x86_64::writeIO32(port, static_cast<std::uint32_t>(value));
            } else {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_device_control_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::DeviceControl) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }

    auto op = static_cast<DeviceControlOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == DeviceControlOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap(args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }

    DeviceManager& dm = DeviceManager::instance();
    switch (op) {
        case DeviceControlOp::GetGroupCount: {
            return InvocationOutcome::payloadOnly(IpcPayload(
                0,
                static_cast<std::uint64_t>(dm.group_count()),
                static_cast<std::uint64_t>(iommu::pt_levels()),
                iommu::is_enabled() ? 1ULL : 0ULL));
        }

        case DeviceControlOp::GetGroupDeviceCount: {
            if (args.payload[0] > 0xFFFFFFFFULL) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            IommuGroupEntry* grp = dm.get_group(static_cast<std::uint32_t>(args.payload[0]));
            if (!grp) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(grp->device_count)));
        }

        case DeviceControlOp::GetGroupDeviceInfo: {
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
            return InvocationOutcome::payloadOnly(IpcPayload(
                0, static_cast<std::uint64_t>(dev->segment_bdf()), vid_did, cls));
        }

        case DeviceControlOp::CreateGroup: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has(SlotRights::DUPLICATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (args.payload[0] > 0xFFFFFFFFULL) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            IommuGroupEntry* grp = dm.get_group(static_cast<std::uint32_t>(args.payload[0]));
            if (!grp) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            CapRights parent_r = resolved.slot->rights();
            CapRights child_rights = CapRights::for_iommu_group(
                parent_r.slot, parent_r.comm, ObjectRights::IommuGroup::ALL);
            *out.slot = resolved.slot->create_child<IommuGroupData>(
                child_rights, retain_embedded(grp), grp->group_id);
            return InvocationOutcome::capAttached();
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_iommu_group_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IommuGroup) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto grp_opt = CapSlotRefOf<IommuGroupData>::try_from(resolved.slot);
    if (!grp_opt || !(*grp_opt)->group) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto grp_cap = *grp_opt;
    IommuGroupEntry* grp = grp_cap->group.get();

    auto op = static_cast<IommuGroupOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == IommuGroupOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }

    switch (op) {
        case IommuGroupOp::BindIOAS: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!grp_cap.has_right(ObjectRights::IommuGroup::BIND_IOAS)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            int res = grp->bind_ioas(in.slot);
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
            CapRights parent_r = resolved.slot->rights();
            CapRights child_rights = CapRights::for_device(
                parent_r.slot, parent_r.comm, ObjectRights::Device::ALL);
            *out.slot = resolved.slot->create_child<DeviceData>(
                child_rights, retain_embedded(target_dev), target_dev->segment_bdf());
            return InvocationOutcome::capAttached();
        }

        case IommuGroupOp::SetFaultNotification: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            if (!grp_cap.has_right(ObjectRights::IommuGroup::SET_FAULT_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(
                grp->set_fault_notification(in.slot, NotifMask{args.payload[0], args.payload[1]})));
        }

        case IommuGroupOp::GetLastFault: {
            if (!grp_cap.has_right(ObjectRights::IommuGroup::SET_FAULT_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t addr = grp->last_fault_addr;
            std::uint64_t info = grp->last_fault_info;
            grp->last_fault_info &= ~(1ULL << 63);
            return InvocationOutcome::payloadOnly(IpcPayload(0, addr, info));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_device_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Device) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto dev_opt = CapSlotRefOf<DeviceData>::try_from(resolved.slot);
    if (!dev_opt || !(*dev_opt)->device) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto dev_cap = *dev_opt;
    PciDeviceEntry* dev = dev_cap->device.get();

    auto op = static_cast<DeviceOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == DeviceOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }

    switch (op) {
        case DeviceOp::SetBusMaster: {
            if (!dev_cap.has_right(ObjectRights::Device::BUS_MASTER)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (dev->flr_in_progress) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            }
            bool enable = (args.payload[0] != 0);
            if (enable) {
                if (!dev->group || dev->group->ioas_cslot.is_null()) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                }
                // Ensure pending Context/IOTLB updates are visible before device begins DMA
                iommu::flush_iotlb_if_pending();
            }
            dev->set_bus_master(enable);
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
            int res = dev->derive_bar_frame(static_cast<std::size_t>(bar_idx), resolved.slot, out.slot);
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
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            if (!dev_cap.has_right(ObjectRights::Device::CONFIGURE_IRQ)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (args.payload[0] >= MAX_DEVICE_IRQS) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            int res = dev->configure_msi(static_cast<std::size_t>(args.payload[0]), in.slot);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
