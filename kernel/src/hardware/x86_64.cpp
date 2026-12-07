#include "hardware/x86_64.hpp"

#include <cstdint>
#include <cstddef>

#include "memory/Address.hpp"
#include "utils/utils.hpp"
#include "arch/x86_64/TrapFrame.hpp"
#include "core/CpuLocal.hpp"
#include "core/IRQDispatch.hpp"
#include "core/IRQHandler.hpp"
#include "core/Thread.hpp"
#include "core/Syscall.hpp"
#include "core/Channel.hpp"
#include "core/SavedInterruptFrame.hpp"
#include "core/Scheduler.hpp"
#include "core/Kernel.hpp"
#include "core/KernelUtils.hpp"
#include "core/syscall/SyscallCommon.hpp"

namespace {
    alignas(16) std::uint64_t gdt[8] = {
        0x0000000000000000, /* 0: NULL descriptor */
        0x00af9a000000ffff, /* 1: Kernel Code 64-bit */
        0x00cf93000000ffff, /* 2: Kernel Data */
        0x00cffa000000ffff, /* 3: User Code 32-bit (for sysret) */
        0x00cff2000000ffff, /* 4: User Data */
        0x00affa000000ffff, /* 5: User Code 64-bit */
        0x0000000000000000, /* 6: TSS Low */
        0x0000000000000000  /* 7: TSS High */
    };
    oz::x86_64::TaskStateSegment tss = {};
}

void oz::x86_64::initGDTR() {
    std::uint64_t tss_addr = reinterpret_cast<std::uint64_t>(&tss);
    std::uint64_t base_low = tss_addr & 0xffff;
    std::uint64_t base_mid = (tss_addr >> 16) & 0xff;
    std::uint64_t base_high = (tss_addr >> 24) & 0xff;
    std::uint64_t base_upper32 = tss_addr >> 32;

    gdt[6] = 0x0000890000000067 | (base_low << 16) | (base_mid << 32) | (base_high << 56);
    gdt[7] = base_upper32;
    tss.iomap_base = sizeof(tss);
    tss.ist[0] = oz::getDfIstStackTop();

    // GDTR requires 10 bytes: 2 bytes limit, 8 bytes base
    #pragma pack(push, 1)
    struct {
        std::uint16_t limit;
        std::uint64_t base;
    } gdtr;
    #pragma pack(pop)
    
    gdtr.limit = sizeof(gdt) - 1;
    gdtr.base = reinterpret_cast<std::uint64_t>(gdt);

    __asm__ volatile("lgdt %[gdtr]" ::[gdtr] "m"(gdtr));

    __asm__ volatile(
        "movw %[ds], %%ax\n"
        "movw %%ax, %%ds\n"
        "movw %%ax, %%es\n"
        "movw %%ax, %%ss\n"
        "xorl %%eax, %%eax\n"
        "movw %%ax, %%fs\n"
        "movw %%ax, %%gs\n" ::
            [ds] "i" (KERNEL_DS)
            : "%eax");

    std::uint64_t dummy;
    __asm__ volatile(
        "pushq %[selector]\n"
        "leaq 1f(%%rip), %[dummy]\n"
        "pushq %[dummy]\n"
        "lretq\n"
        "1:"
        : [dummy] "=r"(dummy)
        : [selector] "i"(KERNEL_CS));

    __asm__ volatile("ltr %%ax" :: "a"(TSS_SELECTOR));
}

void oz::x86_64::setKernelStack(std::uint64_t rsp) {
    tss.rsp0 = rsp;
}

namespace {
    struct InterruptDescriptor {
        std::uint16_t offset_00_15;
        std::uint16_t segment_selector;
        std::uint16_t flags;
        std::uint16_t offset_16_31;
        std::uint32_t offset_32_63;
        std::uint32_t reserved;
    };

    InterruptDescriptor idt[oz::x86_64::MAX_INTERRUPTS_COUNT];

