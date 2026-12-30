#include <cstdint>

#include <oz/SyscallNumbers.hpp>

#include "arch/x86_64/CpuContext.hpp"
#include "arch/x86_64/TrapFrame.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/ipc/DeferredSignalList.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/ipc/IpcPayload.hpp"
#include "core/Kernel.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/sched/Thread.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/Serial.hpp"
#include "hardware/x86_64.hpp"
#include "utils/utils.hpp"

namespace {

[[noreturn]] void dumpTrapAndHalt(const char* name, const oz::TrapFrame* tf) {
    oz::arch::disable_interrupts();
    if (!oz::try_claim_kernel_panic()) {
        oz::arch::halt_forever();
    }
    oz::x86_64::sendLAPICNmiAllExcludingSelf();
    for (std::uint32_t i = 0; i < 10000U; ++i) {
        __asm__ volatile("pause");
    }
    char hexStr[17];
    oz::hardware::Serial::writeStringUnlocked("\n\nEXCEPTION: ");
    oz::hardware::Serial::writeStringUnlocked(name ? name : "Unknown");
    oz::hardware::Serial::writeStringUnlocked("\nVector: 0x");
    oz::utils::to_hex(tf->trap_num, hexStr);
    oz::hardware::Serial::writeStringUnlocked(hexStr);
    oz::hardware::Serial::writeStringUnlocked("\nRIP: 0x");
    oz::utils::to_hex(tf->rip, hexStr);
    oz::hardware::Serial::writeStringUnlocked(hexStr);
    oz::hardware::Serial::writeStringUnlocked("\nCS: 0x");
    oz::utils::to_hex(tf->cs, hexStr);
    oz::hardware::Serial::writeStringUnlocked(hexStr);
    oz::hardware::Serial::writeStringUnlocked("\nRFLAGS: 0x");
    oz::utils::to_hex(tf->rflags, hexStr);
    oz::hardware::Serial::writeStringUnlocked(hexStr);
    oz::hardware::Serial::writeStringUnlocked("\nRSP: 0x");
    oz::utils::to_hex(tf->rsp, hexStr);
    oz::hardware::Serial::writeStringUnlocked(hexStr);
    oz::hardware::Serial::writeStringUnlocked("\nSS: 0x");
    oz::utils::to_hex(tf->ss, hexStr);
    oz::hardware::Serial::writeStringUnlocked(hexStr);
    oz::hardware::Serial::writeStringUnlocked("\nError Code: 0x");
    oz::utils::to_hex(tf->error_code, hexStr);
    oz::hardware::Serial::writeStringUnlocked(hexStr);
    oz::hardware::Serial::writeStringUnlocked("\nHALT.\n");
    while (true) { __asm__ volatile("cli; hlt"); }
}

const char* exceptionName(std::uint64_t vec) {
    switch (vec) {
        case 0:  return "#DE Divide Error";
        case 1:  return "#DB Debug";
        case 2:  return "NMI Interrupt";
        case 3:  return "#BP Breakpoint";
        case 4:  return "#OF Overflow";
        case 5:  return "#BR BOUND Range Exceeded";
        case 6:  return "#UD Invalid Opcode";
        case 7:  return "#NM Device Not Available";
        case 8:  return "#DF Double Fault";
        case 10: return "#TS Invalid TSS";
        case 11: return "#NP Segment Not Present";
        case 12: return "#SS Stack-Segment Fault";
        case 13: return "#GP General Protection";
        case 14: return "#PF Page Fault";
        case 16: return "#MF x87 Floating-Point Error";
        case 17: return "#AC Alignment Check";
        case 18: return "#MC Machine Check";
        case 19: return "#XM SIMD Floating-Point Exception";
        case 20: return "#VE Virtualization Exception";
        case 21: return "#CP Control Protection Exception";
        default: return "CPU Exception";
    }
}

oz::DispatchDecision handleCpuExceptionTrap(oz::TrapFrame* tf) {
    using namespace oz;
    std::uint64_t vec = tf->trap_num;

    // NMI(2), #DF(8), #MC(18) are system/fatal exceptions fixed to halt
    if (vec >= 32 || ((1u << static_cast<std::uint8_t>(vec)) & oz::USER_FAULT_EXCEPTION_MASK) == 0) {
        dumpTrapAndHalt(exceptionName(vec), tf);
    }

    if ((tf->cs & 3) == 0) {
        if (vec == 14) {
#ifdef OZ_DEBUG
            CpuLocal& cpu = get_cpu_local();
            if (cpu.test_pf_resume_rip != 0) {
                cpu.test_pf_occurred = true;
                tf->rip = cpu.test_pf_resume_rip;
                cpu.test_pf_resume_rip = 0;
                restore_kernel_trap_frame_and_iretq(tf);
            }
#endif
            std::uint64_t cr2;
            __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
            char hexStr[17];
            oz::hardware::Serial::writeStringUnlocked("\nCR2: 0x");
            oz::utils::to_hex(cr2, hexStr);
            oz::hardware::Serial::writeStringUnlocked(hexStr);
            dumpTrapAndHalt("#PF Kernel Page Fault", tf);
        }
        dumpTrapAndHalt(exceptionName(vec), tf);
    }

    Thread* current = oz::get_cpu_local().current_thread;
    if (!current) {
        dumpTrapAndHalt(exceptionName(vec), tf);
    }

    std::uint64_t fault_addr = 0;
    if (vec == 14) {
        __asm__ volatile("mov %%cr2, %0" : "=r"(fault_addr));
    }
    current->fault_addr = fault_addr;

    Endpoint* ep = current->resolve_fault_ep(static_cast<std::uint8_t>(vec));
    if (ep) {
        std::uint64_t fbadge = current->get_fault_badge();
        current->ipc_badge = fbadge;
        current->reply_grant_allowed = false;
        current->ipc_has_send_cap = false;
        current->ipc_send_flags = 0;

        Thread* pager = nullptr;
        DetachedCapSlot old_pager_wait{};
        {
            SpinlockGuard g_ep(ep->state_lock());
            pager = ep->pop_recv_waiter_locked();
            if (pager) {
                SpinlockGuard g_p(pager->state_lock());
                if (!pager->ipc_wait_cslot.is_null()) {
                    SpinlockGuard g_cdt(ep->cdt_lock(), "trap_pop_pager_cdt");
                    pager->ipc_wait_cslot.detach_into(old_pager_wait);
                }
            }
        }
        old_pager_wait.reset();

        if (pager) {
            consume_or_release_recv_placeholder(pager);
            IpcPayload fault_payload(vec, fault_addr, tf->error_code, tf->rip, tf->rsp, 0);
            set_ipc_message_result(pager, 0, fbadge, fault_payload);

            CallNode* root = (current->call_root != nullptr)
                                 ? current->call_root
                                 : static_cast<CallNode*>(current);
            current->call_root = root;
            current->call_next = pager;
            pager->call_prev = current;
            pager->call_next = nullptr;
            pager->call_root = root;
            pager->call_leaf = nullptr;
            root->call_leaf = pager;

            current->state = ThreadState::BlockedOnCall;
            current->blocking_ep = nullptr;
            oz::unblock_thread_raw(pager);
            return {pager};
        }

        DeferredSignalList deferred{};
        {
            SpinlockGuard g_ep(ep->state_lock());
            SpinlockGuard g_t(current->state_lock());
            current->state = ThreadState::BlockedOnCall;
            current->blocking_ep = ep;
            ep->add_send_waiter_locked(current);
            ep->collect_bound_notif_locked(deferred);
        }
        deferred.flush();

        std::uint64_t now = oz::x86_64::rdtsc();
        Thread* next = Kernel::instance().getScheduler().popSchedNodeAndReturnToCaller(
            current, current->get_active_sched(), UnwindReason::Blocked, now);
        return {next};
    }

    return suspend_current_on_unhandled_fault(current);
}

oz::DispatchDecision handleIRQTrap(std::uint8_t vector) {
    oz::Thread* current = oz::get_cpu_local().current_thread;

    auto* handler = oz::irq::getHandler(vector);
    if (!handler || handler->isMasked()) {
        oz::x86_64::notifyEndOfInterrupt();
        return {current};
    }

    handler->mask();
    oz::x86_64::notifyEndOfInterrupt();

    oz::DeferredSchedNotify deferred_notify{};
    handler->signalEventNotif(&deferred_notify);

    oz::SchedNode* target_sched = handler->get_bound_sched();
    if (!handler->is_domain_active() &&
        handler->virtual_sched.remaining_us > 0 &&
        handler->virtual_sched.get_lazy_delta() == 0 &&
        target_sched != nullptr &&
        target_sched->get_state() == oz::SchedNodeState::WAIT_START &&
        target_sched->get_caller() == nullptr &&
        target_sched->bound_base_cpu_id() == oz::INVALID_CPU_ID &&
        target_sched->is_dispatch_ready()) {
        oz::DispatchDecision dec = oz::Kernel::instance().getScheduler().pushIrqDomain(
            handler, current, target_sched, oz::x86_64::rdtsc());
        if (deferred_notify.target == target_sched) {
            deferred_notify.cancel();
        } else {
            deferred_notify.commit();
        }
        return dec;
    }

    deferred_notify.commit();
    return {current};
}

} // namespace

