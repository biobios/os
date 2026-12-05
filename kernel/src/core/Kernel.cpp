#include "core/Kernel.hpp"

#include <cstdint>
#include <memory>

#include <oz/BootInfo.hpp>
#include "core/CpuLocal.hpp"
#include "core/KernelUtils.hpp"
#include "core/Channel.hpp"
#include "core/IRQDispatch.hpp"
#include "core/IRQHandler.hpp"
#include "core/Syscall.hpp"
#include "core/TCB.hpp"
#include "core/UntypedMemory.hpp"
#include "core/VSpace.hpp"
#include "drivers/pci/PCIUtils.hpp"
#include "hardware/ACPIUtils.hpp"
#include "hardware/x86_64.hpp"
#include "memory/paging.hpp"
#include <oz/ELF.hpp>
#include "utils/new_delete.hpp"
#include "utils/utils.hpp"
#include "core/SavedInterruptFrame.hpp"
#include "core/Baton.hpp"
#include "core/CartesianTreeTest.hpp"
#include "core/CapabilityLifecycleTest.hpp"
#include "core/CNodeTest.hpp"

namespace oz {

SavedInterruptFrame g_saved_interrupt_frame;
Scheduler* g_scheduler_ptr = nullptr;
static Kernel* g_kernel_instance = nullptr;

Kernel& Kernel::instance() {
    return *g_kernel_instance;
}

Kernel::Kernel(oz_boot::PlatformInfo* platformInfo)
    : fm(&platformInfo->memory_map, oz::paging::x86_64::page_sizes[0])
    , pt_manager(getMasterPML4())
    , kernel_space(getMasterPML4(), createPhysicalAddress<PageTable>(reinterpret_cast<std::uintptr_t>(getMasterPML4()) - oz::KERNEL_VIRT_OFFSET))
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

Kernel::BootDevices Kernel::probeBootDevices() {
    BootDevices devices;
    if (!platform_info_->RSDP) return devices;

    auto* rsdp = reinterpret_cast<ACPI::RootSystemDescriptionPointer*>(platform_info_->RSDP);
    auto* xsdt = oz::phys_to_virt(createPhysicalAddress<ACPI::ExtendedSystemDescriptionTable>(rsdp->XsdtAddress));
    ACPIUtils::ExtendedSystemDescriptionTableWrapper xsdtWrapper(xsdt);
    
    auto* mcfg = xsdtWrapper.getTable<PCIe::MemorymappedConfigurationSpaceDescriptionTable>();
    if (!mcfg) return devices;

    PCIUtils::MemorymappedConfigurationSpaceWrapper mcfgWrapper(mcfg);

    // 1. Probe AHCI Controller
    PCIUtils::PCIFunction ahci_func = mcfgWrapper.findFunction(0x01, 0x06, 0x01);
    if (ahci_func) {
        auto* ahci_header = reinterpret_cast<volatile PCI::PCIConfigurationHeaderType0*>(ahci_func.header);
        devices.ahci_abar_phys = ahci_header->BaseAddressRegister[5] & 0xFFFFFFFFFFFFFFF0;
        
        char hex_buf[19] = "0x";
        const char hex_chars[] = "0123456789ABCDEF";
        for (int h = 0; h < 16; h++) {
            hex_buf[2 + h] = hex_chars[(devices.ahci_abar_phys >> (60 - h * 4)) & 0xF];
        }
        hex_buf[18] = '\0';
        dprint("[Kernel] AHCI ABAR phys: ");
        dprint(hex_buf);
        dprint("\n\r");

        // Enable PCI bus master and memory space access
        ahci_func.header->Command |= 0b110;
    }
    
    // 2. Probe xHCI Controller
    PCIUtils::PCIFunction xhci_func = mcfgWrapper.findFunction(0x0C, 0x03, 0x30);
    if (xhci_func) {
        dprint("[Kernel] Found xHCI Controller! Setting up for user space...\n\r");
        std::uint32_t bar0 = xhci_func.header->BaseAddressRegister[0];
        std::uint32_t bar1 = xhci_func.header->BaseAddressRegister[1];
        devices.xhci_bar_phys = bar0 & ~0xFULL;
        if ((bar0 & 0b110) == 0b100) {
            devices.xhci_bar_phys |= static_cast<std::uint64_t>(bar1) << 32;
        }
        
        char hex_buf[19] = "0x";
        const char hex_chars[] = "0123456789ABCDEF";
        for (int h = 0; h < 16; h++) {
            hex_buf[2 + h] = hex_chars[(devices.xhci_bar_phys >> (60 - h * 4)) & 0xF];
        }
        hex_buf[18] = '\0';
        dprint("[Kernel] xHCI BAR phys: ");
        dprint(hex_buf);
        dprint("\n\r");
        
        // Enable PCI bus master and memory space access, disable INTx
        xhci_func.header->Command |= (1 << 10) | 0b110;
        
        std::uint8_t msi_offset;
        if (xhci_func.findCapability(PCI::CapabilityID_MSI, &msi_offset)) {
            PCIUtils::MSICapabilityWrapper msi(xhci_func, msi_offset);
            msi.setMessageAddress(PCI::x86_64::makeMSIMessageAddress(oz::x86_64::getLocalAPICID()));
            msi.setMessageData(PCI::x86_64::makeMSIMessageData(0x40));
            msi.enable();
        } else if (xhci_func.findCapability(PCI::CapabilityID_MSIX, &msi_offset)) {
            PCIUtils::MSIXCapabilityWrapper msix(xhci_func, msi_offset);
            msix.setEntry(0, 0, PCI::x86_64::makeMSIMessageData(0x40), PCI::x86_64::makeMSIMessageAddress(oz::x86_64::getLocalAPICID()));
            msix.enable();
        }
    } else {
        dprint("[Kernel] xHCI Controller NOT FOUND!\n\r");
    }

    return devices;
}

const oz_boot::BootModuleInfo* Kernel::findBootModule(const char* name) {
    for (std::uint64_t i = 0; i < platform_info_->num_modules; ++i) {
        bool match = true;
        for (int j = 0; name[j] != '\0'; ++j) {
            if (platform_info_->modules[i].name[j] != name[j]) {
                match = false;
                break;
            }
        }
        if (match) {
            return &platform_info_->modules[i];
        }
    }
    return nullptr;
}

Thread* Kernel::loadRootServerFromInitrd(UntypedMemory& boot_untyped, const oz_boot::BootModuleInfo* initrd_file) {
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
                file_size = (file_size * 8) + (size_str[i] - '0');
            }
        }
        
        const std::uint8_t* file_data = tar_ptr + offset + 512;
        
        bool is_init = true;
        const char* init_name = "init";
        for (int j = 0; j < 4; ++j) {
            if (name[j] != init_name[j]) is_init = false;
        }
        
        if (is_init) {
            return loadProcessFromElfBuffer(boot_untyped, file_data, file_size);
        }
        
        offset += 512 + ((file_size + 511) & ~511ULL);
    }

    return nullptr;
}