    [[noreturn]] void dumpTrapAndHalt(const char* name, const oz::TrapFrame* tf) {
        char hexStr[17];
        dprint("\n\nEXCEPTION: ");
        dprint(name ? name : "Unknown");
        dprint("\nVector: 0x");
        oz::utils::to_hex(tf->trap_num, hexStr);
        dprint(hexStr);
        dprint("\nRIP: 0x");
        oz::utils::to_hex(tf->rip, hexStr);
        dprint(hexStr);
        dprint("\nCS: 0x");
        oz::utils::to_hex(tf->cs, hexStr);
        dprint(hexStr);
        dprint("\nRFLAGS: 0x");
        oz::utils::to_hex(tf->rflags, hexStr);
        dprint(hexStr);
        dprint("\nRSP: 0x");
        oz::utils::to_hex(tf->rsp, hexStr);
        dprint(hexStr);
        dprint("\nSS: 0x");
        oz::utils::to_hex(tf->ss, hexStr);
        dprint(hexStr);
        dprint("\nError Code: 0x");
        oz::utils::to_hex(tf->error_code, hexStr);
        dprint(hexStr);
        dprint("\nHALT.\n");
        while (true) { __asm__ volatile("cli; hlt"); }
    }

    const char* exceptionName(std::uint64_t vec) {
        switch (vec) {
            case 0:  return "#DE Divide Error";
            case 6:  return "#UD Invalid Opcode";
            case 8:  return "#DF Double Fault";
            case 13: return "#GP General Protection";
            case 14: return "#PF Page Fault";
            case 17: return "#AC Alignment Check";
            default: return "CPU Exception";
        }
    }

    oz::DispatchDecision handlePageFaultTrap(oz::TrapFrame* tf) {
        using namespace oz;
        std::uint64_t cr2;
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

        std::uint64_t error_code = tf->error_code;
        std::uint64_t rip = tf->rip;
        std::uint64_t cs  = tf->cs;
        std::uint64_t rsp = tf->rsp;

        if ((cs & 3) == 0) {
            char hexStr[17];
            dprint("\nCR2: 0x");
            oz::utils::to_hex(cr2, hexStr);
            dprint(hexStr);
            dumpTrapAndHalt("#PF Kernel Page Fault", tf);
        }

        Thread* current = oz::get_cpu_local().current_thread;
        if (current && current->fault_ep) {
            Endpoint* ep = current->fault_ep;
            current->fault_addr = cr2;
            current->ipc_badge = current->fault_badge;
            current->ipc_has_grant = false;
            current->reply_grant_allowed = false;
            current->ipc_has_send_cap = false;
            current->ipc_send_flags = 0;

            Thread* pager = ep->pop_recv_waiter();
            while (pager && (pager->is_dead() || pager->pml4_phys.get() == 0)) {
                pager->blocking_ep = nullptr;
                consume_or_release_recv_placeholder(pager);
                pager = ep->pop_recv_waiter();
            }

            if (pager) {
                pager->blocking_ep = nullptr;
                consume_or_release_recv_placeholder(pager);
                IpcPayload pf_payload(0, cr2, error_code, rip, rsp);
                set_ipc_message_result(pager, 0, current->fault_badge, pf_payload);

                CallNode* root = (current->call_root != nullptr)
                                     ? current->call_root
                                     : static_cast<CallNode*>(current);
                Baton* b = current->get_active_baton();
                current->call_root = root;
                current->call_next = pager;
                pager->call_prev = current;
                pager->call_next = nullptr;
                pager->call_root = root;
                if (b) {
                    b->thread = pager;
                }

                current->state = ThreadState::BlockedOnCall;
                current->blocking_ep = nullptr;
                oz::unblock_thread_raw(pager);
                return {pager, DispatchMode::Normal};
            }

            current->state = ThreadState::BlockedOnCall;
            current->blocking_ep = ep;
            ep->add_send_waiter(current);

            if (ep->get_bound_notification()) {
                ep->get_bound_notification()->signal(ep->get_bound_badge());
            }

            if (current->is_irq_handling()) {
                return Kernel::instance().getScheduler().demoteIrqOnBlockOrExit(current->get_active_baton(), false);
            }

            std::uint64_t now = oz::x86_64::rdtsc();
            Thread* next = Kernel::instance().getScheduler().popBatonAndReturnToCaller(
                current, current->get_active_baton(), SchedReason::BLOCKED, now);
            return {next, DispatchMode::Normal};
        }

        if (current) {
            dprint("[Kernel] Unhandled user #PF without fault_ep: CR2=0x");
            char hexBuf[17];
            oz::utils::to_hex(cr2, hexBuf);
            dprint(hexBuf);
            dprint(" RIP=0x");
            oz::utils::to_hex(rip, hexBuf);
            dprint(hexBuf);
            dprint("\n\r");
            return terminate_current_on_unhandled_fault(current, 14);
        }

        dumpTrapAndHalt("#PF Page Fault", tf);
    }

