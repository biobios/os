#include "core/Kernel.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>

#include <oz/BootInfo.hpp>
#include "core/CpuLocal.hpp"
#include "core/KernelUtils.hpp"
#include "core/Endpoint.hpp"
#include "core/CapOperations.hpp"
#include "core/IRQDispatch.hpp"
#include "core/IRQHandler.hpp"
#include "core/Syscall.hpp"
#include "core/syscall/SyscallCommon.hpp"
#include "core/RamObject.hpp"
#include "core/VSpace.hpp"
#include "core/DeviceManager.hpp"
#include "hardware/ACPIUtils.hpp"
#include "hardware/x86_64.hpp"
#include "hardware/IOMMU.hpp"
#include "memory/paging.hpp"
#include <oz/ELF.hpp>
#include "utils/new_delete.hpp"
#include "utils/utils.hpp"
#include "core/SchedNode.hpp"
#ifdef OZ_DEBUG
#include "core/CartesianTreeTest.hpp"
#include "core/CapabilityLifecycleTest.hpp"
#include "core/CNodeTest.hpp"
#endif

extern "C" {
extern volatile oz::PageTable boot_pd_kernel;
extern char __kernel_virt_start[];
extern char __boot_start[];
extern char __boot_end[];
extern char __text_start[];
extern char __text_end[];
extern char __rodata_start[];
extern char __rodata_end[];
extern char __data_start[];
extern char __data_end[];
extern char __bss_start[];
extern char __bss_end[];
extern char __kernel_virt_end[];
}

