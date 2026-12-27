#include "core/syscall/InvocationHelpers.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/sched/CpuLocal.hpp"

namespace oz {

InvocationOutcome dispatch_cpu_control_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<CpuControlData, CpuControlOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<CpuControlData>& cc_cap, CpuControlOp op) -> InvocationOutcome {
            switch (op) {
                case CpuControlOp::GetCpuCount: {
                    if (!cc_cap.has_right(ObjectRights::CpuControl::READ_INFO)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    return InvocationOutcome::payloadOnly(IpcPayload(
                        0,
                        static_cast<std::uint64_t>(online_cpu_count()),
                        0ULL));
                }

                case CpuControlOp::CreateCore: {
                    auto out = resolve_invocation_output_slot(ctx, args, true);
                    if (out.tier1_err != 0) {
                        return InvocationOutcome::tier1Error(out.tier1_err);
                    }
                    if (!cc_cap.has_right(ObjectRights::CpuControl::CREATE_CORE) ||
                        !cc_cap.has_slot_right(SlotRights::DUPLICATE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] >= oz::x86_64::MAX_CPUS) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    const auto cpu_id = static_cast<std::uint32_t>(args.payload[0]);
                    if (cpu_id >= online_cpu_count() || get_cpu_local_by_id(cpu_id) == nullptr) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    CapRights parent_r = cc_cap.rights();
                    CapRights child_rights = CapRights::for_cpu_core(
                        parent_r.slot, parent_r.comm, ObjectRights::CpuCore::ALL);
                    CapSlot* parent_slot = receiver.cdt_parent_slot();
                    auto g_slots = lock_set_ordered(
                        "cc_create_core_slots",
                        parent_slot->slot_lock(), out.slot->slot_lock());
                    if (!out.slot->is_null()) {
                        return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
                    }
                    if (parent_slot->is_null()) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    SpinlockGuard g_cdt(cpu_irq_cdt_root_ptr()->cdt_lock(), "cc_create_core_cdt");
                    *out.slot = parent_slot->create_child<CpuCoreData>(child_rights, cpu_id);
                    return InvocationOutcome::capAttached();
                }

                default:
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
        });
}

InvocationOutcome dispatch_cpu_core_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<CpuCoreData, CpuCoreOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<CpuCoreData>& core_cap, CpuCoreOp op) -> InvocationOutcome {
            const std::uint32_t cpu_id = core_cap->cpu_id;
            CpuLocal* target_cpu = get_cpu_local_by_id(cpu_id);
            if (!target_cpu) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            switch (op) {
                case CpuCoreOp::GetInfo: {
                    if (!core_cap.has_right(ObjectRights::CpuCore::READ_INFO)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    const std::uint64_t flags = (cpu_id == 0) ? CpuCoreFlags::BSP : 0ULL;
                    return InvocationOutcome::payloadOnly(IpcPayload(
                        0,
                        static_cast<std::uint64_t>(cpu_id),
                        static_cast<std::uint64_t>(target_cpu->lapic_id),
                        flags));
                }

                case CpuCoreOp::BindBaseSched: {
                    auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
                    if (in.tier1_err != 0) {
                        return InvocationOutcome::tier1Error(in.tier1_err);
                    }
                    if (!core_cap.has_right(ObjectRights::CpuCore::BIND_BASE_SCHED)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    const int err = bind_cpu_base_sched(cpu_id, in.slot_ptr());
                    return InvocationOutcome::payloadOnly(IpcPayload(err));
                }

                case CpuCoreOp::CreateIrqHandler: {
                    auto out = resolve_invocation_output_slot(ctx, args, true);
                    if (out.tier1_err != 0) {
                        return InvocationOutcome::tier1Error(out.tier1_err);
                    }
                    if (!core_cap.has_right(ObjectRights::CpuCore::CREATE_IRQ) ||
                        !core_cap.has_slot_right(SlotRights::DUPLICATE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    if (args.payload[0] > 0xFFULL) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    const auto vec = static_cast<std::uint8_t>(args.payload[0]);
                    if (!oz::irq::isValidUserVector(vec)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    IRQHandler* handler = oz::irq::getPerCpuHandler(cpu_id, vec);
                    if (!handler) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    CapRights parent_r = core_cap.rights();
                    CapRights child_rights = CapRights::for_irq_handler(
                        parent_r.slot, parent_r.comm, ObjectRights::IRQHandler::ALL);
                    CapSlot* parent_slot = receiver.cdt_parent_slot();
                    auto g_slots = lock_set_ordered(
                        "core_create_irq_slots",
                        parent_slot->slot_lock(), out.slot->slot_lock());
                    if (!out.slot->is_null()) {
                        return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
                    }
                    if (parent_slot->is_null()) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    SpinlockGuard g_cdt(cpu_irq_cdt_root_ptr()->cdt_lock(), "core_create_irq_cdt");
                    *out.slot = parent_slot->create_child<IRQHandlerData>(
                        child_rights, static_cast<std::uint64_t>(vec), handler);
                    return InvocationOutcome::capAttached();
                }

                default:
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
        });
}

} // namespace oz
