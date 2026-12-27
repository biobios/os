#include "arch/x86_64/SmpBootstrap.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "arch/x86_64/CpuContext.hpp"
#include "arch/x86_64/SyscallInit.hpp"
#include "core/Kernel.hpp"
#include "core/sched/CpuLocal.hpp"
#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "memory/FrameManager.hpp"
#include "memory/PageTable.hpp"
#include "utils/utils.hpp"

extern "C" {
extern const std::uint8_t ap_trampoline_start[];
extern const std::uint8_t ap_trampoline_pm32[];
extern const std::uint8_t ap_trampoline_lm64[];
extern const std::uint8_t ap_trampoline_end[];
void ap_high_entry();

extern volatile oz::PageTable boot_pdpt_low;
}

namespace {

constexpr std::uintptr_t kMailboxOffset = 0x800ULL;
constexpr std::size_t    kApKernelStackPages = oz::KERNEL_STACK_SIZE / 4096ULL;
constexpr std::size_t    kApDfIstPages       = oz::DF_IST_STACK_SIZE / 4096ULL;
constexpr std::size_t    kApNmiIstPages      = oz::NMI_IST_STACK_SIZE / 4096ULL;
constexpr std::size_t    kApMcIstPages       = oz::MC_IST_STACK_SIZE / 4096ULL;
constexpr std::size_t    kApTotalStackPages  =
    kApKernelStackPages + kApDfIstPages + kApNmiIstPages + kApMcIstPages;

#pragma pack(push, 1)
struct ApTrampolineMailbox {
    std::uint32_t trampoline_phys;   // 0x00 (page + 0x800)
    std::uint32_t cr3_phys;          // 0x04
    std::uint64_t master_cr3_phys;   // 0x08
    std::uint64_t kernel_stack_top;  // 0x10
    std::uint64_t entry_addr;        // 0x18
    std::uint32_t cpu_id;            // 0x20
    std::uint32_t ap_entered;        // 0x24
    std::uint16_t gdtr_limit;        // 0x28
    std::uint32_t gdtr_base;         // 0x2A
    std::uint16_t gdtr_pad;          // 0x2E
    std::uint64_t temp_gdt[4];       // 0x30
    std::uint32_t pm32_offset;       // 0x50
    std::uint16_t pm32_selector;     // 0x54
    std::uint16_t pm32_pad;          // 0x56
    std::uint32_t lm64_offset;       // 0x58
    std::uint16_t lm64_selector;     // 0x5C
    std::uint16_t lm64_pad;          // 0x5E
};
#pragma pack(pop)

static_assert(__builtin_offsetof(ApTrampolineMailbox, trampoline_phys) == 0x00);
static_assert(__builtin_offsetof(ApTrampolineMailbox, cr3_phys) == 0x04);
static_assert(__builtin_offsetof(ApTrampolineMailbox, master_cr3_phys) == 0x08);
static_assert(__builtin_offsetof(ApTrampolineMailbox, kernel_stack_top) == 0x10);
static_assert(__builtin_offsetof(ApTrampolineMailbox, entry_addr) == 0x18);
static_assert(__builtin_offsetof(ApTrampolineMailbox, cpu_id) == 0x20);
static_assert(__builtin_offsetof(ApTrampolineMailbox, ap_entered) == 0x24);
static_assert(__builtin_offsetof(ApTrampolineMailbox, gdtr_limit) == 0x28);
static_assert(__builtin_offsetof(ApTrampolineMailbox, temp_gdt) == 0x30);
static_assert(__builtin_offsetof(ApTrampolineMailbox, pm32_offset) == 0x50);
static_assert(__builtin_offsetof(ApTrampolineMailbox, lm64_offset) == 0x58);
static_assert(kMailboxOffset + sizeof(ApTrampolineMailbox) <= 4096);

alignas(4096) oz::PageTable s_ap_trampoline_pml4{};
std::atomic<bool>           g_aps_released{false};

std::uint32_t count_bits64(std::uint64_t mask) noexcept {
    std::uint32_t count = 0;
    while (mask != 0) {
        mask &= (mask - 1);
        ++count;
    }
    return count;
}

}  // namespace