// 16 ページの 4KB MMIO ページをマップした Level 1 PT
static PageTableObject* create_mmio_pt(UntypedMemory& ut, std::uintptr_t phys_base, std::size_t num_pages) {
    std::uintptr_t pt_frame_phys = 0;
    void* pt_mem = ut.allocateBytes(4096, 4096, pt_frame_phys);
    if (!pt_mem) return nullptr;
    auto* pt_obj = ut.allocateObject<PageTableObject>(1);
    if (!pt_obj) return nullptr;
    pt_obj->bind_direct_phys(pt_frame_phys, 1);
    PageTable* hw = pt_obj->hw_table();
    hw->clear();

    for (std::size_t i = 0; i < num_pages && i < 512; ++i) {
        PageFlags pflags = PageFlags::Present | PageFlags::User | PageFlags::Writable | PageFlags::CacheDisable;
        (*hw)[i].set(phys_base + i * 4096, pflags);
    }
    return pt_obj;
}

// 物理ページ群をマップした Level 2 PD
static PageTableObject* create_shared_pd(UntypedMemory& ut, std::uintptr_t phys_base, std::size_t num_pages, bool writable, bool nocache) {
    std::uintptr_t pd_frame_phys = 0;
    void* pd_mem = ut.allocateBytes(4096, 4096, pd_frame_phys);
    if (!pd_mem) return nullptr;
    auto* pd_obj = ut.allocateObject<PageTableObject>(2);
    if (!pd_obj) return nullptr;
    pd_obj->bind_direct_phys(pd_frame_phys, 2);
    PageTable* hw_pd = pd_obj->hw_table();
    hw_pd->clear();

    std::size_t pages_mapped = 0;
    for (std::size_t pd_idx = 0; pages_mapped < num_pages && pd_idx < 512; ++pd_idx) {
        std::uintptr_t pt_frame_phys = 0;
        void* pt_mem = ut.allocateBytes(4096, 4096, pt_frame_phys);
        if (!pt_mem) break;
        auto* pt_obj = ut.allocateObject<PageTableObject>(1);
        if (!pt_obj) break;
        pt_obj->bind_direct_phys(pt_frame_phys, 1);
        PageTable* hw_pt = pt_obj->hw_table();
        hw_pt->clear();

        for (std::size_t pt_idx = 0; pt_idx < 512 && pages_mapped < num_pages; ++pt_idx, ++pages_mapped) {
            PageFlags pflags = PageFlags::Present | PageFlags::User;
            if (writable) pflags = pflags | PageFlags::Writable;
            if (nocache)  pflags = pflags | PageFlags::CacheDisable;
            (*hw_pt)[pt_idx].set(phys_base + pages_mapped * 4096, pflags);
        }

        PageFlags pd_flags = PageFlags::Present | PageFlags::User;
        if (writable) pd_flags = pd_flags | PageFlags::Writable;
        (*hw_pd)[pd_idx].set(pt_frame_phys, pd_flags);
    }
    return pd_obj;
}