    oz::DispatchDecision handleIRQTrap(std::uint8_t vector) {
        oz::Thread* current = oz::get_cpu_local().current_thread;

        auto* handler = oz::irq::getHandler(vector);
        if (!handler) {
            oz::x86_64::notifyEndOfInterrupt();
            return {current, oz::DispatchMode::Normal};
        }

        if (handler->isMasked()) {
            handler->setPending(true);
            oz::x86_64::notifyEndOfInterrupt();
            return {current, oz::DispatchMode::Normal};
        }

        handler->mask();
        oz::x86_64::notifyEndOfInterrupt();

        if (handler->virtual_baton.remaining == 0) {
            handler->setPending(true);
            oz::cdt_revoke_children(&handler->ep_cap_root);
            handler->notifyBudgetExhausted();
            return {current, oz::DispatchMode::Normal};
        }

        if (handler->inflight_handler != nullptr) {
            handler->setPending(true);
            return {current, oz::DispatchMode::Normal};
        }

        oz::Thread* handler_thread = handler->irq_endpoint.pop_recv_waiter();
        if (!handler_thread || handler_thread->is_dead() || handler_thread->pml4_phys.get() == 0) {
            if (handler_thread) {
                handler_thread->blocking_ep = nullptr;
                consume_or_release_recv_placeholder(handler_thread);
            }
            handler->setPending(true);
            return {current, oz::DispatchMode::Normal};
        }

        handler_thread->blocking_ep = nullptr;
        consume_or_release_recv_placeholder(handler_thread);
        handler->inflight_handler = handler_thread;

        std::uint32_t rem_ticks = oz::x86_64::getLAPICCurrentCount();
        std::uint64_t entry_tsc = oz::x86_64::rdtsc();

        oz::Baton* irq_baton = &handler->virtual_baton;
        irq_baton->saved_frame.interrupted_context = current;
        irq_baton->saved_frame.lapic_remaining_ticks = rem_ticks;
        irq_baton->saved_frame.lapic_initial_ticks = oz::x86_64::usToLAPICTicksClamped(irq_baton->remaining);
        irq_baton->saved_frame.entry_tsc = entry_tsc;
        irq_baton->saved_frame.irq_vector = vector;
        irq_baton->saved_frame.target_replaced = false;

        irq_baton->prev_nested_irq_baton = oz::g_current_irq_baton;
        oz::g_current_irq_baton = irq_baton;

        handler->virtual_root.is_virtual_irq = true;
        handler->virtual_root.own_baton = irq_baton;
        handler->virtual_root.call_root = &handler->virtual_root;
        handler->virtual_root.call_next = handler_thread;

        handler_thread->call_prev = &handler->virtual_root;
        handler_thread->call_next = nullptr;
        handler_thread->call_root = &handler->virtual_root;

        irq_baton->thread = handler_thread;
        irq_baton->state = oz::BatonState::RUNNING;

        oz::x86_64::setLAPICOneShot(irq_baton->remaining, oz::x86_64::APIC_TIMER_VECTOR);

        handler_thread->state = oz::ThreadState::Runnable;
        oz::set_ipc_message_result(handler_thread, 0, vector, oz::IpcPayload(vector));

        return {handler_thread, oz::DispatchMode::IrqPreempt};
    }
}