extern "C" [[noreturn]] void ap_main(std::uint32_t cpu_id) {
    oz::x86_64::enableSSE();
    oz::x86_64::enableCpuProtections(/*log=*/false);
    oz::x86_64::initGDTR(oz::arch::get_cpu_ist_stacks(cpu_id), cpu_id);
    // Must run before any dprint() or Spinlock acquisition (Serial uses Lockdep / %gs:32).
    oz::initApCpuLocal(cpu_id);
    oz::x86_64::loadIDTR();
    oz::initSyscall();
    oz::x86_64::initApLAPIC();
    oz::register_cpu_local(cpu_id, &oz::get_cpu_local_storage(cpu_id));

    while (!g_aps_released.load(std::impl::memory_order::acquire)) {
        oz::poll_remote_ipis();
        __asm__ volatile("pause");
    }

    oz::enter_idle_loop();
}

namespace oz {

void boot_application_processors(const void* rsdp_virt,
                                 x86_64::FrameManager& fm,
                                 PhysFrame trampoline_phys) {
    const std::uint8_t bsp_lapic_id = x86_64::getLocalAPICID();
    const x86_64::CpuTopology topo = x86_64::parseMadtTopology(rsdp_virt, bsp_lapic_id);
    set_detected_cpu_count(topo.cpu_count);

    if (topo.cpu_count <= 1) {
        dprint("[SMP] Single-core boot (CPUs=1)\n\r");
        return;
    }

    const std::uintptr_t tramp_base = trampoline_phys.raw();
    if (!trampoline_phys || (tramp_base & 0xFFFULL) != 0 || tramp_base >= 0xA0000ULL) {
        kernel_panic("SMP: invalid low trampoline page below 1 MiB");
    }

    const auto tramp_size = static_cast<std::size_t>(ap_trampoline_end - ap_trampoline_start);
    if (tramp_size == 0 || tramp_size > kMailboxOffset) {
        kernel_panic("SMP: AP trampoline exceeds mailbox offset");
    }

    // Allocate per-AP kernel + IST stacks in a single contiguous boot allocation.
    const std::size_t ap_count = static_cast<std::size_t>(topo.cpu_count - 1);
    PageFrameDescriptor* stack_pfd = fm.allocatePages(ap_count * kApTotalStackPages);
    if (!stack_pfd) {
        kernel_panic("SMP: failed to allocate AP kernel/IST stacks");
    }
    const PhysFrame stack_phys = fm.getPhysicalAddress(stack_pfd);
    auto* stack_base = phys_to_virt<std::uint8_t>(stack_phys);
    std::memset(stack_base, 0, ap_count * kApTotalStackPages * 4096ULL);

    for (std::uint32_t cpu_id = 1; cpu_id < topo.cpu_count; ++cpu_id) {
        std::uint8_t* ptr = stack_base + static_cast<std::size_t>(cpu_id - 1) * kApTotalStackPages * 4096ULL;
        const std::uint64_t kstack_top =
            reinterpret_cast<std::uintptr_t>(ptr + KERNEL_STACK_SIZE) & ~15ULL;
        ptr += KERNEL_STACK_SIZE;
        const std::uint64_t df_top =
            reinterpret_cast<std::uintptr_t>(ptr + DF_IST_STACK_SIZE) & ~15ULL;
        ptr += DF_IST_STACK_SIZE;
        const std::uint64_t nmi_top =
            reinterpret_cast<std::uintptr_t>(ptr + NMI_IST_STACK_SIZE) & ~15ULL;
        ptr += NMI_IST_STACK_SIZE;
        const std::uint64_t mc_top =
            reinterpret_cast<std::uintptr_t>(ptr + MC_IST_STACK_SIZE) & ~15ULL;

        arch::register_ap_stacks(cpu_id, kstack_top, {
            .df_stack_top = df_top,
            .nmi_stack_top = nmi_top,
            .mc_stack_top = mc_top,
        });
    }

    // Build temporary AP PML4: low 4 GiB identity map + shared higher-half kernel entries.
    s_ap_trampoline_pml4.clear();
    PageTable* master_pml4 = getMasterPML4();
    for (std::size_t i = 256; i < 512; ++i) {
        s_ap_trampoline_pml4[i] = (*master_pml4)[i];
    }
    const PhysAddr pdpt_low_phys = kernel_virt_to_phys(const_cast<PageTable*>(&boot_pdpt_low));
    s_ap_trampoline_pml4[0].set(pdpt_low_phys.raw(), PageFlags::Present | PageFlags::Writable);

    const PhysAddr tramp_cr3_phys = kernel_virt_to_phys(&s_ap_trampoline_pml4);
    const PhysAddr master_cr3_phys = kernel_virt_to_phys(master_pml4);
    if (tramp_cr3_phys.raw() >= 0x1'0000'0000ULL) {
        kernel_panic("SMP: trampoline PML4 physical address exceeds 4 GiB");
    }

    // Copy trampoline code and populate mailbox in the reserved < 1 MiB page.
    auto* tramp_virt = phys_to_virt<std::uint8_t>(trampoline_phys);
    std::memset(tramp_virt, 0, 4096);
    std::memcpy(tramp_virt, ap_trampoline_start, tramp_size);

    auto* mailbox = reinterpret_cast<volatile ApTrampolineMailbox*>(tramp_virt + kMailboxOffset);
    mailbox->trampoline_phys = static_cast<std::uint32_t>(tramp_base);
    mailbox->cr3_phys = static_cast<std::uint32_t>(tramp_cr3_phys.raw());
    mailbox->master_cr3_phys = master_cr3_phys.raw();
    mailbox->entry_addr = reinterpret_cast<std::uint64_t>(&ap_high_entry);
    mailbox->gdtr_limit = static_cast<std::uint16_t>(sizeof(mailbox->temp_gdt) - 1);
    mailbox->gdtr_base = static_cast<std::uint32_t>(
        tramp_base + kMailboxOffset + __builtin_offsetof(ApTrampolineMailbox, temp_gdt));
    mailbox->gdtr_pad = 0;
    mailbox->temp_gdt[0] = 0x0000000000000000ULL; // 0x00: NULL
    mailbox->temp_gdt[1] = 0x00CF9A000000FFFFULL; // 0x08: 32-bit flat code
    mailbox->temp_gdt[2] = 0x00CF92000000FFFFULL; // 0x10: 32/64-bit flat data
    mailbox->temp_gdt[3] = 0x00AF9A000000FFFFULL; // 0x18: 64-bit code
    mailbox->pm32_offset = static_cast<std::uint32_t>(tramp_base + static_cast<std::uintptr_t>(ap_trampoline_pm32 - ap_trampoline_start));
    mailbox->pm32_selector = 0x08;
    mailbox->pm32_pad = 0;
    mailbox->lm64_offset = static_cast<std::uint32_t>(tramp_base + static_cast<std::uintptr_t>(ap_trampoline_lm64 - ap_trampoline_start));
    mailbox->lm64_selector = 0x18;
    mailbox->lm64_pad = 0;

    const auto sipi_vector = static_cast<std::uint8_t>(tramp_base >> 12);
    g_aps_released.store(false, std::impl::memory_order::release);

    for (std::uint32_t cpu_id = 1; cpu_id < topo.cpu_count; ++cpu_id) {
        const std::uint8_t dest_apic = topo.lapic_ids[cpu_id];
        mailbox->kernel_stack_top = arch::get_cpu_kernel_stack_top(cpu_id);
        mailbox->cpu_id = cpu_id;
        mailbox->ap_entered = 0;
        std::atomic_thread_fence(std::impl::memory_order::seq_cst);

        // Intel MP INIT-SIPI-SIPI protocol
        x86_64::sendLAPICInitIPI(dest_apic);
        x86_64::pitDelayUs(10000); // 10 ms

        x86_64::sendLAPICSipiIPI(dest_apic, sipi_vector);
        bool entered = false;
        for (std::uint32_t wait = 0; wait < 20; ++wait) {
            x86_64::pitDelayUs(10);
            if (mailbox->ap_entered != 0 || (online_cpu_mask() & (1ULL << cpu_id)) != 0) {
                entered = true;
                break;
            }
        }
        if (!entered) {
            x86_64::sendLAPICSipiIPI(dest_apic, sipi_vector);
        }

        // Wait up to 2000 ms for AP to finish init and publish online bit.
        bool online = false;
        for (std::uint32_t ms = 0; ms < 2000; ++ms) {
            if ((online_cpu_mask() & (1ULL << cpu_id)) != 0) {
                online = true;
                break;
            }
            x86_64::pitDelayUs(1000);
        }
        if (!online) {
            dprint("[SMP] ERROR: AP cpu_id=");
            dprint_dec(cpu_id);
            dprint(" apic_id=");
            dprint_dec(dest_apic);
            dprint(" ap_entered=");
            dprint_dec(mailbox->ap_entered);
            dprint("\n\r");
            kernel_panic("SMP: AP failed to come online");
        }
    }

    g_aps_released.store(true, std::impl::memory_order::release);

    dprint("[SMP] Online CPUs: ");
    dprint_dec(count_bits64(online_cpu_mask()));
    dprint("/");
    dprint_dec(topo.cpu_count);
    dprint("\n\r");
}

}  // namespace oz
