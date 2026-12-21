#include <cstdint>

#include "memory/Address.hpp"
#include "memory/FrameManager.hpp"
#include "core/Kernel.hpp"
#include "core/Scheduler.hpp"
#include "memory/PageTable.hpp"
#include "core/bootStructures.hpp"
#include "hardware/x86_64.hpp"
#include "hardware/Serial.hpp"
#include "arch/x86_64/SyscallInit.hpp"
#include "arch/x86_64/TrapFrame.hpp"
#include "core/CpuLocal.hpp"
#include "utils/utils.hpp"

// Early boot page tables
extern "C" {
alignas(4096) volatile oz::PageTable boot_pml4;
alignas(4096) volatile oz::PageTable boot_pdpt_low;
alignas(4096) volatile oz::PageTable boot_pdpt_direct;
alignas(4096) volatile oz::PageTable boot_pdpt_direct_2;
alignas(4096) volatile oz::PageTable boot_pdpt_kernel;
alignas(4096) volatile oz::PageTable boot_pd_kernel;
}

alignas(16) static std::uint8_t stack[1024 * 1024 * 2];

namespace oz {
PageTable* getMasterPML4() {
    return const_cast<PageTable*>(&boot_pml4);
}
}

extern "C" void kernel_main(oz_boot::PlatformInfo* platformInfo);

extern "C" [[gnu::section(".boot")]] void init(oz_boot::PlatformInfo* platformInfo) {
    __asm__ volatile("cli");

    // Verify NX (No-Execute) capability and enable IA32_EFER.NXE before loading CR3.
    std::uint32_t ext_max = 0, ext_ebx = 0, ext_ecx = 0, ext_edx = 0;
    __asm__ volatile("cpuid" : "=a"(ext_max), "=b"(ext_ebx), "=c"(ext_ecx), "=d"(ext_edx) : "a"(0x80000000U));
    bool nx_supported = false;
    if (ext_max >= 0x80000001U) {
        std::uint32_t eax1 = 0, ebx1 = 0, ecx1 = 0, edx1 = 0;
        __asm__ volatile("cpuid" : "=a"(eax1), "=b"(ebx1), "=c"(ecx1), "=d"(edx1) : "a"(0x80000001U));
        nx_supported = (edx1 & (1U << 20)) != 0;
    }
    if (!nx_supported) {
        for (;;) {
            __asm__ volatile("cli; hlt");
        }
    }
    {
        std::uint32_t efer_lo = 0, efer_hi = 0;
        __asm__ volatile("rdmsr" : "=a"(efer_lo), "=d"(efer_hi) : "c"(oz::x86_64::MSR_EFER));
        efer_lo |= (1U << 11); // NXE
        __asm__ volatile("wrmsr" :: "c"(oz::x86_64::MSR_EFER), "a"(efer_lo), "d"(efer_hi));
    }

    volatile oz::PageTable* pml4;
    volatile oz::PageTable* pdpt_low;
    volatile oz::PageTable* pdpt_direct;
    volatile oz::PageTable* pdpt_direct_2;
    volatile oz::PageTable* pdpt_kernel;
    volatile oz::PageTable* pd_kernel;

    // Obtain the physical addresses of boot page tables using RIP-relative addressing
    __asm__ volatile(
        "lea boot_pml4(%%rip), %0\n"
        "lea boot_pdpt_low(%%rip), %1\n"
        "lea boot_pdpt_direct(%%rip), %2\n"
        "lea boot_pdpt_direct_2(%%rip), %3\n"
        "lea boot_pdpt_kernel(%%rip), %4\n"
        "lea boot_pd_kernel(%%rip), %5\n"
        : "=r"(pml4), "=r"(pdpt_low), "=r"(pdpt_direct), "=r"(pdpt_direct_2), "=r"(pdpt_kernel), "=r"(pd_kernel)
    );

    // 1. Low Identity Map (PML4[0]) - First 4GB with 1GB huge pages
    (*pml4)[0].set(reinterpret_cast<std::uintptr_t>(pdpt_low), oz::PageFlags::Present | oz::PageFlags::Writable);
    for (std::uint64_t i = 0; i < 4; ++i) {
        (*pdpt_low)[i].set(i * 0x40000000ULL, oz::PageFlags::Present | oz::PageFlags::Writable | oz::PageFlags::HugePage);
    }

    // 2. Direct Map (PML4[272] = 0xFFFF880000000000) - 512GB with 1GB huge pages (RW + NX)
    (*pml4)[272].set(reinterpret_cast<std::uintptr_t>(pdpt_direct), oz::PageFlags::Present | oz::PageFlags::Writable);
    for (std::uint64_t i = 0; i < 512; ++i) {
        (*pdpt_direct)[i].set(i * 0x40000000ULL,
                              oz::PageFlags::Present | oz::PageFlags::Writable | oz::PageFlags::HugePage | oz::PageFlags::NoExecute);
    }
    
    // 2.5. Direct Map part 2 (PML4[273] = 0xFFFF888000000000) - 512GB with 1GB huge pages (RW + NX)
    (*pml4)[273].set(reinterpret_cast<std::uintptr_t>(pdpt_direct_2), oz::PageFlags::Present | oz::PageFlags::Writable);
    for (std::uint64_t i = 0; i < 512; ++i) {
        (*pdpt_direct_2)[i].set((i + 512) * 0x40000000ULL,
                                oz::PageFlags::Present | oz::PageFlags::Writable | oz::PageFlags::HugePage | oz::PageFlags::NoExecute);
    }

    // 3. Higher-Half Kernel Map (PML4[511] = 0xFFFFFFFF80000000) - 1GB with 2MB huge pages
    (*pml4)[511].set(reinterpret_cast<std::uintptr_t>(pdpt_kernel), oz::PageFlags::Present | oz::PageFlags::Writable);
    (*pdpt_kernel)[510].set(reinterpret_cast<std::uintptr_t>(pd_kernel), oz::PageFlags::Present | oz::PageFlags::Writable);
    for (std::uint64_t i = 0; i < 512; ++i) {
        (*pd_kernel)[i].set(i * 0x200000ULL, oz::PageFlags::Present | oz::PageFlags::Writable | oz::PageFlags::HugePage);
    }

    // 4. Load CR3 with physical address of boot_pml4
    std::uint64_t pml4_phys = reinterpret_cast<std::uint64_t>(pml4);
    __asm__ volatile("movq %0, %%cr3" :: "r"(pml4_phys) : "memory");

    // 5. Switch to higher-half stack and jump to kernel_main
    std::uint8_t* stackBase = stack + sizeof(stack);
    
    // x86_64 System V ABI requires RSP to be 16-byte aligned BEFORE a call.
    // A call pushes an 8-byte return address, so on function entry, RSP % 16 == 8.
    // Since we are using JMP instead of CALL, we must manually subtract 8 to simulate the pushed return address.
    stackBase -= 8;
    
    void (*entry)(oz_boot::PlatformInfo*) = &kernel_main;

    __asm__ volatile(
        "movq %0, %%rsp\n"
        "jmp *%2\n"
        :: "r"(stackBase), "D"(platformInfo), "r"(entry)
        : "memory"
    );
    __builtin_unreachable();
}