namespace oz {

namespace {

oz::iommu::BootTableAllocator make_boot_table_allocator(RamObject& ram) {
    return oz::iommu::BootTableAllocator{
        .ctx = &ram,
        .alloc_pages = [](void* ctx, std::size_t page_count, std::uintptr_t& out_phys, bool zero) -> void* {
            auto* r = static_cast<RamObject*>(ctx);
            PhysFrame frame{};
            void* ptr = r->alloc_back_pages(page_count, frame, zero);
            if (!ptr) return nullptr;
            out_phys = frame.raw();
            return ptr;
        },
        .alloc_bytes = [](void* ctx, std::size_t size, std::size_t align, bool zero) -> void* {
            auto* r = static_cast<RamObject*>(ctx);
            return r->alloc_front(size, align, zero);
        },
    };
}

} // namespace

Scheduler* g_scheduler_ptr = nullptr;
static Kernel* g_kernel_instance = nullptr;

Kernel& Kernel::instance() {
    return *g_kernel_instance;
}

Kernel::Kernel(oz_boot::PlatformInfo* platformInfo)
    : fm(&platformInfo->memory_map, oz::paging::x86_64::page_sizes[0])
    , kernel_space(getMasterPML4(), PhysFrame::from_checked(kernel_virt_to_phys(getMasterPML4())))
    , scheduler()
    , platform_info_(platformInfo)
{
    g_kernel_instance = this;
    g_scheduler_ptr = &scheduler;
}

void Kernel::initSyscallAndStubs() {
    oz::irq::setUnblockFn(oz::unblock_thread);

    dprint("[Kernel] Finish init\n\r[Kernel] Start Kernel in Higher-Half!\n\r");
}

const oz_boot::BootModuleInfo* Kernel::findBootModule(const char* name) {
    if (!name) return nullptr;
    std::uint64_t count = platform_info_->num_modules;
    if (count > 16) count = 16;
    for (std::uint64_t i = 0; i < count; ++i) {
        bool match = true;
        int j = 0;
        for (; j < 32 && name[j] != '\0'; ++j) {
            if (platform_info_->modules[i].name[j] != name[j]) {
                match = false;
                break;
            }
        }
        if (match && j < 32 && name[j] == '\0' && platform_info_->modules[i].name[j] == '\0') {
            return &platform_info_->modules[i];
        }
    }
    return nullptr;
}

Thread* Kernel::loadRootServerFromInitrd(RamObject& boot_ram, const oz_boot::BootModuleInfo* initrd_file) {
    if (!initrd_file || !initrd_file->base_address) return nullptr;

    const auto* tar_ptr = reinterpret_cast<const std::uint8_t*>(initrd_file->base_address);
    std::uint64_t tar_size = initrd_file->size;
    std::uint64_t offset = 0;

    while (offset + 512 <= tar_size) {
        const char* name = reinterpret_cast<const char*>(tar_ptr + offset);
        if (name[0] == '\0') break; // end of tar archive

        const char* size_str = reinterpret_cast<const char*>(tar_ptr + offset + 124);
        std::uint64_t file_size = 0;
        for (int i = 0; i < 11; ++i) {
            if (size_str[i] >= '0' && size_str[i] <= '7') {
                file_size = (file_size * 8) + static_cast<std::uint64_t>(size_str[i] - '0');
            }
        }

        std::uint64_t avail = tar_size - (offset + 512);
        if (file_size > avail) break;
        if (file_size > (~0ULL - 511ULL)) break;
        std::uint64_t aligned_size = (file_size + 511ULL) & ~511ULL;
        if (aligned_size > avail) break;

        const std::uint8_t* file_data = tar_ptr + offset + 512;

        bool is_init = (name[0] == 'i' && name[1] == 'n' && name[2] == 'i' && name[3] == 't' && name[4] == '\0');
        if (is_init) {
            return loadProcessFromElfBuffer(boot_ram, file_data, static_cast<std::size_t>(file_size));
        }

        offset += 512 + aligned_size;
    }

    return nullptr;
}

void Kernel::setupRootServerCaps(Thread* init_thread, RamObject& boot_ram, const oz_boot::BootModuleInfo* initrd_file) {
    auto root_cap = TypedCap<CNodeData>::from(&init_thread->root_cslot);
    if (!root_cap || !root_cap->cnode) return;
    CNode* init_root_cnode = root_cap->cnode;

    // 2. Setup 64MB RAM for Init (Slot 240 CAP_RAM)
    auto ut_block = fm.allocateBlock(14); // 16384 pages = 64MB
    if (!ut_block) {
        kernel_panic("Kernel: failed to allocate init 64MB RAM block");
    }
    PhysFrame ut_phys = fm.getPhysicalAddress(ut_block);
    void* ram_meta = boot_ram.alloc_front(sizeof(RamObject), alignof(RamObject));
    if (!ram_meta) {
        kernel_panic("Kernel: failed to allocate init RamObject metadata");
    }
    auto* init_ram = new (ram_meta) RamObject(ut_phys, 16384);
    adopt_new_object_slot(init_root_cnode->getSlot(CAP_RAM), nullptr, init_ram);

    // 2.1 Allocate BootInfo frame BEFORE harvesting remaining physical memory
    std::uint64_t initrd_offset = 0;
    if (initrd_file && initrd_file->base_address) {
        PhysAddr initrd_raw_phys = virt_to_phys_direct(VirtAddr::from_raw(initrd_file->base_address));
        initrd_offset = initrd_raw_phys.raw() & PAGE_MASK;
    }

    auto* pfd = fm.allocatePages(1);
    if (!pfd) {
        kernel_panic("Kernel: failed to allocate BootInfo frame");
    }
    PhysFrame bootinfo_phys = fm.getPhysicalAddress(pfd);
    if (!bootinfo_phys) {
        kernel_panic("Kernel: invalid BootInfo physical address");
    }
    void* bootinfo_raw = phys_to_virt(bootinfo_phys);
    __builtin_memset(bootinfo_raw, 0, PAGE_SIZE);
    oz::BootInfo* bootinfo_virt = std::construct_at(reinterpret_cast<oz::BootInfo*>(bootinfo_raw));
    bootinfo_virt->initrd_size = initrd_file ? initrd_file->size : 0;
    bootinfo_virt->initrd_offset = initrd_offset;
    bootinfo_virt->fb_phys_addr = platform_info_->frame_buffer_base
        ? virt_to_phys_direct(platform_info_->frame_buffer_base).raw()
        : 0;
    bootinfo_virt->fb_size = platform_info_->frame_buffer_size;
    bootinfo_virt->fb_width = platform_info_->frame_buffer_horizontal;
    bootinfo_virt->fb_height = platform_info_->frame_buffer_vertical;

    // 2.5 Transfer all remaining physical memory to Init as Ram capabilities (Slots 200..)
    std::uint32_t ram_start_slot = CAP_RESERVED_SYSTEM_START;
    std::uint32_t ram_count = 0;
    auto add_ram_region = [&](std::uintptr_t rbase, std::size_t rsize) {
        if (rsize < 64uz * 1024) return;
        if (ram_start_slot + ram_count >= CAP_EXIT_NOTIF) return;
        std::uintptr_t aligned_base = (rbase + 4095) & ~0xFFFULL;
        std::uintptr_t aligned_end  = (rbase + rsize) & ~0xFFFULL;
        if (aligned_end <= aligned_base) return;
        std::size_t pages = (aligned_end - aligned_base) / 4096ULL;
        if (pages < 16) return;
        void* region_meta = boot_ram.alloc_front(sizeof(RamObject), alignof(RamObject));
        if (!region_meta) {
            kernel_panic("Kernel: failed to allocate RamObject metadata");
        }
        auto* region_ram = new (region_meta) RamObject(PhysFrame::from_raw_checked(aligned_base), pages);
        adopt_new_object_slot(init_root_cnode->getSlot(ram_start_slot + ram_count), nullptr, region_ram);
        ram_count++;
    };
    fm.forEachRemainingRegion([&](std::uintptr_t base, std::size_t size) {
        if (!oz::iommu::is_drhd_mmio_overlap(base, size)) {
            add_ram_region(base, size);
            return;
        }
        // Split around any DRHD MMIO page overlapping this region
        std::uintptr_t cur = base;
        std::uintptr_t end = base + size;
        while (cur < end) {
            std::uintptr_t next_cut = end;
            for (std::size_t i = 0; i < oz::iommu::drhd_count(); ++i) {
                std::uintptr_t m_start = oz::iommu::drhd_mmio_base(i) & ~0xFFFULL;
                std::uintptr_t m_end   = m_start + oz::iommu::drhd_mmio_size(i);
                if (m_end > cur && m_start < next_cut) {
                    if (m_start <= cur) {
                        cur = m_end;
                    } else {
                        next_cut = m_start;
                    }
                }
            }
            if (cur < next_cut) {
                add_ram_region(cur, next_cut - cur);
                cur = next_cut;
            }
        }
    });
    dprint("[Kernel] Transferred system physical memory to Init as RAM caps.\n\r");

    if (bootinfo_virt) {
        bootinfo_virt->ram_cap_start = ram_start_slot;
        bootinfo_virt->ram_cap_count = ram_count;

        init_frame_slot(init_root_cnode->getSlot(CAP_BOOTINFO), bootinfo_phys.raw(), 1, CapRights::ALL, 0);
        dprint("[Kernel] BootInfo capability created.\n\r");
    }

    // 3. DeviceControl root capability (Slot 241)
    init_device_control_slot(init_root_cnode->getSlot(CAP_DEVICE_CONTROL));
    dprint("[Kernel] DeviceControl root capability created (Slot 241).\n\r");

    // 6. Setup InitRD Read-Only Multi-page Frame capability (Slot 244)
    if (initrd_file && initrd_file->base_address) {
        PhysAddr initrd_raw_phys = virt_to_phys_direct(VirtAddr::from_raw(initrd_file->base_address));
        PhysAddr initrd_aligned_phys = initrd_raw_phys.align_down();
        std::size_t initrd_pages = (initrd_file->size + initrd_offset + 4095) / 4096;
        if (initrd_pages == 0) initrd_pages = 1;
        CapRights ro_rights = CapRights::for_frame(
            SlotRights::ALL,
            CommRights::ALL,
            ObjectRights::Memory::READ | ObjectRights::Memory::CACHED | ObjectRights::Memory::SUB_FRAME);
        init_frame_slot(init_root_cnode->getSlot(CAP_INITRD), initrd_aligned_phys.raw(),
                        static_cast<std::uint32_t>(initrd_pages), ro_rights, 0);
        dprint("[Kernel] InitRD Frame capability created (Slot 244).\n\r");
    }

    // 7. Setup Self CNode capability (Slot 245)
    if (!cap_copy_slot(init_root_cnode->getSlot(CAP_SELF_CNODE), &init_thread->root_cslot, CapRights::ALL)) {
        kernel_panic("Kernel: failed to copy CAP_SELF_CNODE");
    }
    dprint("[Kernel] Self CNode capability created (Slot 245).\n\r");

    // 8. Setup FrameBuffer Multi-page Device Frame capability (Slot 246)
    std::uintptr_t fb_phys = platform_info_->frame_buffer_base
        ? virt_to_phys_direct(platform_info_->frame_buffer_base).raw()
        : 0;
    std::uint64_t fb_size = platform_info_->frame_buffer_size;
    if (fb_phys != 0 && fb_size != 0) {
        std::size_t fb_pages = (fb_size + 4095) / 4096;
        init_frame_slot(init_root_cnode->getSlot(CAP_FRAMEBUFFER), fb_phys,
                        static_cast<std::uint32_t>(fb_pages), CapRights::ALL, FRAME_FLAG_IS_DEVICE);
        dprint("[Kernel] FrameBuffer Device Frame capability created (Slot 246).\n\r");
    }

    // 9. Setup Root IOPort capabilities (Slots 247 & 242), excluding PCI config ports 0xCF8..0xCFF
    init_ioport_slot(init_root_cnode->getSlot(CAP_ROOT_IOPORT), 0x0000, 0x0CF8);
    init_ioport_slot(init_root_cnode->getSlot(CAP_ROOT_IOPORT_HIGH), 0x0D00, 0xF300);
    dprint("[Kernel] Root IOPort capabilities created (Slots 247 & 242, excluding 0xCF8..0xCFF).\n\r");

    // 10. Setup Root SchedNode capability (Slot 248)
    auto* root_sched = boot_ram.retype_sched_node();
    if (!root_sched) {
        kernel_panic("Kernel: failed to allocate root sched_node");
    }
    root_sched->is_infinite = true;
    root_sched->set_remaining_time(~0ULL);
    root_sched->thread = init_thread;
    init_thread->own_sched = root_sched;
    Scheduler& sched = Kernel::instance().getScheduler();
    sched.base_domain = SchedDomain{};
    sched.base_domain.root_sched = root_sched;
    sched.current_domain = &sched.base_domain;
    sched.base_domain.push_leaf(nullptr, root_sched);
    adopt_new_object_slot(init_root_cnode->getSlot(CAP_ROOT_SCHED_NODE), nullptr, root_sched, CapRights::ALL);
    if (!cap_bind_slot<BindingSlotKind::ThreadOwnSchedNode>(
            &init_thread->own_sched_cslot, init_root_cnode->getSlot(CAP_ROOT_SCHED_NODE), init_thread)) {
        kernel_panic("Kernel: failed to bind root sched_node");
    }
    dprint("[Kernel] Root SchedNode capability created (Slot 248).\n\r");

    // 11. Setup Root IRQ sub-CNode capability (Slot 249)
    CNode* irq_cnode = boot_ram.retype_cnode(8);
    if (!irq_cnode) {
        kernel_panic("Kernel: failed to allocate root IRQ CNode");
    }
    for (std::size_t v = 33; v < oz::x86_64::IOMMU_FAULT_VECTOR; ++v) {
        g_irq_handlers[v].init(static_cast<std::uint8_t>(v));
        init_irq_handler_slot(irq_cnode->getSlot(v), static_cast<std::uint8_t>(v), &g_irq_handlers[v]);
    }
    adopt_new_object_slot(init_root_cnode->getSlot(CAP_IRQ_CNODE), nullptr, irq_cnode, CapRights::ALL);
    dprint("[Kernel] Root IRQ sub-CNode capability created (Slot 249).\n\r");

#ifdef OZ_DEBUG
    int test_res = test_cartesian_tree_algorithms();
    if (test_res == 0) {
        dprint("[Kernel] Cartesian Tree self-tests PASSED!\n\r");
    } else {
        dprint("[Kernel] Cartesian Tree self-tests FAILED at step ");
        dprint_dec(test_res);
        dprint("\n\r");
        kernel_panic("Kernel: Cartesian Tree self-tests failed");
    }

    int cap_test_res = test_capability_lifecycle_algorithms(boot_ram);
    if (cap_test_res == 0) {
        dprint("[Kernel] Capability Lifecycle self-tests PASSED!\n\r");
    } else {
        dprint("[Kernel] Capability Lifecycle self-tests FAILED at step ");
        dprint_dec(cap_test_res);
        dprint("\n\r");
        kernel_panic("Kernel: Capability Lifecycle self-tests failed");
    }

    int cnode_test_res = test_cnode_and_slotref_algorithms();
    if (cnode_test_res == 0) {
        dprint("[Kernel] CNode & cptr addressing self-tests PASSED!\n\r");
    } else {
        dprint("[Kernel] CNode & cptr addressing self-tests FAILED at step ");
        dprint_dec(cnode_test_res);
        dprint("\n\r");
        kernel_panic("Kernel: CNode & cptr addressing self-tests failed");
    }
#endif
}

void Kernel::remapKernelWX() {
    const std::uintptr_t kernel_base_virt = kernel_virt_base().raw();
    const std::uintptr_t k_start = reinterpret_cast<std::uintptr_t>(__kernel_virt_start);
    const std::uintptr_t k_end   = (reinterpret_cast<std::uintptr_t>(__kernel_virt_end) + 0xFFFULL) & ~0xFFFULL;
    const std::uintptr_t boot_start   = reinterpret_cast<std::uintptr_t>(__boot_start);
    const std::uintptr_t text_end     = reinterpret_cast<std::uintptr_t>(__text_end);
    const std::uintptr_t rodata_start = reinterpret_cast<std::uintptr_t>(__rodata_start);
    const std::uintptr_t rodata_end   = reinterpret_cast<std::uintptr_t>(__rodata_end);
    const std::uintptr_t data_start   = reinterpret_cast<std::uintptr_t>(__data_start);

    if (k_start < kernel_base_virt || k_end <= k_start) {
        kernel_panic("Kernel::remapKernelWX: invalid kernel virtual range");
    }

    const std::size_t pd_end_excl = ((k_end - kernel_base_virt) + 0x1FFFFFULL) / 0x200000ULL;
    if (pd_end_excl == 0 || pd_end_excl > 512) {
        kernel_panic("Kernel::remapKernelWX: kernel exceeds 1 GiB PD");
    }

    for (std::size_t pd_idx = 0; pd_idx < pd_end_excl; ++pd_idx) {
        PageFrameDescriptor* pt_pfd = fm.allocatePages(1);
        if (!pt_pfd) {
            kernel_panic("Kernel::remapKernelWX: failed to allocate 4 KiB PT");
        }
        PhysFrame pt_phys = fm.getPhysicalAddress(pt_pfd);
        void* pt_virt_raw = phys_to_virt(pt_phys);
        __builtin_memset(pt_virt_raw, 0, 4096);
        PageTable* pt = std::construct_at(reinterpret_cast<PageTable*>(pt_virt_raw));

        for (std::size_t pt_idx = 0; pt_idx < 512; ++pt_idx) {
            std::uintptr_t v = kernel_base_virt + pd_idx * 0x200000ULL + pt_idx * 4096ULL;
            if (v < k_start || v >= k_end) {
                continue;
            }
            PageFlags flags = PageFlags::None;
            if (v >= boot_start && v < text_end) {
                flags = PageFlags::Present; // RX
            } else if (v >= rodata_start && v < rodata_end) {
                flags = PageFlags::Present | PageFlags::NoExecute; // R
            } else if (v >= data_start && v < k_end) {
                flags = PageFlags::Present | PageFlags::Writable | PageFlags::NoExecute; // RW+NX
            } else {
                kernel_panic("Kernel::remapKernelWX: uncategorized kernel page");
            }
            (*pt)[pt_idx].set(PhysFrame::from_checked(kernel_virt_to_phys(VirtAddr::from_raw(v))), flags);
        }

        boot_pd_kernel[pd_idx].set(pt_phys, PageFlags::Present | PageFlags::Writable);
    }

    for (std::size_t pd_idx = pd_end_excl; pd_idx < 512; ++pd_idx) {
        boot_pd_kernel[pd_idx].clear();
    }

    oz::x86_64::writeCR3(oz::x86_64::readCR3());
}

void Kernel::run() {
    initSyscallAndStubs();
    remapKernelWX();
    oz::x86_64::enableCpuProtections();

    // Probe PCI topology (ACS enable, ATS disable, BAR/MSI-X cache, BME=0) before enabling IOMMU
    DeviceManager::instance().init(platform_info_->RSDP);

    // Bootstrap RamObject (4MB) for creating root server kernel objects
    dprint("[Kernel] Loading init process from initrd...\n\r");
    PageBlock boot_ut_block = fm.allocateBlock(10); // 1024 pages = 4MB
    if (!boot_ut_block) {
        kernel_panic("Kernel: failed to allocate boot_ram block");
    }
    PhysFrame boot_ut_phys = fm.getPhysicalAddress(boot_ut_block);
    RamObject boot_ram(boot_ut_phys, 1024);

    // Phase 1 IOMMU initialization (VT-d DMA translation + IRTE default-deny)
    oz::iommu::init(platform_info_->RSDP, make_boot_table_allocator(boot_ram));

    const oz_boot::BootModuleInfo* initrd_file = findBootModule("initrd.tar");
    Thread* init_thread = loadRootServerFromInitrd(boot_ram, initrd_file);

    if (init_thread) {
        setupRootServerCaps(init_thread, boot_ram, initrd_file);
        dprint("[Kernel] Init process loaded successfully (Root Scheduler).\n\r");
    } else {
        kernel_panic("Failed to load init process");
    }

    // Start APIC Timer for preemption
    oz::x86_64::initAPICTimer();

    // Initial dispatch to Root Scheduler (Init) via single-exit iretq path
    dispatch_to_user(init_thread);
}

namespace {

struct BootPageLookup {
    PhysFrame phys_frame{};
    PageFlags flags{PageFlags::None};
    bool      present{false};
};

// Boot-only helpers operating on a newly allocated PML4 not yet loaded into CR3 (no invlpg needed).
PageTable* boot_resolve_or_alloc_pt(PageTable* pml4, RamObject& boot_ram, UserVirtAddr vaddr) {
    if (!pml4) {
        return nullptr;
    }
    const VirtAddr va = vaddr.to_virt();
    const std::size_t indices[3] = {
        va.pml4_index(),
        va.pdpt_index(),
        va.pd_index(),
    };
    PageTable* cur = pml4;
    for (std::size_t step = 0; step < 3; ++step) {
        PageTableEntry& entry = (*cur)[indices[step]];
        if (!entry.isPresent()) {
            auto* child = boot_ram.retype_pagetable(static_cast<std::uint8_t>(3 - step));
            if (!child) {
                return nullptr;
            }
            entry.set(child->phys_addr(), PageFlags::Present | PageFlags::Writable | PageFlags::User);
        } else if (step > 0 && entry.isHuge()) {
            return nullptr;
        }
        cur = std::launder(phys_to_virt<PageTable>(entry.getFrame()));
    }
    return cur;
}

BootPageLookup boot_lookup_user_page(PageTable* pml4, UserVirtAddr vaddr) {
    if (!pml4) {
        return {};
    }
    const VirtAddr va = vaddr.to_virt();
    const std::size_t indices[3] = {
        va.pml4_index(),
        va.pdpt_index(),
        va.pd_index(),
    };
    PageTable* cur = pml4;
    for (std::size_t step = 0; step < 3; ++step) {
        const PageTableEntry& entry = (*cur)[indices[step]];
        if (!entry.isPresent() || (step > 0 && entry.isHuge())) {
            return {};
        }
        cur = std::launder(phys_to_virt<PageTable>(entry.getFrame()));
    }
    const PageTableEntry& leaf = (*cur)[va.pt_index()];
    if (!leaf.isPresent()) {
        return {};
    }
    return {leaf.getFrame(), leaf.getFlags(), true};
}

bool boot_map_user_page(PageTable* pml4, RamObject& boot_ram,
                        UserVirtAddr vaddr, PhysFrame pframe, PageFlags flags) {
    PageTable* pt = boot_resolve_or_alloc_pt(pml4, boot_ram, vaddr);
    if (!pt) {
        return false;
    }
    (*pt)[vaddr.to_virt().pt_index()].set(pframe, flags | PageFlags::Present | PageFlags::User);
    return true;
}

}  // namespace

Thread* Kernel::loadProcessFromElfBuffer(RamObject& boot_ram, const std::uint8_t* file_buf, std::size_t file_size) {
    if (!file_buf || file_size < sizeof(elf::Elf64_Ehdr)) {
        return nullptr;
    }

    elf::Elf64_Ehdr ehdr{};
    __builtin_memcpy(&ehdr, file_buf, sizeof(ehdr));
    if (!elf::isValidElf(&ehdr)) {
        return nullptr;
    }
    UserVirtAddr entry_va{};
    if (!UserVirtAddr::try_from(ehdr.e_entry, entry_va)) {
        return nullptr;
    }
    if (ehdr.e_phentsize != sizeof(elf::Elf64_Phdr)) {
        return nullptr;
    }
    if (ehdr.e_phoff > file_size) {
        return nullptr;
    }
    std::size_t max_phnum = (file_size - ehdr.e_phoff) / sizeof(elf::Elf64_Phdr);
    if (ehdr.e_phnum > max_phnum) {
        return nullptr;
    }

    VSpace* vspace = boot_ram.retype_pagetable(4);
    if (!vspace) return nullptr;
    PageTable* pml4 = vspace->hw_table();

    std::uintptr_t entry_point = ehdr.e_entry;

    for (std::uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        elf::Elf64_Phdr phdr{};
        __builtin_memcpy(&phdr, file_buf + ehdr.e_phoff + static_cast<std::size_t>(i) * sizeof(phdr), sizeof(phdr));
        if (phdr.p_type != elf::PT_LOAD || phdr.p_memsz == 0) {
            continue;
        }

        std::uintptr_t vaddr = phdr.p_vaddr;
        std::uint64_t memsz  = phdr.p_memsz;
        std::uint64_t filesz = phdr.p_filesz;
        std::uint64_t offset = phdr.p_offset;

        UserVirtAddr seg_va{};
        if (filesz > memsz) return nullptr;
        if (offset > file_size || filesz > file_size - offset) return nullptr;
        if (!UserVirtAddr::try_from_range(vaddr, memsz, seg_va)) return nullptr;

        std::uintptr_t vaddr_aligned = vaddr & ~0xFFFULL;
        std::uintptr_t vaddr_offset  = vaddr - vaddr_aligned;
        if (vaddr_offset > (~0ULL - 0xFFFULL) || memsz > (~0ULL - 0xFFFULL - vaddr_offset)) {
            return nullptr;
        }
        std::uint64_t map_size = (memsz + vaddr_offset + 0xFFFULL) & ~0xFFFULL;

        PageFlags seg_flags = PageFlags::Present | PageFlags::User;
        if (phdr.p_flags & elf::PF_W) {
            seg_flags |= PageFlags::Writable;
        }
        if (!(phdr.p_flags & elf::PF_X)) {
            seg_flags |= PageFlags::NoExecute;
        }

        for (std::uint64_t p = 0; p < map_size; p += PAGE_SIZE) {
            UserVirtAddr page_va{};
            if (!UserVirtAddr::try_from(vaddr_aligned + p, page_va)) return nullptr;
            std::uintptr_t page_vaddr = page_va.raw();

            PhysFrame pframe{};
            void* virt_ptr = nullptr;
            auto existing = boot_lookup_user_page(pml4, page_va);
            if (existing.present) {
                pframe = existing.phys_frame;
                virt_ptr = phys_to_virt(pframe);
                PageFlags merged_flags = PageFlags::Present | PageFlags::User;
                if (((existing.flags | seg_flags) & PageFlags::Writable) != PageFlags::None) {
                    merged_flags |= PageFlags::Writable;
                }
                if (((existing.flags & seg_flags) & PageFlags::NoExecute) != PageFlags::None) {
                    merged_flags |= PageFlags::NoExecute;
                }
                if (!boot_map_user_page(pml4, boot_ram, page_va, pframe, merged_flags)) return nullptr;
            } else {
                virt_ptr = boot_ram.alloc_back_pages(1, pframe, true);
                if (!virt_ptr) return nullptr;
                if (!boot_map_user_page(pml4, boot_ram, page_va, pframe, seg_flags)) return nullptr;
            }

            std::uint64_t page_vaddr_start = page_vaddr;
            std::uint64_t page_vaddr_end = page_vaddr_start + 4096;

            if (page_vaddr_start < vaddr + filesz && page_vaddr_end > vaddr) {
                std::uint64_t copy_start = std::max(page_vaddr_start, static_cast<std::uint64_t>(vaddr));
                std::uint64_t copy_end = std::min(page_vaddr_end, static_cast<std::uint64_t>(vaddr + filesz));
                std::uint64_t copy_size = copy_end - copy_start;
                std::uint64_t file_offset = offset + (copy_start - vaddr);
                std::uint64_t page_offset = copy_start - page_vaddr_start;

                std::memcpy(reinterpret_cast<std::uint8_t*>(virt_ptr) + page_offset,
                            file_buf + file_offset,
                            copy_size);
            }
        }
    }

    PhysFrame stack_phys0{};
    void* stack_mem0 = boot_ram.alloc_back_pages(1, stack_phys0, true);
    PhysFrame stack_phys1{};
    void* stack_mem1 = boot_ram.alloc_back_pages(1, stack_phys1, true);
    if (!stack_mem0 || !stack_mem1) return nullptr;

    UserVirtAddr stack_va0{}, stack_va1{};
    if (!UserVirtAddr::try_from(0x700000000000ULL - 8192, stack_va0) ||
        !UserVirtAddr::try_from(0x700000000000ULL - 4096, stack_va1)) {
        return nullptr;
    }
    constexpr PageFlags stack_flags =
        PageFlags::Present | PageFlags::Writable | PageFlags::User | PageFlags::NoExecute;
    if (!boot_map_user_page(pml4, boot_ram, stack_va0, stack_phys0, stack_flags)) return nullptr;
    if (!boot_map_user_page(pml4, boot_ram, stack_va1, stack_phys1, stack_flags)) return nullptr;

    CNode* init_root_cnode = boot_ram.retype_cnode(12);
    if (!init_root_cnode) return nullptr;

    Thread* user_thread = boot_ram.retype_tcb();
    if (!user_thread) return nullptr;

    adopt_new_object_slot(&user_thread->root_cslot, nullptr, init_root_cnode, CapRights::ALL);
    adopt_new_object_slot(init_root_cnode->getSlot(CAP_SELF_TCB), nullptr, user_thread, CapRights::ALL);

    // Slot 0: VSpace (Level 4 PageTableObject)
    adopt_new_object_slot(init_root_cnode->getSlot(0), nullptr, vspace, 4, CapRights::ALL);
    if (!cap_bind_slot<BindingSlotKind::ThreadVSpace>(
            &user_thread->vspace_cslot, init_root_cnode->getSlot(0), user_thread)) {
        return nullptr;
    }

    user_thread->trap_frame = TrapFrame{};
    user_thread->trap_frame.rip = entry_point;
    user_thread->trap_frame.cs = USER_CS_SELECTOR;
    user_thread->trap_frame.rflags = USER_RFLAGS_FIXED;
    user_thread->trap_frame.rsp = 0x700000000000ULL - 8;
    user_thread->trap_frame.ss = USER_DS_SELECTOR;
    user_thread->trap_frame.trap_num = TRAP_NUM_SYSCALL;
    user_thread->user_fs_base = 0;
    user_thread->user_gs_base = 0;
    user_thread->state = ThreadState::Runnable;

    return user_thread;
}

}  // namespace oz
