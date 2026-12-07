#include "core/syscall/InvocationHelpers.hpp"
#include "core/IRQDispatch.hpp"
#include "core/IRQHandler.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

InvocationOutcome dispatch_irq_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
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
            auto in = resolve_invocation_input_cap(ctx, args, false);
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
                if (auto notif_cap = TypedCap<NotificationData>::from(in.slot)) {
                    if (!notif_cap->notification) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    if (notif_cap->badge != 0) {
                        badge = notif_cap->badge;
                    }
                }
            }
            handler.setNotification(in.slot, badge, in.parent_cnode);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::ConfigureBudget: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            auto out = resolve_invocation_output_slot(ctx, args, false);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::IRQHandler::CONFIGURE_BUDGET)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t budget_us = args.payload[0];

            bool irq_active = (g_current_irq_baton == &handler.virtual_baton ||
                               handler.virtual_baton.state == BatonState::RUNNING);
            if (irq_active) {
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
            if (handler.ep_cap_root.cdt_next_child == nullptr) {
                if (out.slot == nullptr) {
                    return InvocationOutcome::tier1Error(SYS_ERR_INVALID_CPTR);
                }

                handler.irq_endpoint.add_ref();
                CapRights ep_rights = CapRights::for_recv_endpoint(
                    SlotRights::ALL,
                    CommRights::ALL,
                    ObjectRights::RecvEndpoint::RECV | ObjectRights::RecvEndpoint::BIND_NOTIF
                );
                init_recv_endpoint_slot(out.slot, &handler.irq_endpoint, ep_rights);
                cdt_insert_child(&handler.ep_cap_root, out.slot);
                created_ep = true;

                handler.virtual_baton.quantum = budget_us;
                handler.virtual_baton.remaining = budget_us;
                handler.virtual_baton.lazy_delta = 0;
                handler.registerHandler();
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
                handler.irq_endpoint.has_recv_waiters()) {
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
            oz::x86_64::sendLAPICIPI(handler.vector);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_ioport_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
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

} // namespace oz
