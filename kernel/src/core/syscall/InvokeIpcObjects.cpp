#include "core/syscall/InvocationHelpers.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"

namespace oz {

InvocationOutcome dispatch_recv_notification_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<RecvNotificationData, RecvNotificationOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<RecvNotificationData>& notif_cap, RecvNotificationOp op) -> InvocationOutcome {
            if (!notif_cap->notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            auto* notif = notif_cap->notification.get();
            switch (op) {
        case RecvNotificationOp::Wait: {
            if (!notif_cap.has_right(ObjectRights::RecvNotification::WAIT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            CapSlot* recv_slot = receiver.cdt_parent_slot();
            ByteSpinlockGuard g_slot(recv_slot->slot_lock(), LockRank::Rank1_CapSlot, "notif_wait_slot");
            SpinlockGuard g_n(notif->state_lock());
            if (notif->has_signals_locked()) {
                NotifMask m = notif->get_and_clear_value_locked();
                return InvocationOutcome::payloadOnly(IpcPayload(0, m.lo, m.hi));
            }
            auto slot_ref = CapSlotRefOf<RecvNotificationData>::try_from(recv_slot);
            if (!slot_ref) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            SpinlockGuard g_t(ctx->state_lock());
            ctx->state = ThreadState::BlockedOnNotif;
            ctx->blocking_notif = notif;
            {
                ByteSpinlockGuard g_cdt(notif->cdt_lock(), LockRank::Rank6_Cdt, "notif_wait_cdt");
                ctx->ipc_wait_cslot = RecvNotificationData::create_bound_notif_waiter(*slot_ref, ctx);
            }
            notif->add_waiter_locked(ctx);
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
            if (!req_rights.is_subset_of(notif_cap.rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t mask_lo = args.payload[1];
            std::uint64_t mask_hi = args.payload[2];
            CapSlot* parent_slot = receiver.cdt_parent_slot();
            ScopedLockSet<ByteSpinlock, 2> g_slots(
                LockRank::Rank1_CapSlot, "notif_create_send_slots", 0,
                &parent_slot->slot_lock(), &out.slot->slot_lock());
            if (!out.slot->is_null()) return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
            if (parent_slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            ByteSpinlockGuard g_cdt(notif->cdt_lock(), LockRank::Rank6_Cdt, "notif_create_send_cdt");
            *out.slot = parent_slot->create_child<SendNotificationData>(
                req_rights, notif_cap->notification, mask_lo, mask_hi);
            return InvocationOutcome::capAttached();
        }

        case RecvNotificationOp::DeriveSendNotification: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!notif_cap.has_right(ObjectRights::RecvNotification::CREATE_SEND)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.pin.type() != CapType::SendNotification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }

            const auto* parent_send = in.pin.as<SendNotificationData>();
            if (!parent_send || parent_send->notification != notif) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            CapRights req_rights{};
            if (!parse_cap_rights_arg(args.payload[0], req_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            req_rights.object = 0; // SendNotification defines no ObjectRights bits
            if (!req_rights.is_subset_of(in.pin.rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!CapRights::for_send_notification(req_rights.slot, req_rights.comm)
                     .is_subset_of(CapRights::for_send_notification(notif_cap.rights().slot, notif_cap.rights().comm))) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            const std::uint64_t mask_lo = args.payload[1];
            const std::uint64_t mask_hi = args.payload[2];
            ScopedLockSet<ByteSpinlock, 2> g_slots(
                LockRank::Rank1_CapSlot, "notif_derive_send_slots", 0,
                &in.slot_ptr()->slot_lock(), &out.slot->slot_lock());
            if (!out.slot->is_null()) return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
            if (in.slot_ptr()->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            ByteSpinlockGuard g_cdt(notif->cdt_lock(), LockRank::Rank6_Cdt, "notif_derive_send_cdt");
            *out.slot = in.slot_ptr()->create_child<SendNotificationData>(
                req_rights, notif_cap->notification, mask_lo, mask_hi);
            return InvocationOutcome::capAttached();
        }

        case RecvNotificationOp::BindParent: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!notif_cap.has_right(ObjectRights::RecvNotification::BIND_PARENT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto notif_val = validate_notification_binding(in.slot_ptr(), args.payload[0], args.payload[1]);
            if (notif_val.error != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
            }
            int res = notif->bind_parent(in.slot_ptr(), notif_val.effective_mask);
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
        });
}

InvocationOutcome dispatch_send_notification_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<SendNotificationData, SendNotificationOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<SendNotificationData>& notif_cap, SendNotificationOp op) -> InvocationOutcome {
            if (!notif_cap->notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            auto* notif = notif_cap->notification.get();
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
        });
}

InvocationOutcome dispatch_recv_endpoint_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<RecvEndpointData, RecvEndpointOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<RecvEndpointData>& recv_cap, RecvEndpointOp op) -> InvocationOutcome {
            if (!recv_cap->endpoint) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            Endpoint* ep = recv_cap->endpoint.get();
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
            if (!req_rights.is_subset_of(recv_cap.rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t badge = args.payload[1];
            std::uint64_t mode = args.payload[2];
            if (mode != static_cast<std::uint64_t>(ChannelMode::BLOCKING) &&
                mode != static_cast<std::uint64_t>(ChannelMode::CALL_NONBLOCK)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            CapSlot* parent_slot = receiver.cdt_parent_slot();
            ScopedLockSet<ByteSpinlock, 2> g_slots(
                LockRank::Rank1_CapSlot, "ep_create_send_slots", 0,
                &parent_slot->slot_lock(), &out.slot->slot_lock());
            if (!out.slot->is_null()) return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
            if (parent_slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            ByteSpinlockGuard g_cdt(ep->cdt_lock(), LockRank::Rank6_Cdt, "ep_create_send_cdt");
            *out.slot = parent_slot->create_child<SendEndpointData>(
                req_rights, recv_cap->endpoint, badge, mode);
            return InvocationOutcome::capAttached();
        }

        case RecvEndpointOp::DeriveSendEndpoint: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!recv_cap.has_right(ObjectRights::RecvEndpoint::CREATE_SEND)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.pin.type() != CapType::SendEndpoint) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));

            const auto* parent_send = in.pin.as<SendEndpointData>();
            if (!parent_send || parent_send->endpoint != ep) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            CapRights req_rights{};
            if (!parse_cap_rights_arg(args.payload[0], req_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            req_rights.object = 0; // SendEndpoint defines no ObjectRights bits
            if (!req_rights.is_subset_of(in.pin.rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!CapRights::for_endpoint(req_rights.slot, req_rights.comm)
                     .is_subset_of(CapRights::for_endpoint(recv_cap.rights().slot, recv_cap.rights().comm))) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            std::uint64_t badge = args.payload[1];
            std::uint64_t mode = parent_send->mode;
            ScopedLockSet<ByteSpinlock, 2> g_slots(
                LockRank::Rank1_CapSlot, "ep_derive_send_slots", 0,
                &in.slot_ptr()->slot_lock(), &out.slot->slot_lock());
            if (!out.slot->is_null()) return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
            if (in.slot_ptr()->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            ByteSpinlockGuard g_cdt(ep->cdt_lock(), LockRank::Rank6_Cdt, "ep_derive_send_cdt");
            *out.slot = in.slot_ptr()->create_child<SendEndpointData>(
                req_rights, recv_cap->endpoint, badge, mode);
            return InvocationOutcome::capAttached();
        }

        case RecvEndpointOp::BindNotification: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!recv_cap.has_right(ObjectRights::RecvEndpoint::BIND_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto notif_val = validate_notification_binding(in.slot_ptr(), args.payload[0], args.payload[1]);
            if (notif_val.error != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
            }
            if (!ep->bind_notification(in.slot_ptr(), notif_val.effective_mask)) {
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
        });
}

} // namespace oz