oz::DispatchDecision oz::terminate_current_on_unhandled_fault(oz::Thread* cur, std::uint64_t vec) {
    if (!cur) {
        return {nullptr, DispatchMode::Normal};
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    std::uint64_t now = oz::x86_64::rdtsc();
    cur->state = ThreadState::Dead;
    consume_or_release_recv_placeholder(cur);
    cleanup_ipc_send_slot(cur);

    for (std::size_t i = 0; i < 256; ++i) {
        if (g_irq_handlers[i].inflight_handler == cur) {
            g_irq_handlers[i].inflight_handler = nullptr;
        }
    }

    if (cur->call_prev != nullptr && cur->call_prev->is_virtual_irq) {
        return sched.perform_irq_timeout_unwind(cur->get_active_baton());
    }

    if (cur->call_prev != nullptr || cur->call_next != nullptr) {
        if (teardown_call_chain_on_death(cur, true)) {
            DispatchDecision dec = sched.takePendingDestructionDecision();
            if (dec.next || g_current_irq_baton != nullptr || dec.mode == DispatchMode::IrqResume) {
                return dec;
            }
        }
        dumpTrapAndHalt(exceptionName(vec), &cur->trap_frame);
    }

    Baton* b = cur->get_active_baton();
    if (cur->own_baton == b) cur->own_baton = nullptr;
    if (b) {
        Thread* next = sched.popBatonAndReturnToCaller(cur, b, SchedReason::FAULT, now, vec, true, true);
        if (next) {
            return {next, DispatchMode::Normal};
        }
    }

    dumpTrapAndHalt(exceptionName(vec), &cur->trap_frame);
}

extern "C" [[noreturn]] void handleTrap(oz::TrapFrame* tf) {
    using namespace oz;
    DispatchDecision dec{};
    std::uint64_t vec = tf->trap_num;

    if (vec == 0xFF) {
        // LAPIC Spurious Interrupt: do NOT send EOI
        dec = {get_cpu_local().current_thread, DispatchMode::Normal};
    } else if (vec == oz::x86_64::APIC_TIMER_VECTOR) {
        oz::x86_64::notifyEndOfInterrupt();
        dec = Kernel::instance().getScheduler().tick();
    } else if (vec >= 33 && vec <= 254) {
        dec = handleIRQTrap(static_cast<std::uint8_t>(vec));
    } else if (vec >= 32) {
        oz::x86_64::notifyEndOfInterrupt();
        dec = {get_cpu_local().current_thread, DispatchMode::Normal};
    } else if (vec == 14) {
        dec = handlePageFaultTrap(tf);
    } else {
        if ((tf->cs & 3) == 3) {
            dec = terminate_current_on_unhandled_fault(get_cpu_local().current_thread, vec);
        } else {
            dumpTrapAndHalt(exceptionName(vec), tf);
        }
    }

    if (dec.next) {
        dispatch_to_user(dec.next, dec.mode);
    }
    enter_idle_loop();
}

void oz::x86_64::setInterruptDescriptor(std::uint8_t index, void* handler, std::uint8_t ist) {
    idt[index].offset_00_15 = reinterpret_cast<std::uint64_t>(handler) & 0xffff;
    idt[index].segment_selector = KERNEL_CS;
    idt[index].flags = static_cast<std::uint16_t>(0x8e00U | (ist & 0x7U));
    idt[index].offset_16_31 = (reinterpret_cast<std::uint64_t>(handler) >> 16) & 0xffff;
    idt[index].offset_32_63 = (reinterpret_cast<std::uint64_t>(handler) >> 32) & 0xffffffff;
    idt[index].reserved = 0;
}

void oz::x86_64::initIDTR() {
    for (std::size_t i = 0; i < MAX_INTERRUPTS_COUNT; i++) {
        setInterruptDescriptor(static_cast<std::uint8_t>(i), oz::trap_stub_table[i], (i == 8) ? 1 : 0);
    }

    volatile std::uint64_t idtr[2];
    idtr[0] = (reinterpret_cast<std::uint64_t>(&idt) << 16) | (sizeof(idt) - 1);
    idtr[1] = (reinterpret_cast<std::uint64_t>(&idt) >> 48);
    __asm__ volatile("lidt %[idtr]" ::[idtr] "m"(idtr));
}

constexpr std::uint64_t END_OF_INTERRUPT_REGISTER_ADDR = oz::DIRECT_MAP_OFFSET + 0xfee000b0ULL;
__attribute__((no_caller_saved_registers))
void oz::x86_64::notifyEndOfInterrupt() {
    *reinterpret_cast<volatile std::uint32_t*>(END_OF_INTERRUPT_REGISTER_ADDR) = 0;
}

void oz::x86_64::setPageMap(const void* map) {
    volatile std::uint64_t pBuf = reinterpret_cast<std::uint64_t>(map);
    __asm__ volatile(
        "movq %0, %%cr3"
        ::"r"(pBuf)
    );
}

void oz::x86_64::enableSSE() {
    __asm__ volatile(
        "movq %%cr0, %%rax\n"
        "andq $-5, %%rax\n" // Clear CR0.EM (bit 2)
        "orq $2, %%rax\n"   // Set CR0.MP (bit 1)
        "movq %%rax, %%cr0\n"
        "movq %%cr4, %%rax\n"
        "orq $1536, %%rax\n" // Set CR4.OSFXSR (bit 9) & CR4.OSXMMEXCPT (bit 10)
        "movq %%rax, %%cr4\n"
        :
        :
        : "%rax"
    );
}

std::uint8_t oz::x86_64::readIO8(std::uint16_t addr) {
    std::uint8_t value;
    __asm__ volatile(
        "inb %%dx, %%al\n"
        : "=a"(value) : "d"(addr)
    );
    return value;
}

std::uint16_t oz::x86_64::readIO16(std::uint16_t addr) {
    std::uint16_t value;
    __asm__ volatile(
        "inw %%dx, %%ax\n"
        : "=a"(value) : "d"(addr)
    );
    return value;
}

std::uint32_t oz::x86_64::readIO32(std::uint16_t addr) {
    std::uint32_t value;
    __asm__ volatile(
        "inl %%dx, %%eax\n"
        : "=a"(value) : "d"(addr)
    );
    return value;
}

void oz::x86_64::writeIO8(std::uint16_t addr, std::uint8_t value) {
    __asm__ volatile(
        "outb %[value], %[addr]"
        :: [value]"a"(value), [addr]"d"(addr)
    );
}

void oz::x86_64::writeIO16(std::uint16_t addr, std::uint16_t value) {
    __asm__ volatile(
        "outw %[value], %[addr]"
        :: [value]"a"(value), [addr]"d"(addr)
    );
}

void oz::x86_64::writeIO32(std::uint16_t addr, std::uint32_t value) {
    __asm__ volatile(
        "outl %[value], %[addr]"
        :: [value]"a"(value), [addr]"d"(addr)
    );
}



std::uint8_t oz::x86_64::getLocalAPICID() {
    std::uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(eax));
    return static_cast<std::uint8_t>(ebx >> 24);
}

