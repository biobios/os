#include "hardware/x86_64.hpp"
#include "hardware/IOMMU.hpp"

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
#include "core/Endpoint.hpp"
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
    tss.ist[1] = oz::getNmiIstStackTop();
    tss.ist[2] = oz::getMcIstStackTop();

    // GDTR requires 10 bytes: 2 bytes limit, 8 bytes base
    #pragma pack(push, 1)
    struct {
        std::uint16_t limit;
        std::uint64_t base;
    } gdtr;
    #pragma pack(pop)
    
    gdtr.limit = sizeof(gdt) - 1;
    gdtr.base = reinterpret_cast<std::uint64_t>(gdt);

    __asm__ volatile("lgdt %[gdtr]" ::[gdtr] "m"(gdtr) : "memory");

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

    __asm__ volatile("ltr %%ax" :: "a"(TSS_SELECTOR) : "memory");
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
                std::uint64_t cr2;
                __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
                char hexStr[17];
                dprint("\nCR2: 0x");
                oz::utils::to_hex(cr2, hexStr);
                dprint(hexStr);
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
        if (ep && ep->is_server_alive()) {
            std::uint64_t fbadge = current->get_fault_badge();
            current->ipc_badge = fbadge;
            current->ipc_has_grant = false;
            current->reply_grant_allowed = false;
            current->ipc_has_send_cap = false;
            current->ipc_send_flags = 0;

            Thread* pager = ep->pop_recv_waiter();

            if (pager) {
                pager->blocking_ep = nullptr;
                consume_or_release_recv_placeholder(pager);
                IpcPayload fault_payload(vec, fault_addr, tf->error_code, tf->rip, tf->rsp, 0);
                set_ipc_message_result(pager, 0, fbadge, fault_payload);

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
                return {pager};
            }

            current->state = ThreadState::BlockedOnCall;
            current->blocking_ep = ep;
            ep->add_send_waiter(current);

            if (ep->get_bound_notification()) {
                ep->get_bound_notification()->signal(ep->get_bound_badge());
            }

            std::uint64_t now = oz::x86_64::rdtsc();
            Thread* next = Kernel::instance().getScheduler().popBatonAndReturnToCaller(
                current, current->get_active_baton(), SchedReason::BLOCKED, now);
            return {next};
        }

        return suspend_current_on_unhandled_fault(current);
    }

    oz::DispatchDecision handleIRQTrap(std::uint8_t vector) {
        oz::Thread* current = oz::get_cpu_local().current_thread;

        auto* handler = oz::irq::getHandler(vector);
        if (!handler) {
            oz::x86_64::notifyEndOfInterrupt();
            return {current};
        }

        if (handler->isMasked()) {
            handler->setPending(true);
            oz::x86_64::notifyEndOfInterrupt();
            return {current};
        }

        handler->mask();
        oz::x86_64::notifyEndOfInterrupt();

        if (handler->virtual_baton.remaining == 0) {
            handler->setPending(true);
            oz::cdt_revoke_children(&handler->ep_cap_root);
            handler->notifyBudgetExhausted();
            return {current};
        }

        if (handler->inflight_handler != nullptr || handler->is_domain_active()) {
            handler->setPending(true);
            return {current};
        }

        oz::Thread* handler_thread = handler->irq_endpoint.pop_recv_waiter();
        if (!handler_thread) {
            handler->setPending(true);
            return {current};
        }

        handler_thread->blocking_ep = nullptr;
        consume_or_release_recv_placeholder(handler_thread);
        handler->inflight_handler = handler_thread;

        return oz::Kernel::instance().getScheduler().pushIrqDomain(
            handler, current, handler_thread, oz::x86_64::rdtsc());
    }
}

oz::DispatchDecision oz::suspend_current_on_unhandled_fault(oz::Thread* cur) {
    if (!cur) {
        return {nullptr};
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    std::uint64_t now = oz::x86_64::rdtsc();
    consume_or_release_recv_placeholder(cur);
    cleanup_ipc_send_slot(cur);
    cur->state = ThreadState::BlockedOnFault;
    cur->notify_or_log_fault();

    if (Baton* b = cur->get_active_baton()) {
        Thread* next = sched.popBatonAndReturnToCaller(cur, b, SchedReason::BLOCKED, now);
        return {next};
    }

    return {nullptr};
}

extern "C" [[noreturn]] void handleTrap(oz::TrapFrame* tf) {
    using namespace oz;
    DispatchDecision dec{};
    std::uint64_t vec = tf->trap_num;

    if (vec == 0xFF) {
        // LAPIC Spurious Interrupt: do NOT send EOI
        dec = {get_cpu_local().current_thread};
    } else if (vec == oz::x86_64::APIC_TIMER_VECTOR) {
        oz::x86_64::notifyEndOfInterrupt();
        dec = Kernel::instance().getScheduler().tick();
    } else if (vec == oz::x86_64::IOMMU_FAULT_VECTOR) {
        oz::iommu::handle_fault_interrupt();
        oz::x86_64::notifyEndOfInterrupt();
        dec = {get_cpu_local().current_thread};
    } else if (vec >= 33 && vec <= 253) {
        dec = handleIRQTrap(static_cast<std::uint8_t>(vec));
    } else if (vec >= 32) {
        oz::x86_64::notifyEndOfInterrupt();
        dec = {get_cpu_local().current_thread};
    } else {
        dec = handleCpuExceptionTrap(tf);
    }

    if (dec.next) {
        dispatch_to_user(dec.next);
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
        std::uint8_t ist = 0;
        if (i == 2) ist = 2;       // NMI -> IST2
        else if (i == 8) ist = 1;  // #DF -> IST1
        else if (i == 18) ist = 3; // #MC -> IST3
        setInterruptDescriptor(static_cast<std::uint8_t>(i), oz::trap_stub_table[i], ist);
    }

    volatile std::uint64_t idtr[2];
    idtr[0] = (reinterpret_cast<std::uint64_t>(&idt) << 16) | (sizeof(idt) - 1);
    idtr[1] = (reinterpret_cast<std::uint64_t>(&idt) >> 48);
    __asm__ volatile("lidt %[idtr]" ::[idtr] "m"(idtr) : "memory");
}

std::uint8_t oz::x86_64::getIdtEntryIst(std::uint8_t vector) {
    return static_cast<std::uint8_t>(idt[vector].flags & 0x7U);
}

std::uint64_t oz::x86_64::getTssIst(std::uint8_t ist_index) {
    if (ist_index == 0 || ist_index > 7) return 0;
    return tss.ist[ist_index - 1];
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
        : "memory"
    );
}