void Kernel::setupRootServerCaps(Thread* init_thread, UntypedMemory& boot_untyped, const BootDevices& devices, const oz_boot::BootModuleInfo* initrd_file) {
    auto root_cap = TypedCap<CNodeData>::from(&init_thread->root_cslot);
    if (!root_cap || !root_cap->cnode) return;
    CNode* init_root_cnode = root_cap->cnode;

    // 2. Setup 64MB UntypedMemory for Init (Slot 240, for backwards compatibility)
    auto ut_block = fm.allocateBlock(14); // 16384 pages = 64MB
    std::uintptr_t ut_phys = fm.getPhysicalAddress(ut_block).get();
    init_untyped_slot(init_root_cnode->getSlot(240), ut_phys, 16384 * 4096, false);

    // 2.1 Allocate BootInfo frame BEFORE harvesting remaining physical memory
    std::uint64_t initrd_offset = 0;
    if (initrd_file && initrd_file->base_address) {
        std::uintptr_t initrd_raw_phys = initrd_file->base_address - oz::DIRECT_MAP_OFFSET;
        initrd_offset = initrd_raw_phys & 0xFFFULL;
    }

    auto* pfd = fm.allocatePages(1);
    std::uint64_t bootinfo_phys = pfd ? fm.getPhysicalAddress(pfd).get() : 0;
    oz::BootInfo* bootinfo_virt = nullptr;
    if (bootinfo_phys) {
        bootinfo_virt = reinterpret_cast<oz::BootInfo*>(phys_to_virt(createPhysicalAddress<void>(bootinfo_phys)));
        bootinfo_virt->ahci_abar_phys = devices.ahci_abar_phys;
        bootinfo_virt->xhci_bar_phys = devices.xhci_bar_phys;
        bootinfo_virt->initrd_size = initrd_file ? initrd_file->size : 0;
        bootinfo_virt->initrd_offset = initrd_offset;
        bootinfo_virt->fb_phys_addr = reinterpret_cast<std::uintptr_t>(platform_info_->frame_buffer_base) - oz::DIRECT_MAP_OFFSET;
        bootinfo_virt->fb_size = platform_info_->frame_buffer_size;
        bootinfo_virt->fb_width = platform_info_->frame_buffer_horizontal;
        bootinfo_virt->fb_height = platform_info_->frame_buffer_vertical;
    }

    // 2.5 Transfer all remaining physical memory to Init as UntypedMemory capabilities (Slots 200..)
    std::uint32_t untyped_start_slot = CAP_RESERVED_SYSTEM_START;
    std::uint32_t untyped_count = 0;
    fm.forEachRemainingRegion([&](std::uintptr_t base, std::size_t size) {
        if (size < 64 * 1024) return;
        if (untyped_start_slot + untyped_count >= CAP_UNTYPED) return;
        init_untyped_slot(init_root_cnode->getSlot(untyped_start_slot + untyped_count), base, size, false);
        untyped_count++;
    });
    dprint("[Kernel] Transferred system physical memory to Init as UntypedMemory caps.\n\r");

    if (bootinfo_virt) {
        bootinfo_virt->untyped_cap_start = untyped_start_slot;
        bootinfo_virt->untyped_cap_count = untyped_count;

        init_frame_slot(init_root_cnode->getSlot(CAP_BOOTINFO), bootinfo_phys, 4096, CapRights::ALL);
        dprint("[Kernel] BootInfo capability created.\n\r");
    }

    // 3. AHCI MMIO Frame (Slot 241)
    if (devices.ahci_abar_phys != 0) {
        init_frame_slot(init_root_cnode->getSlot(CAP_AHCI_MMIO), devices.ahci_abar_phys, 4096, CapRights::ALL, true);
    }

    // 4. xHCI MMIO PageTable (Slot 242, 64KB = 16 pages)
    if (devices.xhci_bar_phys != 0) {
        auto* xhci_pt = create_mmio_pt(boot_untyped, devices.xhci_bar_phys, 16);
        if (xhci_pt) {
            init_pagetable_object_slot(init_root_cnode->getSlot(CAP_XHCI_MMIO), xhci_pt, 1, CapRights::ALL);
            dprint("[Kernel] xHCI MMIO PageTable capability created (Slot 242).\n\r");
        }
    }

    // 6. Setup InitRD Level 2 PD capability (Slot 244)
    if (initrd_file && initrd_file->base_address) {
        std::uintptr_t initrd_raw_phys = initrd_file->base_address - oz::DIRECT_MAP_OFFSET;
        std::uintptr_t initrd_aligned_phys = initrd_raw_phys & ~0xFFFULL;
        std::size_t initrd_pages = (initrd_file->size + initrd_offset + 4095) / 4096;
        auto* initrd_pd = create_shared_pd(boot_untyped, initrd_aligned_phys, initrd_pages, /*writable=*/false, /*nocache=*/false);
        if (initrd_pd) {
            init_pagetable_object_slot(init_root_cnode->getSlot(CAP_INITRD), initrd_pd, 2, CapRights::ALL);
            dprint("[Kernel] InitRD PD capability created (Slot 244).\n\r");
        }
    }

    // 7. Setup Self CNode capability (Slot 245)
    init_cnode_slot(init_root_cnode->getSlot(CAP_SELF_CNODE), init_root_cnode, CapRights::ALL);
    dprint("[Kernel] Self CNode capability created (Slot 245).\n\r");

    // 8. Setup FrameBuffer Level 2 PD capability (Slot 246)
    std::uintptr_t fb_phys = reinterpret_cast<std::uintptr_t>(platform_info_->frame_buffer_base) - oz::DIRECT_MAP_OFFSET;
    std::uint64_t fb_size = platform_info_->frame_buffer_size;
    if (fb_phys != 0 && fb_size != 0) {
        std::size_t fb_pages = (fb_size + 4095) / 4096;
        auto* fb_pd = create_shared_pd(boot_untyped, fb_phys, fb_pages, /*writable=*/true, /*nocache=*/true);
        if (fb_pd) {
            init_pagetable_object_slot(init_root_cnode->getSlot(CAP_FRAMEBUFFER), fb_pd, 2, CapRights::ALL);
            dprint("[Kernel] FrameBuffer PD capability created (Slot 246).\n\r");
        }
    }

    // 9. Setup Root IOPort capability (Slot 247)
    init_ioport_slot(init_root_cnode->getSlot(CAP_ROOT_IOPORT), 0x0000, 0x10000);
    dprint("[Kernel] Root IOPort capability created (Slot 247).\n\r");

    // 10. Setup Root Baton capability (Slot 248)
    auto* root_baton = boot_untyped.allocateObject<Baton>(true);
    if (root_baton) {
        root_baton->is_infinite = true;
        root_baton->remaining = ~0ULL;
        root_baton->quantum = ~0ULL;
        root_baton->thread = init_thread;
        root_baton->state = BatonState::RUNNING;
        init_thread->own_baton = root_baton;
        Kernel::instance().getScheduler().cartesian_root = root_baton;
        Kernel::instance().getScheduler().running_baton = root_baton;
        Kernel::instance().getScheduler().root_baton = root_baton;
        init_baton_slot(init_root_cnode->getSlot(CAP_ROOT_BATON), root_baton, CapRights::ALL);
        dprint("[Kernel] Root Baton capability created (Slot 248).\n\r");

        // 11. Setup Root IRQ sub-CNode capability (Slot 249)
        CNode* irq_cnode = boot_untyped.retypeCNode(8);
        if (irq_cnode) {
            for (std::size_t v = 33; v < 255; ++v) {
                g_irq_handlers[v].init(static_cast<std::uint8_t>(v));
                init_irq_handler_slot(irq_cnode->getSlot(v), static_cast<std::uint8_t>(v), &g_irq_handlers[v]);
            }
            init_cnode_slot(init_root_cnode->getSlot(CAP_IRQ_CNODE), irq_cnode, CapRights::ALL);
            dprint("[Kernel] Root IRQ sub-CNode capability created (Slot 249).\n\r");
        }

        int test_res = test_cartesian_tree_algorithms();
        if (test_res == 0) {
            dprint("[Kernel] Cartesian Tree self-tests PASSED!\n\r");
        } else {
            dprint("[Kernel] Cartesian Tree self-tests FAILED at step ");
            dprint_dec(test_res);
            dprint("\n\r");
        }

        int cap_test_res = test_capability_lifecycle_algorithms();
        if (cap_test_res == 0) {
            dprint("[Kernel] Capability Lifecycle self-tests PASSED!\n\r");
        } else {
            dprint("[Kernel] Capability Lifecycle self-tests FAILED at step ");
            dprint_dec(cap_test_res);
            dprint("\n\r");
        }

        int cnode_test_res = test_cnode_and_slotref_algorithms();
        if (cnode_test_res == 0) {
            dprint("[Kernel] CNode & cptr addressing self-tests PASSED!\n\r");
        } else {
            dprint("[Kernel] CNode & cptr addressing self-tests FAILED at step ");
            dprint_dec(cnode_test_res);
            dprint("\n\r");
        }
    }
}