oz::DispatchDecision oz::suspend_current_on_unhandled_fault(oz::Thread* cur) {
    if (!cur) {
        return {nullptr};
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    std::uint64_t now = oz::x86_64::rdtsc();
    consume_or_release_recv_placeholder(cur);
    cleanup_ipc_send_slot(cur, /*allow_auto_revoke=*/false);
    cur->capture_fault_info();
    cur->state = ThreadState::BlockedOnFault;
    cur->notify_or_log_fault();

    if (SchedNode* b = cur->get_active_sched()) {
        Thread* next = sched.popSchedNodeAndReturnToCaller(cur, b, UnwindReason::Blocked, now);
        return {next};
    }

    return {nullptr};
}

extern "C" [[noreturn]] void handleTrap(oz::TrapFrame* tf) {
    using namespace oz;
    std::uint64_t vec = tf->trap_num;

    // Fatal IST exceptions (#DF, NMI, #MC) halt immediately without touching exec_lock
    if (vec == 2 && oz::is_kernel_panicking()) {
        oz::arch::halt_forever();
    }
    if (vec == 2 || vec == 8 || vec == 18) {
        dumpTrapAndHalt(exceptionName(vec), tf);
    }

    // Release Rank 0 exec_lock lock-free only when entering from CPL=3 user space
    if ((tf->cs & 3) == 3) {
        on_kernel_entry_from_user();
    } else {
        get_cpu_local().in_user_or_idle.store(0, std::impl::memory_order::relaxed);
        bool is_test_pf_probe = false;
#ifdef OZ_DEBUG
        is_test_pf_probe = (vec == 14 && get_cpu_local().test_pf_resume_rip != 0);
#endif
        if (vec < 32 && !is_test_pf_probe) {
            dumpTrapAndHalt(exceptionName(vec), tf);
        }
        ASSERT_NO_LOCKS_HELD();
    }

    DispatchDecision dec{};
    if (vec == 0xFF) {
        // LAPIC Spurious Interrupt: do NOT send EOI
        dec = {get_cpu_local().current_thread};
    } else if (vec == oz::x86_64::APIC_TIMER_VECTOR) {
        oz::x86_64::notifyEndOfInterrupt();
        dec = Kernel::instance().getScheduler().tick();
    } else if (vec == oz::x86_64::VEC_IPI_SYNC) {
        oz::x86_64::notifyEndOfInterrupt();
        poll_remote_ipis();
        dec = {get_cpu_local().current_thread};
    } else if (vec == oz::x86_64::IOMMU_FAULT_VECTOR) {
        oz::iommu::handle_fault_interrupt();
        oz::x86_64::notifyEndOfInterrupt();
        dec = {get_cpu_local().current_thread};
    } else if (vec <= 0xFF && oz::irq::isValidUserVector(static_cast<std::uint8_t>(vec))) {
        dec = handleIRQTrap(static_cast<std::uint8_t>(vec));
    } else if (vec >= 32) {
        // Covers VEC_IPI_RESCHED (EOI + return to dispatch/idle loop to observe stop_requested) and unmapped vectors
        oz::x86_64::notifyEndOfInterrupt();
        dec = {get_cpu_local().current_thread};
    } else {
        dec = handleCpuExceptionTrap(tf);
    }

    if (dec.next) {
        ASSERT_NO_LOCKS_HELD();
        dispatch_to_user(dec.next);
    }
    ASSERT_NO_LOCKS_HELD();
    enter_idle_loop();
}
