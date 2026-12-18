#include "core/syscall/InvocationHelpers.hpp"
#include "core/IRQDispatch.hpp"
#include "core/IRQHandler.hpp"
#include "core/DeviceManager.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

InvocationOutcome dispatch_irq_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IRQHandler) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto irq_cap = TypedCap<IRQHandlerData>::from(resolved.slot);
    if (!irq_cap) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    std::uint8_t vector = static_cast<std::uint8_t>(irq_cap->vector);
    IRQHandler& handler = irq_cap->handler ? *irq_cap->handler : oz::g_irq_handlers[vector];

    auto op = static_cast<IRQOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = IRQOp::Derive;
    switch (op) {
        case IRQOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case IRQOp::SetNotification: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::IRQHandler::SET_NOTIFICATION)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uint64_t badge = args.payload[0];
            if (in.slot != nullptr) {
                if (in.slot->type() != CapType::Notification) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
                }
                if (!in.slot->rights().has_object(ObjectRights::Notification::WRITE)) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                }
                auto notif_cap = TypedCap<NotificationData>::from(in.slot);
                if (!notif_cap || !notif_cap->notification) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                if (notif_cap->badge != 0) {
                    badge = notif_cap->badge;
                }
                if (badge == 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
            }
            if (!handler.setNotification(in.slot, badge)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::ConfigureBudget: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            auto out = resolve_invocation_output_slot(ctx, args, false);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::IRQHandler::CONFIGURE_BUDGET)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!oz::irq::isValidUserVector(handler.vector)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint64_t budget_us = args.payload[0];

            if (handler.is_domain_active()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            }

            if (budget_us == 0) {
                handler.virtual_baton.remaining = 0;
                handler.virtual_baton.quantum = 0;
                handler.virtual_baton.lazy_delta = 0;
                handler.mask();
                handler.clearPending();
                cdt_revoke_children(&handler.ep_cap_root);
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }

            bool created_ep = false;
            if (handler.ep_cap_root.first_child() == nullptr) {
                if (out.slot == nullptr) {
                    return InvocationOutcome::tier1Error(SYS_ERR_INVALID_CPTR);
                }
                if (!handler.registerHandler()) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                }

                handler.irq_endpoint.add_ref();
                CapRights parent_r = resolved.slot->rights();
                CapRights ep_rights = CapRights::for_recv_endpoint(
                    parent_r.slot,
                    parent_r.comm,
                    ObjectRights::RecvEndpoint::RECV | ObjectRights::RecvEndpoint::BIND_NOTIF
                );
                init_recv_endpoint_slot(out.slot, &handler.irq_endpoint, ep_rights);
                cdt_insert_child(&handler.ep_cap_root, out.slot);
                created_ep = true;

                handler.virtual_baton.quantum = budget_us;
                handler.virtual_baton.remaining = budget_us;
                handler.virtual_baton.lazy_delta = 0;
                if (handler.inflight_handler == nullptr) {
                    handler.unmask();
                }
            } else {
                if (out.slot != nullptr) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                }
                handler.virtual_baton.quantum = budget_us;
                handler.virtual_baton.remaining = budget_us;
                handler.virtual_baton.lazy_delta = 0;
            }

            if (handler.hasPending() && handler.inflight_handler == nullptr &&
                !handler.is_domain_active() && handler.irq_endpoint.has_recv_waiters()) {
                handler.clearPending();
                handler.unmask();
                oz::x86_64::sendLAPICIPI(handler.vector);
            }

            return created_ep ? InvocationOutcome::capAttached() : InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::Trigger: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::IRQHandler::TRIGGER)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!oz::irq::isValidUserVector(handler.vector)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            oz::x86_64::sendLAPICIPI(handler.vector);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_ioport_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IOPort) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto io_cap = TypedCap<IOPortData>::from(resolved.slot);
    if (!io_cap) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));

    std::uint16_t base_port = io_cap->base_port;
    std::uint32_t port_count = io_cap->port_count;

    auto op = static_cast<IOPortOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == IOPortOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (args.send_cap_mode != IpcSendCapMode::NONE) {
        return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
    }
    switch (op) {
        case IOPortOp::Create: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has(SlotRights::DUPLICATE)) {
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

            init_ioport_slot(out.slot, new_base_port, new_port_count);
            out.slot->set_rights(resolved.slot->rights());
            cdt_insert_child(resolved.slot, out.slot);
            return InvocationOutcome::capAttached();
        }

        case IOPortOp::In: {
            if (!resolved.slot->has_rights(CapRights::IN)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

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
            if (!resolved.slot->has_rights(CapRights::OUT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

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
    if (args.send_cap_mode != IpcSendCapMode::NONE) {
        return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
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
            init_iommu_group_slot(out.slot, grp, child_rights);
            cdt_insert_child(resolved.slot, out.slot);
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
    auto grp_cap = TypedCap<IommuGroupData>::from(resolved.slot);
    if (!grp_cap || !grp_cap->group) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    IommuGroupEntry* grp = grp_cap->group;

    auto op = static_cast<IommuGroupOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == IommuGroupOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }

    switch (op) {
        case IommuGroupOp::BindIOAS: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::IommuGroup::BIND_IOAS)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            int res = grp->bind_ioas(in.slot);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case IommuGroupOp::UnbindIOAS: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::IommuGroup::BIND_IOAS)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(grp->unbind_ioas()));
        }

        case IommuGroupOp::CreateDevice: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::IommuGroup::CREATE_DEVICE)) {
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
            init_device_slot(out.slot, target_dev, child_rights);
            cdt_insert_child(resolved.slot, out.slot);
            return InvocationOutcome::capAttached();
        }

        case IommuGroupOp::SetFaultNotification: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            if (!resolved.slot->rights().has_object(ObjectRights::IommuGroup::SET_FAULT_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(
                grp->set_fault_notification(in.slot, args.payload[0])));
        }

        case IommuGroupOp::GetLastFault: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::IommuGroup::SET_FAULT_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t addr = grp->last_fault_addr;
            std::uint64_t info = grp->last_fault_info;
            grp->last_fault_info &= ~(1ULL << 63);
            return InvocationOutcome::payloadOnly(IpcPayload(0, addr, info));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_device_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Device) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto dev_cap = TypedCap<DeviceData>::from(resolved.slot);
    if (!dev_cap || !dev_cap->device) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    PciDeviceEntry* dev = dev_cap->device;

    auto op = static_cast<DeviceOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == DeviceOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }

    switch (op) {
        case DeviceOp::SetBusMaster: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Device::BUS_MASTER)) {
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
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Device::MAP_BAR)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t bar_idx = args.payload[0];
            if (bar_idx >= 6) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            int res = dev->derive_bar_frame(static_cast<std::size_t>(bar_idx), resolved.slot, out.slot);
            return (res == 0) ? InvocationOutcome::capAttached() : InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case DeviceOp::ReadConfig: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Device::CONFIG_READ)) {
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
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Device::CONFIG_WRITE)) {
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
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Device::RESET)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            int res = dev->reset_flr(args.payload[0]);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case DeviceOp::ConfigureMsi: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            if (!resolved.slot->rights().has_object(ObjectRights::Device::CONFIGURE_IRQ)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (args.payload[0] >= MAX_DEVICE_IRQS) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            int res = dev->configure_msi(static_cast<std::size_t>(args.payload[0]), in.slot);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