void Kernel::run() {
    initSyscallAndStubs();

    BootDevices devices = probeBootDevices();

    // Bootstrap UntypedMemory (4MB) for creating root server kernel objects
    dprint("[Kernel] Loading init process from initrd...\n\r");
    PageBlock boot_ut_block = fm.allocateBlock(10); // 1024 pages = 4MB
    std::uintptr_t boot_ut_phys = fm.getPhysicalAddress(boot_ut_block).get();
    UntypedMemory boot_untyped(boot_ut_phys, 1024 * 4096, nullptr, nullptr, false, true);

    const oz_boot::BootModuleInfo* initrd_file = findBootModule("initrd.tar");
    Thread* init_thread = loadRootServerFromInitrd(boot_untyped, initrd_file);

    if (init_thread) {
        setupRootServerCaps(init_thread, boot_untyped, devices, initrd_file);
        dprint("[Kernel] Init process loaded successfully (Root Scheduler).\n\r");
    } else {
        kernel_panic("Failed to load init process");
    }

    // Start APIC Timer for preemption
    oz::x86_64::initAPICTimer(oz::x86_64::APIC_TIMER_VECTOR);

    // Initial dispatch to Root Scheduler (Init) via single-exit iretq path
    dispatch_to_user(init_thread, DispatchMode::Normal);
}

