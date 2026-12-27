#pragma once
#include <cstddef>
#include <cstdint>

namespace ACPI {
struct MadtTable;
}  // namespace ACPI

namespace oz::x86_64 {

inline constexpr std::size_t MAX_CPUS = 64;
constexpr std::uint64_t MAX_INTERRUPTS_COUNT = 256;

constexpr std::uint32_t MSR_EFER = 0xC0000080;
constexpr std::uint32_t MSR_STAR = 0xC0000081;
constexpr std::uint32_t MSR_LSTAR = 0xC0000082;
constexpr std::uint32_t MSR_FMASK = 0xC0000084;
constexpr std::uint32_t MSR_FS_BASE = 0xC0000100;
constexpr std::uint32_t MSR_GS_BASE = 0xC0000101;
constexpr std::uint32_t MSR_KERNEL_GS_BASE = 0xC0000102;

inline std::uint64_t readMSR(std::uint32_t msr) {
    std::uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return (static_cast<std::uint64_t>(high) << 32) | low;
}

inline void writeMSR(std::uint32_t msr, std::uint64_t value) {
    std::uint32_t low = value & 0xFFFFFFFF;
    std::uint32_t high = value >> 32;
    __asm__ volatile("wrmsr" : : "c"(msr), "a"(low), "d"(high));
}

inline std::uint64_t rdtsc() {
    std::uint32_t low, high;
    __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    return (static_cast<std::uint64_t>(high) << 32) | low;
}

inline std::uint64_t readCR3() {
    std::uint64_t val;
    __asm__ volatile("movq %%cr3, %0" : "=r"(val));
    return val;
}

inline void writeCR3(std::uint64_t val) {
    __asm__ volatile("movq %0, %%cr3" : : "r"(val) : "memory");
}

inline void fxsave64(void* area) {
    __asm__ volatile("fxsave64 (%0)" :: "r"(area) : "memory");
}

inline void fxrstor64(const void* area) {
    __asm__ volatile("fxrstor64 (%0)" :: "r"(area) : "memory");
}

#pragma pack(push, 1)
struct TaskStateSegment {
    std::uint32_t reserved1;
    std::uint64_t rsp0;
    std::uint64_t rsp1;
    std::uint64_t rsp2;
    std::uint64_t reserved2;
    std::uint64_t ist[7];
    std::uint64_t reserved3;
    std::uint16_t reserved4;
    std::uint16_t iomap_base;
};
#pragma pack(pop)

struct ExceptionFrame {
    std::uint64_t rip;
    std::uint64_t cs;
    std::uint64_t rflags;
    std::uint64_t rsp;
    std::uint64_t ss;
};

constexpr std::uint16_t KERNEL_CS = 1 * 8;
constexpr std::uint16_t KERNEL_DS = 2 * 8;
constexpr std::uint16_t USER_CS32 = 3 * 8;
constexpr std::uint16_t USER_DS = 4 * 8;
constexpr std::uint16_t USER_CS = 5 * 8;
constexpr std::uint16_t TSS_SELECTOR = 6 * 8;
constexpr std::uint8_t APIC_TIMER_VECTOR  = 32;
constexpr std::uint8_t VEC_IPI_SYNC       = 252;
constexpr std::uint8_t VEC_IPI_RESCHED    = 253;
constexpr std::uint8_t IOMMU_FAULT_VECTOR = 254;

struct IstStacks {
    std::uint64_t df_stack_top{0};
    std::uint64_t nmi_stack_top{0};
    std::uint64_t mc_stack_top{0};
};

inline constexpr std::size_t MAX_IOAPICS = 8;
inline constexpr std::size_t MAX_MADT_ISOS = 32;

struct CpuTopology {
    std::uint64_t lapic_phys_base{0xFEE0'0000ULL};
    std::uint32_t cpu_count{1};
    std::uint8_t  lapic_ids[MAX_CPUS]{};
};

struct MadtIoApicInfo {
    std::uint8_t  ioapic_id{0};
    std::uint64_t mmio_phys{0};
    std::uint32_t gsi_base{0};
};

struct MadtIsoInfo {
    std::uint8_t  bus_source{0};
    std::uint8_t  irq_source{0};
    std::uint32_t gsi{0};
    std::uint16_t flags{0};
};

struct IoApicTopology {
    std::size_t    ioapic_count{0};
    MadtIoApicInfo ioapics[MAX_IOAPICS]{};
    std::size_t    iso_count{0};
    MadtIsoInfo    isos[MAX_MADT_ISOS]{};
};

CpuTopology parseMadtTopologyFromTable(const ACPI::MadtTable* madt, std::uint8_t bsp_lapic_id) noexcept;
CpuTopology parseMadtTopology(const void* rsdp_virt, std::uint8_t bsp_lapic_id) noexcept;
IoApicTopology parseMadtIoApicFromTable(const ACPI::MadtTable* madt) noexcept;
IoApicTopology parseMadtIoApic(const void* rsdp_virt) noexcept;

void initGDTR(const IstStacks& ist, std::uint32_t cpu_id = 0);
void setKernelStackForCpu(std::uint32_t cpu_id, std::uint64_t rsp);
void setKernelStack(std::uint64_t rsp);
void setInterruptDescriptor(std::uint8_t index, void* handler, std::uint8_t ist = 0);
void loadIDTR();
void initIDTR(void* const (&trap_stubs)[MAX_INTERRUPTS_COUNT]);
std::uint8_t getIdtEntryIst(std::uint8_t vector);
std::uint64_t getTssIst(std::uint8_t ist_index, std::uint32_t cpu_id = 0);
__attribute__((no_caller_saved_registers))
void notifyEndOfInterrupt();
void setPageMap(const void* map);
void enableSSE();
void enableCpuProtections(bool log = true);
void initLAPIC();
void initApLAPIC();
std::uint8_t readIO8(std::uint16_t addr);
std::uint16_t readIO16(std::uint16_t addr);
std::uint32_t readIO32(std::uint16_t addr);
void writeIO8(std::uint16_t addr, std::uint8_t value);
void writeIO16(std::uint16_t addr, std::uint16_t value);
void writeIO32(std::uint16_t addr, std::uint32_t value);
std::uint8_t getLocalAPICID();
void initAPICTimer();
void calibrateTimers();
void pitDelayUs(std::uint64_t us);
void setLAPICOneShot(std::uint64_t time_budget_us, std::uint8_t vector = 32);
std::uint32_t usToLAPICTicksClamped(std::uint64_t time_budget_us);
void setLAPICRemainingTicks(std::uint32_t ticks, std::uint8_t vector = 32);
void stopLAPICTimer();
std::uint32_t getLAPICCurrentCount();
void sendLAPICIPI(std::uint8_t vector);
void sendLAPICIPIToTarget(std::uint8_t dest_apic_id, std::uint8_t vector);
void sendLAPICInitIPI(std::uint8_t dest_apic_id);
void sendLAPICSipiIPI(std::uint8_t dest_apic_id, std::uint8_t vector);
void sendLAPICNmiAllExcludingSelf() noexcept;
std::uint64_t getTSCTicksPerUs();
std::uint64_t getLAPICTicksPerUs();
}  // namespace oz::x86_64
