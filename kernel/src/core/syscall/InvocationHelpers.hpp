#pragma once

#include <cstdint>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/SyscallNumbers.hpp>
#include "core/cap/CNode.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/ipc/IpcPayload.hpp"
#include "core/sched/Thread.hpp"
#include "core/syscall/InvocationDispatch.hpp"
#include "core/syscall/SyscallHandlers.hpp"

namespace oz {

struct InputCapResult {
    CapSlot slot{};   // 派生コピー済みのスタック CapSlot（未指定時は Null）
    int     tier1_err{0};

    [[nodiscard]] bool has_slot() const { return !slot.is_null(); }
    [[nodiscard]] CapSlot* slot_ptr() { return slot.is_null() ? nullptr : &slot; }
    [[nodiscard]] const CapSlot* slot_ptr() const { return slot.is_null() ? nullptr : &slot; }
};

struct ValidatedSendCap {
    CapSlot* slot{nullptr};
    int      tier1_err{0};
};

struct SendCapValidationOptions {
    bool allow_grant_reply{false};     // IpcReplyRecv のみ true
    bool require_cnode_remove{false};  // IpcReplyRecv の COPY_DELETE 時 true
    bool require_receiver_grant{true}; // IpcCall / Invocation は true
};

[[nodiscard]] inline ValidatedSendCap validate_ipc_send_cap(
    Thread* ctx,
    std::uint64_t send_cptr,
    const CapSlot* receiver_slot,
    const SendCapValidationOptions& opts) {
    if (opts.require_receiver_grant &&
        (!receiver_slot || receiver_slot->is_null() || !receiver_slot->rights().has(CommRights::GRANT))) {
        return {nullptr, SYS_ERR_PERM};
    }
    if (send_cptr == CPTR_NULL) {
        return {nullptr, SYS_ERR_INVALID_CPTR};
    }
    ResolvedSlot res = resolve_cslot(ctx, send_cptr);
    if (res.error != 0) {
        return {nullptr, res.error};
    }
    if (!res.slot || res.slot->is_null()) {
        return {nullptr, SYS_ERR_INVALID};
    }
    if (res.slot->type() == CapType::Placeholder) {
        return {nullptr, SYS_ERR_INVALID_TYPE};
    }
    if (opts.require_cnode_remove &&
        !res.parent_rights.has_object(ObjectRights::CNode::REMOVE)) {
        return {nullptr, SYS_ERR_PERM};
    }
    const bool has_grant =
        res.slot->rights().has(CommRights::GRANT) ||
        (opts.allow_grant_reply && res.slot->rights().has(CommRights::GRANT_REPLY));
    if (!res.slot->has_slot_right(SlotRights::DUPLICATE) || !has_grant) {
        return {nullptr, SYS_ERR_PERM};
    }
    return {res.slot, 0};
}

// Validates r12 input Cap according to rax[5:4] (IpcSendCapMode),
// enforcing the same CommRights::GRANT and SlotRights::DUPLICATE rules as SendEndpoint IPC.
inline InputCapResult resolve_invocation_input_cap(
    Thread* ctx, const CapSlot& receiver_slot, const InvocationArgs& args, bool required) {
    if (args.send_cap_mode == IpcSendCapMode::NONE) {
        if (required) {
            return {CapSlot{}, SYS_ERR_INVALID};
        }
        return {CapSlot{}, 0};
    }
    if (args.send_cap_mode != IpcSendCapMode::COPY &&
        args.send_cap_mode != IpcSendCapMode::COPY_EXT) {
        return {CapSlot{}, SYS_ERR_INVALID};
    }
    ValidatedSendCap val = validate_ipc_send_cap(ctx, args.send_cptr, &receiver_slot, {
        .allow_grant_reply = false,
        .require_cnode_remove = false,
        .require_receiver_grant = true,
    });
    if (val.tier1_err != 0) {
        return {CapSlot{}, val.tier1_err};
    }
    auto derived = val.slot->derive_unchecked();
    if (!derived) {
        return {CapSlot{}, SYS_ERR_INVALID_TYPE};
    }
    return {std::move(*derived), 0};
}

struct OutputSlotResult {
    CapSlot* slot{nullptr};
    int tier1_err{0};
};

[[nodiscard]] inline int require_no_input_cap(const InvocationArgs& args) {
    return (args.send_cap_mode != IpcSendCapMode::NONE)
               ? static_cast<int>(SYS_ERR_INVALID)
               : 0;
}

constexpr bool op_accepts_input_cap(RecvNotificationOp op) {
    return op == RecvNotificationOp::DeriveSendNotification ||
           op == RecvNotificationOp::BindParent;
}

constexpr bool op_accepts_input_cap(SendNotificationOp) {
    return false;
}

constexpr bool op_accepts_input_cap(RecvEndpointOp op) {
    return op == RecvEndpointOp::DeriveSendEndpoint ||
           op == RecvEndpointOp::BindNotification;
}

constexpr bool op_accepts_input_cap(SchedNodeOp op) {
    return op == SchedNodeOp::Switch || op == SchedNodeOp::BindNotif;
}

constexpr bool op_accepts_input_cap(IRQOp op) {
    return op == IRQOp::SetNotification ||
           op == IRQOp::SetBudgetNotif ||
           op == IRQOp::BindSchedNode;
}

constexpr bool op_accepts_input_cap(IommuGroupOp op) {
    return op == IommuGroupOp::BindIOAS ||
           op == IommuGroupOp::SetFaultNotification;
}

constexpr bool op_accepts_input_cap(DeviceOp op) {
    return op == DeviceOp::ConfigureMsi;
}

constexpr bool op_accepts_input_cap(PTOp op) {
    return op == PTOp::MapFrame || op == PTOp::MapTable;
}

constexpr bool op_accepts_input_cap(IOPTOp op) {
    return op == IOPTOp::MapFrame || op == IOPTOp::MapTable;
}

constexpr bool op_accepts_input_cap(TCBOp op) {
    return op == TCBOp::SetCSpace ||
           op == TCBOp::SetVSpace ||
           op == TCBOp::SetFaultEp ||
           op == TCBOp::SetFaultNotif ||
           op == TCBOp::BindSchedNode;
}

constexpr bool op_accepts_input_cap(IOPortOp) {
    return false;
}

constexpr bool op_accepts_input_cap(DeviceControlOp) {
    return false;
}

constexpr bool op_accepts_input_cap(RamOp) {
    return false;
}

constexpr bool op_accepts_input_cap(FrameOp) {
    return false;
}

template <typename OpEnum>
[[nodiscard]] inline int require_no_input_cap_unless_accepted(OpEnum op, const InvocationArgs& args) {
    return op_accepts_input_cap(op) ? 0 : require_no_input_cap(args);
}

template <typename OpEnum>
constexpr bool is_derive_op(std::uint64_t raw_op, OpEnum op) {
    if (raw_op == GENERIC_OP_DERIVE) {
        return true;
    }
    if constexpr (requires { OpEnum::Derive; }) {
        return op == OpEnum::Derive;
    } else {
        return false;
    }
}

// Pre-validates r13 output/recv CSlot before any object-side side effects.
[[nodiscard]] inline OutputSlotResult validate_recv_slot(
    Thread* t, std::uint64_t recv_cptr, bool required = false) {
    if (recv_cptr == CPTR_NULL) {
        if (required) {
            return {nullptr, SYS_ERR_INVALID_CPTR};
        }
        return {nullptr, 0};
    }
    ResolvedSlot res = resolve_cslot(t, recv_cptr);
    if (res.error != 0) {
        return {nullptr, res.error};
    }
    if (!res.parent_rights.has_object(ObjectRights::CNode::INSERT)) {
        return {nullptr, SYS_ERR_PERM};
    }
    if (!res.parent_cnode || !res.slot) {
        return {nullptr, SYS_ERR_INVALID_CPTR};
    }
    if (!res.slot->is_null()) {
        return {nullptr, SYS_ERR_SLOT_OCCUPIED};
    }
    return {res.slot, 0};
}

[[nodiscard]] inline OutputSlotResult resolve_invocation_output_slot(
    Thread* ctx, const InvocationArgs& args, bool required) {
    return validate_recv_slot(ctx, args.recv_cptr, required);
}

inline bool parse_cap_rights_arg(std::uint64_t raw, CapRights& out) {
    if ((raw >> 32) != 0) return false;
    out = CapRights::from_raw(static_cast<std::uint32_t>(raw));
    return true;
}

inline InvocationOutcome handle_object_derive(Thread* ctx, CapSlot& receiver_slot, const InvocationArgs& args) {
    // CapMode=00: self-derive from receiver_slot; CapMode=10/01: explicit parent in r12
    // payload[0] = requested_rights, payload[1] = badge/mask_lo, payload[2] = mask_hi, recv_cptr (r13) = dest_cptr
    if (receiver_slot.is_null()) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }

    auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, false);
    if (in.tier1_err != 0) {
        return InvocationOutcome::tier1Error(in.tier1_err);
    }
    auto out = resolve_invocation_output_slot(ctx, args, true);
    if (out.tier1_err != 0) {
        return InvocationOutcome::tier1Error(out.tier1_err);
    }

    CapSlot& parent_slot = in.has_slot() ? in.slot : receiver_slot;
    CapRights requested_rights{};
    if (!parse_cap_rights_arg(args.payload[0], requested_rights)) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    std::uint64_t badge = args.payload[1];
    std::uint64_t badge_hi = args.payload[2];

    auto derived = parent_slot.derive_via(receiver_slot, requested_rights, badge, badge_hi);
    if (!derived) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    *out.slot = std::move(*derived);
    return InvocationOutcome::capAttached();
}

template <typename CapDataT, typename OpEnum, typename HandlerFn>
inline InvocationOutcome dispatch_typed_invocation(
    Thread* ctx,
    CapSlot& receiver_slot,
    const InvocationArgs& args,
    HandlerFn&& handler) {
    if (!CapTraits<CapDataT>::matches(receiver_slot.type())) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto cap_opt = CapSlotRefOf<CapDataT>::try_from(receiver_slot);
    if (!cap_opt) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto cap = *cap_opt;
    const auto op = static_cast<OpEnum>(args.op);
    if (is_derive_op(args.op, op)) {
        return handle_object_derive(ctx, receiver_slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    return handler(cap, op);
}

} // namespace oz