Thread* Kernel::loadProcessFromElfBuffer(UntypedMemory& boot_untyped, const std::uint8_t* file_buf, std::size_t file_size) {
    (void)file_size;

    std::uintptr_t init_pml4_phys = 0;
    void* init_pml4_mem = boot_untyped.allocateBytes(4096, 4096, init_pml4_phys);
    if (!init_pml4_mem) return nullptr;

    auto user_as = ProcessAddressSpace::createFromPhysical(
        createPhysicalAddress<PageTable>(init_pml4_phys), kernel_space);
    if (!user_as.isValid()) return nullptr;

    auto ensure_pt = [&](std::uintptr_t vaddr) -> bool {
        for (std::uint8_t lvl = 3; lvl >= 1; --lvl) {
            if (user_as.getMissingTableLevel(vaddr) == lvl) {
                std::uintptr_t pt_phys = 0;
                void* pt_mem = boot_untyped.allocateBytes(4096, 4096, pt_phys);
                if (!pt_mem) return false;
                utils::memset(pt_mem, 0, 4096);
                if (!user_as.installPageTable(vaddr, createPhysicalAddress<PageTable>(pt_phys), lvl)) {
                    return false;
                }
            }
        }
        return true;
    };

    auto* elf_header = reinterpret_cast<const elf::Elf64_Ehdr*>(file_buf);
    if (!elf::isValidElf(elf_header)) {
        return nullptr;
    }

    std::uintptr_t entry_point = elf_header->e_entry;
    auto* phdr_table = reinterpret_cast<const elf::Elf64_Phdr*>(file_buf + elf_header->e_phoff);
    
    for (int i = 0; i < elf_header->e_phnum; ++i) {
        if (phdr_table[i].p_type == elf::PT_LOAD) {
            std::uintptr_t vaddr = phdr_table[i].p_vaddr;
            std::uint64_t memsz = phdr_table[i].p_memsz;
            std::uint64_t filesz = phdr_table[i].p_filesz;
            std::uint64_t offset = phdr_table[i].p_offset;
            
            std::uintptr_t vaddr_aligned = vaddr & ~0xFFFULL;
            std::uintptr_t vaddr_offset = vaddr - vaddr_aligned;
            std::uint64_t map_size = (memsz + vaddr_offset + 0xFFF) & ~0xFFFULL;
            
            for (std::uint64_t p = 0; p < map_size; p += 4096) {
                std::uintptr_t paddr = 0;
                void* virt_ptr = boot_untyped.allocateBytes(4096, 4096, paddr);
                if (virt_ptr) {
                    MemoryFlags flags = MemoryFlags::Present | MemoryFlags::User;
                    if (phdr_table[i].p_flags & elf::PF_W) flags = flags | MemoryFlags::Writable;
                    if (phdr_table[i].p_flags & elf::PF_X) flags = flags | MemoryFlags::Executable;
                    
                    if (!ensure_pt(vaddr_aligned + p)) return nullptr;
                    user_as.mapUser(vaddr_aligned + p, paddr, flags);
                    
                    utils::memset(virt_ptr, 0, 4096);
                    
                    std::uint64_t page_vaddr_start = vaddr_aligned + p;
                    std::uint64_t page_vaddr_end = page_vaddr_start + 4096;
                    
                    if (page_vaddr_start < vaddr + filesz && page_vaddr_end > vaddr) {
                        std::uint64_t copy_start = utils::max(page_vaddr_start, static_cast<std::uint64_t>(vaddr));
                        std::uint64_t copy_end = utils::min(page_vaddr_end, static_cast<std::uint64_t>(vaddr + filesz));
                        std::uint64_t copy_size = copy_end - copy_start;
                        std::uint64_t file_offset = offset + (copy_start - vaddr);
                        std::uint64_t page_offset = copy_start - page_vaddr_start;
                        
                        utils::memcpy(reinterpret_cast<std::uint8_t*>(virt_ptr) + page_offset, 
                                        file_buf + file_offset, 
                                        copy_size);
                    }
                }
            }
        }
    }

    std::uintptr_t stack_phys0 = 0;
    void* stack_mem0 = boot_untyped.allocateBytes(4096, 4096, stack_phys0);
    std::uintptr_t stack_phys1 = 0;
    void* stack_mem1 = boot_untyped.allocateBytes(4096, 4096, stack_phys1);
    if (!stack_mem0 || !stack_mem1) return nullptr;

    std::uintptr_t stack_virt = 0x700000000000 - 8192;
    if (!ensure_pt(stack_virt)) return nullptr;
    user_as.mapUser(stack_virt, stack_phys0, MemoryFlags::Present | MemoryFlags::Writable | MemoryFlags::User);
    user_as.mapUser(stack_virt + 4096, stack_phys1, MemoryFlags::Present | MemoryFlags::Writable | MemoryFlags::User);
    
    auto* as_obj = boot_untyped.allocateObject<ProcessAddressSpace>(std::move(user_as));
    if (!as_obj) return nullptr;

    CNode* init_root_cnode = boot_untyped.retypeCNode(12);
    if (!init_root_cnode) return nullptr;

    TCB* user_tcb = boot_untyped.retypeTCB(oz::unblock_thread);
    if (!user_tcb) return nullptr;
    Thread* user_thread = user_tcb->getThread();

    init_cnode_slot(&user_thread->root_cslot, init_root_cnode, CapRights::ALL);
    init_tcb_slot(init_root_cnode->getSlot(CAP_SELF_TCB), user_tcb, CapRights::ALL);

    // Slot 0: VSpace (Level 4 PageTableObject)
    auto* vspace = boot_untyped.allocateObject<VSpace>(4);
    if (!vspace) return nullptr;
    vspace->bind_direct_phys(init_pml4_phys, 4);
    init_pagetable_object_slot(init_root_cnode->getSlot(0), vspace, 4, CapRights::ALL);

    user_thread->pml4_phys = as_obj->getArchContext().getPhysicalPML4();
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
    user_thread->cleanup = nullptr;

    return user_thread;
}

}  // namespace oz
