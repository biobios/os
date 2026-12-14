#include "core/syscall/InvocationHelpers.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/Scheduler.hpp"
#include "core/Kernel.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

InvocationOutcome dispatch_notif_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Notification) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto notif_cap = TypedCap<NotificationData>::from(resolved.slot);
    if (!notif_cap || !notif_cap->notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto* notif = notif_cap->notification;

    auto op = static_cast<NotifOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = NotifOp::Derive;
    switch (op) {
        case NotifOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case NotifOp::Signal: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Notification::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uint64_t badge = (notif_cap->badge != 0) ? notif_cap->badge : args.payload[0];
            notif->signal(badge);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case NotifOp::Wait: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Notification::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            Thread* current = ctx;
            if (notif->has_signals()) {
                std::uint64_t badge = notif->get_and_clear_value();
                return InvocationOutcome::payloadOnly(IpcPayload(0, badge));
            }

            current->state = ThreadState::Blocked;
            notif->add_waiter(current);
            std::uint64_t now = oz::x86_64::rdtsc();
            Thread* next = Kernel::instance().getScheduler().popBatonAndReturnToCaller(
                current, current->get_active_baton(), SchedReason::BLOCKED, now);
            return InvocationOutcome::dispatch(next);
        }

        case NotifOp::Poll: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Notification::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (!notif->has_signals()) {
                return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK)));
            }
            std::uint64_t badge = notif->get_and_clear_value();
            return InvocationOutcome::payloadOnly(IpcPayload(0, badge));
        }

        case NotifOp::BindParent: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Notification::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (in.slot->type() != CapType::Notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!in.slot->rights().has_object(ObjectRights::Notification::WRITE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto parent_notif_cap = TypedCap<NotificationData>::from(in.slot);
            if (!parent_notif_cap || !parent_notif_cap->notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint64_t badge = (parent_notif_cap->badge != 0) ? parent_notif_cap->badge : args.payload[0];
            int res = notif->bind_parent(in.slot, badge, in.parent_cnode);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case NotifOp::UnbindParent: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Notification::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            notif->unbind_parent();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_recv_endpoint_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::RecvEndpoint) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto recv_cap = TypedCap<RecvEndpointData>::from(resolved.slot);
    if (!recv_cap || !recv_cap->endpoint) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    Endpoint* ep = recv_cap->endpoint;

    if (args.op == GENERIC_OP_DERIVE) {
        return handle_object_derive(ctx, resolved.slot, args);
    }

    auto op = static_cast<RecvEndpointOp>(args.op);
    switch (op) {
        case RecvEndpointOp::CreateSendEndpoint: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::RecvEndpoint::CREATE_SEND) ||
                !resolved.slot->rights().has(SlotRights::DUPLICATE)) {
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

            init_send_endpoint_slot(out.slot, ep, req_rights, badge, mode);
            ep->add_ref();

            cdt_insert_child(resolved.slot, out.slot);
            return InvocationOutcome::capAttached();
        }

        case RecvEndpointOp::DeriveSendEndpoint: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::RecvEndpoint::CREATE_SEND)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::SendEndpoint) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!in.slot->rights().has(SlotRights::DUPLICATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            auto parent_send = TypedCap<SendEndpointData>::from(in.slot);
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
            if (!CapRights(req_rights.slot, req_rights.comm, 0)
                     .is_subset_of(CapRights(resolved.slot->rights().slot, resolved.slot->rights().comm, 0))) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            std::uint64_t badge = args.payload[1];
            std::uint64_t mode = parent_send->mode;
            init_send_endpoint_slot(out.slot, ep, req_rights, badge, mode);
            ep->add_ref();

            cdt_insert_child(in.slot, out.slot);
            return InvocationOutcome::capAttached();
        }

        case RecvEndpointOp::BindNotification: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::RecvEndpoint::BIND_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::Notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!in.slot->rights().has_object(ObjectRights::Notification::WRITE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto notif_data = TypedCap<NotificationData>::from(in.slot);
            if (!notif_data || !notif_data->notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            std::uint64_t badge = (notif_data->badge != 0) ? notif_data->badge : args.payload[0];
            if (badge == 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            if (!ep->bind_notification(in.slot, badge, in.parent_cnode)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case RecvEndpointOp::UnbindNotification: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::RecvEndpoint::BIND_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            ep->unbind_notification();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
