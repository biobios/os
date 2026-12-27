#include "core/syscall/InvocationHelpers.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/sched/CpuLocal.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

InvocationOutcome dispatch_irq_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<IRQHandlerData, IRQOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<IRQHandlerData>& irq_cap, IRQOp op) -> InvocationOutcome {
            if (!irq_cap->handler) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            IRQHandler& handler = *irq_cap->handler;

            switch (op) {
                case IRQOp::SetNotification: {
                    auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
                    if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

                    if (!irq_cap.has_right(ObjectRights::IRQHandler::SET_NOTIFICATION)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    auto notif_val = validate_notification_binding(in.slot_ptr(), args.payload[0], args.payload[1]);
                    if (notif_val.error != 0) {
                        return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
                    }
                    const bool was_registered = handler.isRegistered();
                    if (in.has_slot()) {
                        if (!oz::irq::isValidUserVector(handler.vector)) {
                            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                        }
                        if (!was_registered && !handler.registerHandler()) {
                            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                        }
                    }
                    if (!handler.setNotification(in.slot_ptr(), notif_val.effective_mask)) {
                        if (in.has_slot() && !was_registered) {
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
                    const std::uint64_t budget_us = args.payload[0];
                    const std::uint64_t per_irq_limit_us = args.payload[1];

                    SpinlockGuard g_h(handler.state_lock());
                    if (handler.is_domain_active()) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                    }

                    if (budget_us == 0) {
                        {
                            SpinlockGuard g_vs(handler.virtual_sched.state_lock());
                            handler.virtual_sched.set_remaining_time(0);
                        }
                        handler.per_irq_limit_us = per_irq_limit_us;
                        handler.mask_locked();
                        return InvocationOutcome::payloadOnly(IpcPayload(0));
                    }

                    if (!handler.registerHandler_locked()) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                    }
                    {
                        SpinlockGuard g_vs(handler.virtual_sched.state_lock());
                        handler.virtual_sched.set_remaining_time(budget_us);
                    }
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
                    CpuLocal* target_cpu = get_cpu_local_by_id(handler.owner_cpu_id);
                    if (!target_cpu) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    if (handler.owner_cpu_id == get_cpu_local().cpu_id) {
                        oz::x86_64::sendLAPICIPI(handler.vector);
                    } else {
                        oz::x86_64::sendLAPICIPIToTarget(target_cpu->lapic_id, handler.vector);
                    }
                    return InvocationOutcome::payloadOnly(IpcPayload(0));
                }

                case IRQOp::SetBudgetNotif: {
                    auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
                    if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

                    if (!irq_cap.has_right(ObjectRights::IRQHandler::CONFIGURE_BUDGET)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    auto notif_val = validate_notification_binding(in.slot_ptr(), args.payload[0], args.payload[1]);
                    if (notif_val.error != 0) {
                        return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
                    }
                    if (!handler.setBudgetNotif(in.slot_ptr(), notif_val.effective_mask)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    return InvocationOutcome::payloadOnly(IpcPayload(0));
                }

                case IRQOp::BindSchedNode: {
                    auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
                    if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

                    if (!irq_cap.has_right(ObjectRights::IRQHandler::BIND_SCHED_NODE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (handler.is_domain_active()) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                    }
                    if (!in.has_slot()) {
                        (void)handler.bindSchedNode(nullptr);
                        return InvocationOutcome::payloadOnly(IpcPayload(0));
                    }
                    auto sched_opt = PinnedCapRefOf<SchedNodeData>::try_from(in.pin);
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
                    if (!handler.bindSchedNode(in.slot_ptr())) {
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
        });
}

InvocationOutcome dispatch_ioport_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<IOPortData, IOPortOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<IOPortData>& io_cap, IOPortOp op) -> InvocationOutcome {
            std::uint16_t base_port = io_cap->base_port;
            std::uint32_t port_count = io_cap->port_count;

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

                    CapSlot* parent_slot = receiver.cdt_parent_slot();
                    auto g_slots = lock_set_ordered(
                        "ioport_create_slots",
                        parent_slot->slot_lock(), out.slot->slot_lock());
                    if (!out.slot->is_null()) return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
                    if (parent_slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    SpinlockGuard g_cdt(ioport_cdt_root_ptr()->cdt_lock(), "ioport_create_cdt");
                    *out.slot = parent_slot->create_child<IOPortData>(
                        io_cap.rights(), new_base_port, new_port_count);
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
        });
}

} // namespace oz