static std::uint64_t s_lapic_ticks_per_us = 100;
static std::uint64_t s_tsc_ticks_per_us = 1000;

void oz::x86_64::calibrateTimers() {
    volatile std::uint32_t* divide_config = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee003e0ULL);
    *divide_config = 0x3; // Divide by 16

    volatile std::uint32_t* lvt_timer = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00320ULL);
    *lvt_timer = (1 << 16) | APIC_TIMER_VECTOR; // Masked, One-shot mode

    volatile std::uint32_t* initial_count = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00380ULL);
    volatile std::uint32_t* current_count = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00390ULL);

    // Disable speaker, set gate low (Port 0x61 bit 0 & 1 = 0)
    std::uint8_t p61 = oz::x86_64::readIO8(0x61);
    oz::x86_64::writeIO8(0x61, static_cast<std::uint8_t>(p61 & 0xFC));

    // PIT Channel 2, mode 0 (interrupt on terminal count), binary, access LSB then MSB
    oz::x86_64::writeIO8(0x43, 0b10110000);
    std::uint16_t pit_count = 11932; // ~10ms (1193182 Hz / 100)
    oz::x86_64::writeIO8(0x42, static_cast<std::uint8_t>(pit_count & 0xFF));
    oz::x86_64::writeIO8(0x42, static_cast<std::uint8_t>((pit_count >> 8) & 0xFF));

    // Start LAPIC timer with max count
    *initial_count = 0xFFFFFFFF;
    std::uint64_t tsc_start = oz::x86_64::rdtsc();

    // Start PIT counter: gate high
    p61 = oz::x86_64::readIO8(0x61);
    oz::x86_64::writeIO8(0x61, static_cast<std::uint8_t>((p61 & 0xFC) | 0x01));

    // Wait until PIT counter reaches 0 (Port 0x61 bit 5 goes high)
    while ((oz::x86_64::readIO8(0x61) & 0x20) == 0) {
        __asm__ volatile("pause");
    }

    std::uint64_t tsc_end = oz::x86_64::rdtsc();
    std::uint32_t lapic_rem = *current_count;
    *initial_count = 0; // Stop LAPIC timer

    // Reset Port 0x61
    oz::x86_64::writeIO8(0x61, static_cast<std::uint8_t>(p61 & 0xFC));

    std::uint64_t lapic_ticks_in_10ms = 0xFFFFFFFFULL - lapic_rem;
    std::uint64_t tsc_ticks_in_10ms = tsc_end - tsc_start;

    s_lapic_ticks_per_us = lapic_ticks_in_10ms / 10000;
    if (s_lapic_ticks_per_us == 0) s_lapic_ticks_per_us = 1;

    s_tsc_ticks_per_us = tsc_ticks_in_10ms / 10000;
    if (s_tsc_ticks_per_us == 0) s_tsc_ticks_per_us = 1;

    dprint("[LAPIC] Calibrated lapic_ticks_per_us: ");
    char b1[20];
    oz::utils::to_hex(s_lapic_ticks_per_us, b1);
    dprint(b1);
    dprint(", tsc_ticks_per_us: ");
    oz::utils::to_hex(s_tsc_ticks_per_us, b1);
    dprint(b1);
    dprint("\n\r");
}

