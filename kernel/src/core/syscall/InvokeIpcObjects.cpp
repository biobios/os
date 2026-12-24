#include "core/syscall/InvocationHelpers.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"

namespace oz {

InvocationOutcome dispatch_recv_notification_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::RecvNotification) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto notif_opt = CapSlotRefOf<RecvNotificationData>::try_from(resolved.slot);
    if (!notif_opt || !(*notif_opt)->notification) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    auto notif_cap = *notif_opt;
    auto* notif = notif_cap->notification.get();

    auto op = static_cast<RecvNotificationOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == RecvNotificationOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case RecvNotificationOp::Wait: {
            if (!notif_cap.has_right(ObjectRights::RecvNotification::WAIT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (notif->has_signals()) {
                NotifMask m = notif->get_and_clear_value();
                return InvocationOutcome::payloadOnly(IpcPayload(0, m.lo, m.hi));
            }
            ctx->state = ThreadState::BlockedOnNotif;
            ctx->blocking_notif = notif;
            ctx->ipc_wait_cslot = RecvNotificationData::create_bound_notif_waiter(notif_cap, ctx);
            notif->add_waiter(ctx);
            return InvocationOutcome::blocked();
        }

        case RecvNotificationOp::Poll: {
            if (!notif_cap.has_right(ObjectRights::RecvNotification::WAIT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!notif->has_signals()) {
                return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK)));
            }
            NotifMask m = notif->get_and_clear_value();
            return InvocationOutcome::payloadOnly(IpcPayload(0, m.lo, m.hi));
        }

        case RecvNotificationOp::CreateSendNotification: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!notif_cap.has_right(ObjectRights::RecvNotification::CREATE_SEND) ||
                !notif_cap.has_slot_right(SlotRights::DUPLICATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            CapRights req_rights{};
            if (!parse_cap_rights_arg(args.payload[0], req_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            req_rights.object = 0; // SendNotification defines no ObjectRights bits
            if (!req_rights.is_subset_of(resolved.slot->rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t mask_lo = args.payload[1];
            std::uint64_t mask_hi = args.payload[2];
            *out.slot = resolved.slot->create_child<SendNotificationData>(
                req_rights, notif_cap->notification, mask_lo, mask_hi);
            return InvocationOutcome::capAttached();
        }

        case RecvNotificationOp::DeriveSendNotification: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!notif_cap.has_right(ObjectRights::RecvNotification::CREATE_SEND)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::SendNotification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }

            const auto* parent_send = in.slot->as<SendNotificationData>();
            if (!parent_send || parent_send->notification != notif) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            CapRights req_rights{};
            if (!parse_cap_rights_arg(args.payload[0], req_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            req_rights.object = 0; // SendNotification defines no ObjectRights bits
            if (!req_rights.is_subset_of(in.slot->rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!CapRights::for_send_notification(req_rights.slot, req_rights.comm)
                     .is_subset_of(CapRights::for_send_notification(notif_cap.rights().slot, notif_cap.rights().comm))) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            const std::uint64_t mask_lo = args.payload[1];
            const std::uint64_t mask_hi = args.payload[2];
            *out.slot = in.slot->create_child<SendNotificationData>(
                req_rights, notif_cap->notification, mask_lo, mask_hi);
            return InvocationOutcome::capAttached();
        }

        case RecvNotificationOp::BindParent: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!notif_cap.has_right(ObjectRights::RecvNotification::BIND_PARENT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto notif_val = validate_notification_binding(in.slot, args.payload[0], args.payload[1]);
            if (notif_val.error != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
            }
            int res = notif->bind_parent(resolved.slot, in.slot, notif_val.effective_mask);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case RecvNotificationOp::UnbindParent: {
            if (!notif_cap.has_right(ObjectRights::RecvNotification::BIND_PARENT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            notif->unbind_parent();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_send_notification_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::SendNotification) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    const auto* notif_cap = resolved.slot->as<SendNotificationData>();
    if (!notif_cap || !notif_cap->notification) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    auto* notif = notif_cap->notification.get();

    auto op = static_cast<SendNotificationOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == SendNotificationOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case SendNotificationOp::Signal: {
            const NotifMask cap_mask{notif_cap->mask[0], notif_cap->mask[1]};
            const NotifMask eff = cap_mask.non_zero()
                ? cap_mask
                : NotifMask{args.payload[0], args.payload[1]};
            if (eff.non_zero()) {
                notif->signal(eff.lo, eff.hi);
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_recv_endpoint_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::RecvEndpoint) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto recv_opt = CapSlotRefOf<RecvEndpointData>::try_from(resolved.slot);
    if (!recv_opt || !(*recv_opt)->endpoint) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    auto recv_cap = *recv_opt;
    Endpoint* ep = recv_cap->endpoint.get();

    if (args.op == GENERIC_OP_DERIVE) {
        return handle_object_derive(ctx, resolved.slot, args);
    }

    auto op = static_cast<RecvEndpointOp>(args.op);
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case RecvEndpointOp::CreateSendEndpoint: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!recv_cap.has_right(ObjectRights::RecvEndpoint::CREATE_SEND) ||
                !recv_cap.has_slot_right(SlotRights::DUPLICATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            CapRights req_rights{};
            if (!parse_cap_rights_arg(args.payload[0], req_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            req_rights.object = 0; // SendEndpoint defines no ObjectRights bits
            if (!req_rights.is_subset_of(resolved.slot->rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t badge = args.payload[1];
            std::uint64_t mode = args.payload[2];
            if (mode != static_cast<std::uint64_t>(ChannelMode::BLOCKING) &&
                mode != static_cast<std::uint64_t>(ChannelMode::CALL_NONBLOCK)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            *out.slot = resolved.slot->create_child<SendEndpointData>(
                req_rights, recv_cap->endpoint, badge, mode);
            return InvocationOutcome::capAttached();
        }

        case RecvEndpointOp::DeriveSendEndpoint: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!recv_cap.has_right(ObjectRights::RecvEndpoint::CREATE_SEND)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::SendEndpoint) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));

            const auto* parent_send = in.slot->as<SendEndpointData>();
            if (!parent_send || parent_send->endpoint != ep) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            CapRights req_rights{};
            if (!parse_cap_rights_arg(args.payload[0], req_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            req_rights.object = 0; // SendEndpoint defines no ObjectRights bits
            if (!req_rights.is_subset_of(in.slot->rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!CapRights::for_endpoint(req_rights.slot, req_rights.comm)
                     .is_subset_of(CapRights::for_endpoint(recv_cap.rights().slot, recv_cap.rights().comm))) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            std::uint64_t badge = args.payload[1];
            std::uint64_t mode = parent_send->mode;
            *out.slot = in.slot->create_child<SendEndpointData>(
                req_rights, recv_cap->endpoint, badge, mode);
            return InvocationOutcome::capAttached();
        }

        case RecvEndpointOp::BindNotification: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!recv_cap.has_right(ObjectRights::RecvEndpoint::BIND_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto notif_val = validate_notification_binding(in.slot, args.payload[0], args.payload[1]);
            if (notif_val.error != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
            }
            if (!ep->bind_notification(resolved.slot, in.slot, notif_val.effective_mask)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case RecvEndpointOp::UnbindNotification: {
            if (!recv_cap.has_right(ObjectRights::RecvEndpoint::BIND_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            ep->unbind_notification();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
