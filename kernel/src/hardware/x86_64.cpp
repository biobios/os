#include "hardware/x86_64.hpp"

#include <cstddef>
#include <cstdint>

#include "hardware/ACPI.hpp"
#include "hardware/ACPIUtils.hpp"
#include "memory/Address.hpp"
#include "utils/utils.hpp"

namespace {
    // SMP classification: per-CPU indexed by cpu_id; written only by the owning CPU.
    struct alignas(64) PerCpuDescriptorState {
        alignas(16) std::uint64_t gdt[8];
        oz::x86_64::TaskStateSegment tss;
    };

    PerCpuDescriptorState s_per_cpu_desc[oz::x86_64::MAX_CPUS]{};
}

void oz::x86_64::initGDTR(const IstStacks& ist, std::uint32_t cpu_id) {
    if (cpu_id >= MAX_CPUS) {
        oz::kernel_panic("initGDTR: cpu_id out of range");
    }
    PerCpuDescriptorState& desc = s_per_cpu_desc[cpu_id];
    desc.gdt[0] = 0x0000000000000000; /* 0: NULL descriptor */
    desc.gdt[1] = 0x00af9a000000ffff; /* 1: Kernel Code 64-bit */
    desc.gdt[2] = 0x00cf93000000ffff; /* 2: Kernel Data */
    desc.gdt[3] = 0x00cffa000000ffff; /* 3: User Code 32-bit (for sysret) */
    desc.gdt[4] = 0x00cff2000000ffff; /* 4: User Data */
    desc.gdt[5] = 0x00affa000000ffff; /* 5: User Code 64-bit */

    std::uint64_t tss_addr = reinterpret_cast<std::uint64_t>(&desc.tss);
    std::uint64_t base_low = tss_addr & 0xffff;
    std::uint64_t base_mid = (tss_addr >> 16) & 0xff;
    std::uint64_t base_high = (tss_addr >> 24) & 0xff;
    std::uint64_t base_upper32 = tss_addr >> 32;

    desc.gdt[6] = 0x0000890000000067 | (base_low << 16) | (base_mid << 32) | (base_high << 56);
    desc.gdt[7] = base_upper32;
    desc.tss = {};
    desc.tss.iomap_base = sizeof(desc.tss);
    desc.tss.ist[0] = ist.df_stack_top;
    desc.tss.ist[1] = ist.nmi_stack_top;
    desc.tss.ist[2] = ist.mc_stack_top;

    // GDTR requires 10 bytes: 2 bytes limit, 8 bytes base
    #pragma pack(push, 1)
    struct {
        std::uint16_t limit;
        std::uint64_t base;
    } gdtr;
    #pragma pack(pop)
    
    gdtr.limit = sizeof(desc.gdt) - 1;
    gdtr.base = reinterpret_cast<std::uint64_t>(desc.gdt);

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

void oz::x86_64::setKernelStackForCpu(std::uint32_t cpu_id, std::uint64_t rsp) {
    if (cpu_id >= MAX_CPUS) {
        oz::kernel_panic("setKernelStackForCpu: cpu_id out of range");
    }
    s_per_cpu_desc[cpu_id].tss.rsp0 = rsp;
}

void oz::x86_64::setKernelStack(std::uint64_t rsp) {
    setKernelStackForCpu(0, rsp);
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

    // SMP classification: post-boot read-only (populated during initIDTR()).
    InterruptDescriptor idt[oz::x86_64::MAX_INTERRUPTS_COUNT];
}

void oz::x86_64::setInterruptDescriptor(std::uint8_t index, void* handler, std::uint8_t ist) {
    idt[index].offset_00_15 = reinterpret_cast<std::uint64_t>(handler) & 0xffff;
    idt[index].segment_selector = KERNEL_CS;
    idt[index].flags = static_cast<std::uint16_t>(0x8e00U | (ist & 0x7U));
    idt[index].offset_16_31 = (reinterpret_cast<std::uint64_t>(handler) >> 16) & 0xffff;
    idt[index].offset_32_63 = (reinterpret_cast<std::uint64_t>(handler) >> 32) & 0xffffffff;
    idt[index].reserved = 0;
}

void oz::x86_64::loadIDTR() {
    volatile std::uint64_t idtr[2];
    idtr[0] = (reinterpret_cast<std::uint64_t>(&idt) << 16) | (sizeof(idt) - 1);
    idtr[1] = (reinterpret_cast<std::uint64_t>(&idt) >> 48);
    __asm__ volatile("lidt %[idtr]" ::[idtr] "m"(idtr) : "memory");
}

void oz::x86_64::initIDTR(void* const (&trap_stubs)[MAX_INTERRUPTS_COUNT]) {
    for (std::size_t i = 0; i < MAX_INTERRUPTS_COUNT; i++) {
        std::uint8_t ist = 0;
        if (i == 2) ist = 2;       // NMI -> IST2
        else if (i == 8) ist = 1;  // #DF -> IST1
        else if (i == 18) ist = 3; // #MC -> IST3
        setInterruptDescriptor(static_cast<std::uint8_t>(i), trap_stubs[i], ist);
    }

    loadIDTR();
}

std::uint8_t oz::x86_64::getIdtEntryIst(std::uint8_t vector) {
    return static_cast<std::uint8_t>(idt[vector].flags & 0x7U);
}

std::uint64_t oz::x86_64::getTssIst(std::uint8_t ist_index, std::uint32_t cpu_id) {
    if (ist_index == 0 || ist_index > 7 || cpu_id >= MAX_CPUS) return 0;
    return s_per_cpu_desc[cpu_id].tss.ist[ist_index - 1];
}

namespace {

constexpr std::uintptr_t LAPIC_PHYS_BASE     = 0xFEE0'0000ULL;
constexpr std::uint32_t  LAPIC_REG_TPR       = 0x080U;
constexpr std::uint32_t  LAPIC_REG_EOI       = 0x0B0U;
constexpr std::uint32_t  LAPIC_REG_SVR       = 0x0F0U;
constexpr std::uint32_t  LAPIC_REG_ESR       = 0x280U;
constexpr std::uint32_t  LAPIC_REG_ICR_LOW   = 0x300U;
constexpr std::uint32_t  LAPIC_REG_ICR_HIGH  = 0x310U;
constexpr std::uint32_t  LAPIC_REG_LVT_TIMER = 0x320U;
constexpr std::uint32_t  LAPIC_REG_LVT_ERROR = 0x370U;
constexpr std::uint32_t  LAPIC_REG_INIT_CNT  = 0x380U;
constexpr std::uint32_t  LAPIC_REG_CURR_CNT  = 0x390U;
constexpr std::uint32_t  LAPIC_REG_DIV_CFG   = 0x3E0U;

// SMP classification: post-boot read-only (set once during initLAPIC()).
volatile std::uint32_t* s_lapic_base = nullptr;

inline volatile std::uint32_t* lapic_reg(std::uint32_t offset) {
    if (!s_lapic_base) {
        oz::kernel_panic("LAPIC: accessed before initLAPIC()");
    }
    return s_lapic_base + (offset / sizeof(std::uint32_t));
}

} // namespace

__attribute__((no_caller_saved_registers))
void oz::x86_64::notifyEndOfInterrupt() {
    if (s_lapic_base) {
        s_lapic_base[LAPIC_REG_EOI / sizeof(std::uint32_t)] = 0;
    }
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

void oz::x86_64::enableCpuProtections(bool log) {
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

    if (log) {
        dprint("[CPU] WP=1 SMEP=");
        dprint_dec(smep_supported ? 1 : 0);
        dprint(" SMAP=");
        dprint_dec(smap_supported ? 1 : 0);
        dprint("\n\r");
    }
}

void oz::x86_64::initLAPIC() {
    // Mask all legacy 8259A PIC IRQs
    writeIO8(0x21, 0xFF);
    writeIO8(0xA1, 0xFF);

    s_lapic_base = oz::phys_to_virt<volatile std::uint32_t>(oz::PhysAddr::from_raw(LAPIC_PHYS_BASE));

    *lapic_reg(LAPIC_REG_TPR) = 0;
    // Enable LAPIC via Spurious Interrupt Vector Register (SVR): bit 8 = Software Enable, vector = 0xFF
    *lapic_reg(LAPIC_REG_SVR) = 0x1FFU;
}

void oz::x86_64::initApLAPIC() {
    if (!s_lapic_base) {
        oz::kernel_panic("initApLAPIC: BSP LAPIC not initialized");
    }
    *lapic_reg(LAPIC_REG_TPR) = 0;
    *lapic_reg(LAPIC_REG_ESR) = 0;
    *lapic_reg(LAPIC_REG_ESR) = 0;
    *lapic_reg(LAPIC_REG_LVT_ERROR) = (1U << 16);
    *lapic_reg(LAPIC_REG_DIV_CFG) = 0x3U;
    *lapic_reg(LAPIC_REG_INIT_CNT) = 0;
    *lapic_reg(LAPIC_REG_LVT_TIMER) = (1U << 16) | APIC_TIMER_VECTOR;
    *lapic_reg(LAPIC_REG_SVR) = 0x1FFU;
}

oz::x86_64::CpuTopology oz::x86_64::parseMadtTopologyFromTable(
    const ACPI::MadtTable* madt, std::uint8_t bsp_lapic_id) noexcept {
    CpuTopology topo{};
    topo.lapic_phys_base = LAPIC_PHYS_BASE;
    topo.cpu_count = 1;
    topo.lapic_ids[0] = bsp_lapic_id;

    if (!madt || madt->SDTH.Length < sizeof(ACPI::MadtTable)) {
        return topo;
    }

    topo.lapic_phys_base = madt->LocalApicAddress;

    const auto* base = reinterpret_cast<const std::uint8_t*>(madt);
    const std::size_t total_len = madt->SDTH.Length;
    std::size_t offset = sizeof(ACPI::MadtTable);

    auto has_apic_id = [&](std::uint8_t id) noexcept -> bool {
        for (std::uint32_t i = 0; i < topo.cpu_count; ++i) {
            if (topo.lapic_ids[i] == id) {
                return true;
            }
        }
        return false;
    };

    while (offset + sizeof(ACPI::MadtEntryHeader) <= total_len) {
        ACPI::MadtEntryHeader hdr{};
        __builtin_memcpy(&hdr, base + offset, sizeof(hdr));
        if (hdr.Length < sizeof(ACPI::MadtEntryHeader) || hdr.Length > total_len - offset) {
            break;
        }
        if (hdr.Type == 0 && hdr.Length >= sizeof(ACPI::MadtLocalApic)) {
            ACPI::MadtLocalApic lapic{};
            __builtin_memcpy(&lapic, base + offset, sizeof(lapic));
            // Bit 0: Enabled, Bit 1: Online Capable
            if ((lapic.Flags & 0x3U) != 0 && !has_apic_id(lapic.ApicId) && topo.cpu_count < MAX_CPUS) {
                topo.lapic_ids[topo.cpu_count++] = lapic.ApicId;
            }
        } else if (hdr.Type == 5 && hdr.Length >= sizeof(ACPI::MadtLapicAddrOverride)) {
            ACPI::MadtLapicAddrOverride ovr{};
            __builtin_memcpy(&ovr, base + offset, sizeof(ovr));
            topo.lapic_phys_base =
                static_cast<std::uint64_t>(ovr.LocalApicAddressLo) |
                (static_cast<std::uint64_t>(ovr.LocalApicAddressHi) << 32);
        }
        offset += hdr.Length;
    }

    return topo;
}

oz::x86_64::CpuTopology oz::x86_64::parseMadtTopology(
    const void* rsdp_virt, std::uint8_t bsp_lapic_id) noexcept {
    const auto* madt = ACPIUtils::findTable<ACPI::MadtTable>(rsdp_virt);
    return parseMadtTopologyFromTable(madt, bsp_lapic_id);
}

oz::x86_64::IoApicTopology oz::x86_64::parseMadtIoApicFromTable(
    const ACPI::MadtTable* madt) noexcept {
    IoApicTopology topo{};
    if (!madt || madt->SDTH.Length < sizeof(ACPI::MadtTable)) {
        return topo;
    }

    const auto* base = reinterpret_cast<const std::uint8_t*>(madt);
    const std::size_t total_len = madt->SDTH.Length;
    std::size_t offset = sizeof(ACPI::MadtTable);

    while (offset + sizeof(ACPI::MadtEntryHeader) <= total_len) {
        ACPI::MadtEntryHeader hdr{};
        __builtin_memcpy(&hdr, base + offset, sizeof(hdr));
        if (hdr.Length < sizeof(ACPI::MadtEntryHeader) || hdr.Length > total_len - offset) {
            break;
        }
        if (hdr.Type == 1 && hdr.Length >= sizeof(ACPI::MadtIoApic)) {
            ACPI::MadtIoApic ioapic{};
            __builtin_memcpy(&ioapic, base + offset, sizeof(ioapic));
            if (ioapic.IoApicAddress != 0 && topo.ioapic_count < MAX_IOAPICS) {
                topo.ioapics[topo.ioapic_count++] = MadtIoApicInfo{
                    .ioapic_id = ioapic.IoApicId,
                    .mmio_phys = static_cast<std::uint64_t>(ioapic.IoApicAddress),
                    .gsi_base = ioapic.GlobalSystemInterruptBase,
                };
            }
        } else if (hdr.Type == 2 && hdr.Length >= sizeof(ACPI::MadtInterruptSourceOverride)) {
            ACPI::MadtInterruptSourceOverride iso{};
            __builtin_memcpy(&iso, base + offset, sizeof(iso));
            if (topo.iso_count < MAX_MADT_ISOS) {
                topo.isos[topo.iso_count++] = MadtIsoInfo{
                    .bus_source = iso.BusSource,
                    .irq_source = iso.IrqSource,
                    .gsi = iso.global_system_interrupt(),
                    .flags = iso.Flags,
                };
            }
        }
        offset += hdr.Length;
    }

    return topo;
}

oz::x86_64::IoApicTopology oz::x86_64::parseMadtIoApic(const void* rsdp_virt) noexcept {
    const auto* madt = ACPIUtils::findTable<ACPI::MadtTable>(rsdp_virt);
    return parseMadtIoApicFromTable(madt);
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

// SMP classification: post-boot read-only (calibrated once on BSP in calibrateTimers()).
static std::uint64_t s_lapic_ticks_per_us = 100;
static std::uint64_t s_tsc_ticks_per_us = 1000;

void oz::x86_64::calibrateTimers() {
    volatile std::uint32_t* divide_config = lapic_reg(LAPIC_REG_DIV_CFG);
    *divide_config = 0x3; // Divide by 16

    volatile std::uint32_t* lvt_timer = lapic_reg(LAPIC_REG_LVT_TIMER);
    *lvt_timer = (1 << 16) | APIC_TIMER_VECTOR; // Masked, One-shot mode

    volatile std::uint32_t* initial_count = lapic_reg(LAPIC_REG_INIT_CNT);
    volatile std::uint32_t* current_count = lapic_reg(LAPIC_REG_CURR_CNT);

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
    volatile std::uint32_t* lvt_timer = lapic_reg(LAPIC_REG_LVT_TIMER);
    volatile std::uint32_t* initial_count = lapic_reg(LAPIC_REG_INIT_CNT);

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
    volatile std::uint32_t* lvt_timer = lapic_reg(LAPIC_REG_LVT_TIMER);
    volatile std::uint32_t* initial_count = lapic_reg(LAPIC_REG_INIT_CNT);

    if (ticks == 0) {
        *initial_count = 0;
        *lvt_timer = (1 << 16) | vector; // Masked
        return;
    }

    *lvt_timer = vector;
    *initial_count = ticks;
}

std::uint32_t oz::x86_64::getLAPICCurrentCount() {
    volatile std::uint32_t* current_count = lapic_reg(LAPIC_REG_CURR_CNT);
    return *current_count;
}

void oz::x86_64::sendLAPICIPI(std::uint8_t vector) {
    volatile std::uint32_t* icr_low = lapic_reg(LAPIC_REG_ICR_LOW);
    while ((*icr_low & (1U << 12)) != 0) {
        __asm__ volatile("pause");
    }
    *icr_low = (vector & 0xFF) | (1 << 14) | (1 << 18);
}

void oz::x86_64::sendLAPICIPIToTarget(std::uint8_t dest_apic_id, std::uint8_t vector) {
    volatile std::uint32_t* icr_low = lapic_reg(LAPIC_REG_ICR_LOW);
    volatile std::uint32_t* icr_high = lapic_reg(LAPIC_REG_ICR_HIGH);
    while ((*icr_low & (1U << 12)) != 0) {
        __asm__ volatile("pause");
    }
    *icr_high = static_cast<std::uint32_t>(dest_apic_id) << 24;
    // Fixed delivery (000), Physical dest (bit 11=0), Assert (bit 14=1), Edge (bit 15=0), No Shorthand (bits 18-19=00)
    *icr_low = static_cast<std::uint32_t>(vector) | (1U << 14);
}

void oz::x86_64::sendLAPICInitIPI(std::uint8_t dest_apic_id) {
    volatile std::uint32_t* icr_low = lapic_reg(LAPIC_REG_ICR_LOW);
    volatile std::uint32_t* icr_high = lapic_reg(LAPIC_REG_ICR_HIGH);
    while ((*icr_low & (1U << 12)) != 0) {
        __asm__ volatile("pause");
    }
    *icr_high = static_cast<std::uint32_t>(dest_apic_id) << 24;
    // INIT delivery (101b), Physical dest, Assert (bit 14=1), Edge (bit 15=0)
    *icr_low = (5U << 8) | (1U << 14);
    while ((*icr_low & (1U << 12)) != 0) {
        __asm__ volatile("pause");
    }
}

void oz::x86_64::sendLAPICSipiIPI(std::uint8_t dest_apic_id, std::uint8_t vector) {
    volatile std::uint32_t* icr_low = lapic_reg(LAPIC_REG_ICR_LOW);
    volatile std::uint32_t* icr_high = lapic_reg(LAPIC_REG_ICR_HIGH);
    while ((*icr_low & (1U << 12)) != 0) {
        __asm__ volatile("pause");
    }
    *icr_high = static_cast<std::uint32_t>(dest_apic_id) << 24;
    // Startup delivery (110b), Physical dest, Assert (bit 14=1), Edge (bit 15=0)
    *icr_low = static_cast<std::uint32_t>(vector) | (6U << 8) | (1U << 14);
    while ((*icr_low & (1U << 12)) != 0) {
        __asm__ volatile("pause");
    }
}

void oz::x86_64::sendLAPICNmiAllExcludingSelf() noexcept {
    if (!s_lapic_base) {
        return;
    }
    volatile std::uint32_t* icr_low = s_lapic_base + (LAPIC_REG_ICR_LOW / sizeof(std::uint32_t));
    for (std::uint32_t i = 0; i < 100000U; ++i) {
        if ((*icr_low & (1U << 12)) == 0) {
            break;
        }
        __asm__ volatile("pause");
    }
    // NMI delivery (100b), Assert (bit 14=1), Edge (bit 15=0), All Excluding Self (11b << 18)
    *icr_low = (4U << 8) | (1U << 14) | (3U << 18);
}

void oz::x86_64::pitDelayUs(std::uint64_t us) {
    // PIT oscillator runs at 1,193,182 Hz (~1.193 ticks/us). Chunk by 10ms (11932 ticks).
    while (us > 0) {
        const std::uint64_t chunk_us = (us > 10000ULL) ? 10000ULL : us;
        us -= chunk_us;
        std::uint64_t ticks = (chunk_us * 1193182ULL + 999999ULL) / 1000000ULL;
        if (ticks == 0) ticks = 1;
        if (ticks > 0xFFFFULL) ticks = 0xFFFFULL;
        const std::uint16_t pit_count = static_cast<std::uint16_t>(ticks);

        std::uint8_t p61 = readIO8(0x61);
        writeIO8(0x61, static_cast<std::uint8_t>(p61 & 0xFCU));

        // Channel 2, mode 0, binary, access LSB then MSB
        writeIO8(0x43, 0b10110000);
        writeIO8(0x42, static_cast<std::uint8_t>(pit_count & 0xFFU));
        writeIO8(0x42, static_cast<std::uint8_t>((pit_count >> 8) & 0xFFU));

        p61 = readIO8(0x61);
        writeIO8(0x61, static_cast<std::uint8_t>((p61 & 0xFCU) | 0x01U));

        while ((readIO8(0x61) & 0x20U) == 0) {
            __asm__ volatile("pause");
        }
        writeIO8(0x61, static_cast<std::uint8_t>(p61 & 0xFCU));
    }
}

void oz::x86_64::stopLAPICTimer() {
    volatile std::uint32_t* lvt_timer = lapic_reg(LAPIC_REG_LVT_TIMER);
    volatile std::uint32_t* initial_count = lapic_reg(LAPIC_REG_INIT_CNT);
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
    volatile std::uint32_t* divide_config = lapic_reg(LAPIC_REG_DIV_CFG);

    // Set divide config to 16
    *divide_config = 0x3;

    // Calibrate timers via PIT
    calibrateTimers();

    // Default: stopped / masked until sys_donate_time sets it
    stopLAPICTimer();
}

