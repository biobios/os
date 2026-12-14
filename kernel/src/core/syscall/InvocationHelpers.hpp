#pragma once

#include "core/syscall/InvocationDispatch.hpp"
#include "core/syscall/SyscallHandlers.hpp"
#include "core/syscall/SyscallCommon.hpp"
#include "core/CapOperations.hpp"
#include "core/CNode.hpp"
#include "core/Thread.hpp"

namespace oz {

struct InputCapResult {
    Capability* slot{nullptr};
    CNode* parent_cnode{nullptr};
    int tier1_err{0};
};

// Validates r12 input Cap according to rax[5:4] (IpcSendCapMode).
// Note: Kernel object invocations do NOT require CommRights::GRANT on r12;
// only SendEndpoint virtual proxies enforce CommRights::GRANT at IPC boundary.
inline InputCapResult resolve_invocation_input_cap(
    Thread* ctx, const InvocationArgs& args, bool required) {
    if (args.send_cap_mode == IpcSendCapMode::NONE) {
        if (required) {
            return {nullptr, nullptr, SYS_ERR_INVALID};
        }
        return {nullptr, nullptr, 0};
    }
    if (args.send_cap_mode != IpcSendCapMode::COPY &&
        args.send_cap_mode != IpcSendCapMode::COPY_EXT) {
        return {nullptr, nullptr, SYS_ERR_INVALID};
    }
    if (args.send_cptr == CPTR_NULL) {
        return {nullptr, nullptr, SYS_ERR_INVALID_CPTR};
    }
    ResolvedSlot res = resolve_cslot(ctx, args.send_cptr);
    if (res.error != 0) {
        return {nullptr, nullptr, res.error};
    }
    if (!res.slot || res.slot->is_null()) {
        return {nullptr, nullptr, SYS_ERR_INVALID};
    }
    if (res.slot->type() == CapType::Placeholder) {
        return {nullptr, nullptr, SYS_ERR_INVALID_TYPE};
    }
    return {res.slot, res.parent_cnode, 0};
}

struct OutputSlotResult {
    Capability* slot{nullptr};
    CNode* parent_cnode{nullptr};
    int tier1_err{0};
};

// Pre-validates r13 output CSlot before any object-side side effects.
inline OutputSlotResult resolve_invocation_output_slot(
    Thread* ctx, const InvocationArgs& args, bool required) {
    if (args.recv_cptr == CPTR_NULL) {
        if (required) {
            return {nullptr, nullptr, SYS_ERR_INVALID_CPTR};
        }
        return {nullptr, nullptr, 0};
    }
    ResolvedSlot res = resolve_cslot(ctx, args.recv_cptr);
    if (res.error != 0) {
        return {nullptr, nullptr, res.error};
    }
    if (!res.parent_rights.has_object(ObjectRights::CNode::INSERT)) {
        return {nullptr, nullptr, SYS_ERR_PERM};
    }
    if (!res.slot) {
        return {nullptr, nullptr, SYS_ERR_INVALID_CPTR};
    }
    if (!res.slot->is_null()) {
        return {nullptr, nullptr, SYS_ERR_SLOT_OCCUPIED};
    }
    return {res.slot, res.parent_cnode, 0};
}

inline bool parse_cap_rights_arg(std::uint64_t raw, CapRights& out) {
    if ((raw >> 32) != 0) return false;
    out = CapRights::from_raw(static_cast<std::uint32_t>(raw));
    return true;
}

inline InvocationOutcome handle_object_derive(Thread* ctx, Capability* receiver_slot, const InvocationArgs& args) {
    // CapMode=00: self-derive from receiver_slot; CapMode=10/01: explicit parent in r12
    // payload[0] = requested_rights, payload[1] = badge, recv_cptr (r13) = dest_cptr
    if (!receiver_slot || receiver_slot->is_null()) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }

    auto in = resolve_invocation_input_cap(ctx, args, false);
    if (in.tier1_err != 0) {
        return InvocationOutcome::tier1Error(in.tier1_err);
    }
    auto out = resolve_invocation_output_slot(ctx, args, true);
    if (out.tier1_err != 0) {
        return InvocationOutcome::tier1Error(out.tier1_err);
    }

    Capability* parent_slot = in.slot ? in.slot : receiver_slot;
    CapRights requested_rights{};
    if (!parse_cap_rights_arg(args.payload[0], requested_rights)) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    std::uint64_t badge = args.payload[1];

    if (!cap_derive_slot(receiver_slot, parent_slot, out.slot, requested_rights, badge)) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    return InvocationOutcome::capAttached();
}

struct RecvSlotValidation {
    Capability* slot{nullptr};
    CNode*      parent_cnode{nullptr};
    int         error{0};
};

inline RecvSlotValidation validate_recv_slot(Thread* t, std::uint64_t recv_cptr) {
    if (recv_cptr == CPTR_NULL) {
        return {nullptr, nullptr, 0};
    }
    ResolvedSlot res = resolve_cslot(t, recv_cptr);
    if (res.error != 0) {
        return {nullptr, nullptr, res.error};
    }
    if (!res.parent_rights.has_object(ObjectRights::CNode::INSERT)) {
        return {nullptr, nullptr, SYS_ERR_PERM};
    }
    if (!res.slot) {
        return {nullptr, nullptr, SYS_ERR_INVALID_CPTR};
    }
    if (!res.slot->is_null()) {
        return {nullptr, nullptr, SYS_ERR_SLOT_OCCUPIED};
    }
    return {res.slot, res.parent_cnode, 0};
}

} // namespace oz