extern "C" void kernel_main(oz_boot::PlatformInfo* platformInfoPhys) {
    __asm__ volatile("cli");
    oz::hardware::Serial::init();
    oz::utils::set_log_sink(&oz::hardware::Serial::writeString);

    if (platformInfoPhys == nullptr) {
        oz::kernel_panic("kernel_main: null PlatformInfo");
    }

    // 6. Convert PlatformInfo pointer to direct map virtual address
    auto* platformInfo = oz::phys_to_virt<oz_boot::PlatformInfo>(
        oz::PhysAddr::from_raw(reinterpret_cast<std::uintptr_t>(platformInfoPhys)));

    // 7. Unmap lower identity mapping
    boot_pml4[0].clear();
    std::uint64_t cr3;
    __asm__ volatile("movq %%cr3, %0; movq %0, %%cr3" : "=r"(cr3) :: "memory");

    if (platformInfo->num_modules > 16) {
        oz::kernel_panic("kernel_main: invalid num_modules");
    }

    // 8. Convert PlatformInfo member physical pointers to direct map virtual addresses
    if (platformInfo->frame_buffer_base != nullptr) {
        platformInfo->frame_buffer_base = oz::phys_to_virt<std::uint8_t>(
            oz::PhysAddr::from_raw(reinterpret_cast<std::uintptr_t>(platformInfo->frame_buffer_base)));
    }
    if (platformInfo->memory_map.buffer != nullptr) {
        platformInfo->memory_map.buffer = oz::phys_to_virt<std::uint8_t>(
            oz::PhysAddr::from_raw(reinterpret_cast<std::uintptr_t>(platformInfo->memory_map.buffer)));
    }
    if (platformInfo->RSDP != nullptr) {
        platformInfo->RSDP = oz::phys_to_virt<ACPI::RootSystemDescriptionPointer>(
            oz::PhysAddr::from_raw(reinterpret_cast<std::uintptr_t>(platformInfo->RSDP)));
    }

    for (std::uint64_t i = 0; i < platformInfo->num_modules; ++i) {
        if (platformInfo->modules[i].base_address != 0) {
            platformInfo->modules[i].base_address = reinterpret_cast<std::uint64_t>(
                oz::phys_to_virt<void>(oz::PhysAddr::from_raw(platformInfo->modules[i].base_address)));
        }
    }

    // 9. Initialize architecture specifics (cli must remain active until initial dispatch_to_user)
    oz::x86_64::enableSSE();
    oz::x86_64::initGDTR({
        .df_stack_top = oz::getDfIstStackTop(),
        .nmi_stack_top = oz::getNmiIstStackTop(),
        .mc_stack_top = oz::getMcIstStackTop(),
    });
    oz::initCpuLocal();
    oz::x86_64::initIDTR(oz::trap_stub_table);
    oz::x86_64::initLAPIC();
    oz::initSyscall();

    // 10. Initialize and run Kernel
    alignas(oz::Kernel) static std::uint8_t kernel_buffer[sizeof(oz::Kernel)];
    auto* kernel = new (kernel_buffer) oz::Kernel(platformInfo);

    kernel->run();

    while (true) __asm__ volatile("hlt");
}