void oz::x86_64::enableSSE() {
    std::uint32_t mxcsr = 0x1F80;
    __asm__ volatile(
        "movq %%cr0, %%rax\n"
        "andq $-13, %%rax\n" // Clear CR0.EM (bit 2) and CR0.TS (bit 3)
        "orq $2, %%rax\n"    // Set CR0.MP (bit 1)
        "movq %%rax, %%cr0\n"
        "movq %%cr4, %%rax\n"
        "orq $1536, %%rax\n" // Set CR4.OSFXSR (bit 9) & CR4.OSXMMEXCPT (bit 10)
        "movq %%rax, %%cr4\n"
        "fninit\n"
        "ldmxcsr %0\n"
        :
        : "m"(mxcsr)
        : "%rax", "memory"
    );
}

void oz::x86_64::enableCpuProtections() {
    // 1. Enable CR0.WP (bit 16): forbid Ring 0 writes to read-only pages
    std::uint64_t cr0 = 0;
    __asm__ volatile("movq %%cr0, %0" : "=r"(cr0));
    cr0 |= (1ULL << 16);
    __asm__ volatile("movq %0, %%cr0" :: "r"(cr0) : "memory");

    // 2. Check CPUID leaf 0 max leaf, then leaf 7 subleaf 0 EBX for SMEP(7) / SMAP(20)
    std::uint32_t max_leaf = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0));

    bool smep_supported = false;
    bool smap_supported = false;
    if (max_leaf >= 7) {
        std::uint32_t eax7 = 0, ebx7 = 0, ecx7 = 0, edx7 = 0;
        __asm__ volatile("cpuid" : "=a"(eax7), "=b"(ebx7), "=c"(ecx7), "=d"(edx7) : "a"(7), "c"(0));
        smep_supported = (ebx7 & (1U << 7)) != 0;
        smap_supported = (ebx7 & (1U << 20)) != 0;
    }

    std::uint64_t cr4 = 0;
    __asm__ volatile("movq %%cr4, %0" : "=r"(cr4));
    if (smep_supported) cr4 |= (1ULL << 20);
    if (smap_supported) cr4 |= (1ULL << 21);
    if (smep_supported || smap_supported) {
        __asm__ volatile("movq %0, %%cr4" :: "r"(cr4) : "memory");
    }

    dprint("[CPU] WP=1 SMEP=");
    dprint_dec(smep_supported ? 1 : 0);
    dprint(" SMAP=");
    dprint_dec(smap_supported ? 1 : 0);
    dprint("\n\r");
}

void oz::x86_64::initLAPIC() {
    // Mask all legacy 8259A PIC IRQs
    writeIO8(0x21, 0xFF);
    writeIO8(0xA1, 0xFF);

    // Enable LAPIC via Spurious Interrupt Vector Register (SVR): bit 8 = Software Enable, vector = 0xFF
    volatile std::uint32_t* svr = reinterpret_cast<volatile std::uint32_t*>(oz::DIRECT_MAP_OFFSET + 0xfee000f0ULL);
    *svr = 0x1FFU;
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
    while ((*icr_low & (1U << 12)) != 0) {
        __asm__ volatile("pause");
    }
    *icr_low = (vector & 0xFF) | (1 << 14) | (1 << 18);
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

void oz::x86_64::initAPICTimer() {
    std::uintptr_t apic_base = oz::DIRECT_MAP_OFFSET + 0xfee00000ULL;
    volatile std::uint32_t* divide_config = reinterpret_cast<volatile std::uint32_t*>(apic_base + 0x3e0);

    // Set divide config to 16
    *divide_config = 0x3;

    // Calibrate timers via PIT
    calibrateTimers();

    // Default: stopped / masked until sys_donate_time sets it
    stopLAPICTimer();
}