std::uint32_t oz::x86_64::usToLAPICTicksClamped(std::uint64_t time_budget_us) {
    if (time_budget_us == 0) {
        return 0;
    }
    std::uint64_t tpu = s_lapic_ticks_per_us ? s_lapic_ticks_per_us : 1;
    std::uint64_t max_us = 0xFFFFFFFFULL / tpu;
    if (time_budget_us > max_us) {
        return 0xFFFFFFFFU;
    }
    std::uint64_t ticks = time_budget_us * tpu;
    return static_cast<std::uint32_t>(ticks == 0 ? 1 : ticks);
}

void oz::x86_64::setLAPICOneShot(std::uint64_t time_budget_us, std::uint8_t vector) {
    volatile std::uint32_t* lvt_timer = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00320ULL);
    volatile std::uint32_t* initial_count = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00380ULL);

    std::uint32_t ticks = usToLAPICTicksClamped(time_budget_us);
    if (ticks == 0) {
        *initial_count = 0;
        *lvt_timer = (1 << 16) | vector; // Masked
        return;
    }

    // Unmask, One-Shot mode (bits 17-18 = 0)
    *lvt_timer = vector;
    *initial_count = ticks;
}

void oz::x86_64::setLAPICRemainingTicks(std::uint32_t ticks, std::uint8_t vector) {
    volatile std::uint32_t* lvt_timer = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00320ULL);
    volatile std::uint32_t* initial_count = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00380ULL);

    if (ticks == 0) {
        *initial_count = 0;
        *lvt_timer = (1 << 16) | vector; // Masked
        return;
    }

    *lvt_timer = vector;
    *initial_count = ticks;
}

std::uint32_t oz::x86_64::getLAPICCurrentCount() {
    volatile std::uint32_t* current_count = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00390ULL);
    return *current_count;
}

void oz::x86_64::sendLAPICIPI(std::uint8_t vector) {
    volatile std::uint32_t* icr_low = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00300ULL);
    *icr_low = (vector & 0xFF) | (1 << 14) | (1 << 18);
}

static bool s_external_irq_masked = false;

void oz::x86_64::maskExternalInterrupts() {
    s_external_irq_masked = true;
    // Set LAPIC TPR to mask all interrupts with priority lower than APIC_TIMER_VECTOR (vector 32)
    // Priority class is vector >> 4. Vector 32 is class 2, external IRQs (33+) are class 2 or higher.
    // Setting TPR to 0xFF masks all external interrupts except NMI.
    // However we want vector 32 to fire, so TPR = 0x20 would allow vector 32 (if vector 32 is class 2, APIC TPR allows > TPR)
    // But TPR suppresses priority <= (TPR >> 4). So TPR = 0x20 suppresses vector 0-31, but allows 32.
    // To suppress 33-255 while allowing 32, since 32 and 33-47 might share priority class 2,
    // software gating via s_external_irq_masked is safest and portable.
}

void oz::x86_64::unmaskExternalInterrupts() {
    s_external_irq_masked = false;
}

bool oz::x86_64::isExternalInterruptsMasked() {
    return s_external_irq_masked;
}

void oz::x86_64::stopLAPICTimer() {
    volatile std::uint32_t* lvt_timer = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00320ULL);
    volatile std::uint32_t* initial_count = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee00380ULL);
    *initial_count = 0;
    *lvt_timer = (1 << 16) | APIC_TIMER_VECTOR; // Masked
}

std::uint64_t oz::x86_64::getTSCTicksPerUs() {
    return s_tsc_ticks_per_us;
}

std::uint64_t oz::x86_64::getLAPICTicksPerUs() {
    return s_lapic_ticks_per_us;
}

void oz::x86_64::initAPICTimer(std::uint8_t interrupt_vector) {
    std::uintptr_t apic_base = oz::DIRECT_MAP_OFFSET + 0xfee00000ULL;
    volatile std::uint32_t* divide_config = reinterpret_cast<volatile std::uint32_t*>(apic_base + 0x3e0);

    // Set divide config to 16
    *divide_config = 0x3;

    // Calibrate timers via PIT
    calibrateTimers();

    // Default: stopped / masked until sys_donate_time sets it
    stopLAPICTimer();
}

