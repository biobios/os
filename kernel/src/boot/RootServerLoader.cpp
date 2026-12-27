#include "boot/RootServerLoader.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>

#include <oz/BootInfo.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/ELF.hpp>

#include "core/cap/CNode.hpp"
#include "core/cap/Capability.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/sched/Thread.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "memory/FrameManager.hpp"
#include "memory/PageTable.hpp"
#include "utils/utils.hpp"

namespace oz {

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
            PhysFrame pt_phys{};
            void* pt_virt = boot_ram.alloc_back_pages(1, pt_phys, true);
            if (!pt_virt) {
                return nullptr;
            }
            std::construct_at(reinterpret_cast<PageTable*>(pt_virt));
            entry.set(pt_phys, PageFlags::Present | PageFlags::Writable | PageFlags::User);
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

bool validate_elf_header(const std::uint8_t* file_buf,
                         std::size_t file_size,
                         elf::Elf64_Ehdr& out_ehdr) {
    if (!file_buf || file_size < sizeof(elf::Elf64_Ehdr)) {
        return false;
    }

    elf::Elf64_Ehdr ehdr{};
    __builtin_memcpy(&ehdr, file_buf, sizeof(ehdr));
    if (!elf::isValidElf(&ehdr)) {
        return false;
    }
    UserVirtAddr entry_va{};
    if (!UserVirtAddr::try_from(ehdr.e_entry, entry_va)) {
        return false;
    }
    if (ehdr.e_phentsize != sizeof(elf::Elf64_Phdr)) {
        return false;
    }
    if (ehdr.e_phoff > file_size) {
        return false;
    }
    std::size_t max_phnum = (file_size - ehdr.e_phoff) / sizeof(elf::Elf64_Phdr);
    if (ehdr.e_phnum > max_phnum) {
        return false;
    }
    out_ehdr = ehdr;
    return true;
}

bool load_elf_segments(PageTable* pml4,
                       RamObject& boot_ram,
                       const std::uint8_t* file_buf,
                       std::size_t file_size,
                       const elf::Elf64_Ehdr& ehdr) {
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
        if (filesz > memsz) return false;
        if (offset > file_size || filesz > file_size - offset) return false;
        if (!UserVirtAddr::try_from_range(vaddr, memsz, seg_va)) return false;

        std::uintptr_t vaddr_aligned = vaddr & ~0xFFFULL;
        std::uintptr_t vaddr_offset  = vaddr - vaddr_aligned;
        if (vaddr_offset > (~0ULL - 0xFFFULL) || memsz > (~0ULL - 0xFFFULL - vaddr_offset)) {
            return false;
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
            if (!UserVirtAddr::try_from(vaddr_aligned + p, page_va)) return false;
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
                if (!boot_map_user_page(pml4, boot_ram, page_va, pframe, merged_flags)) return false;
            } else {
                virt_ptr = boot_ram.alloc_back_pages(1, pframe, true);
                if (!virt_ptr) return false;
                if (!boot_map_user_page(pml4, boot_ram, page_va, pframe, seg_flags)) return false;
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
    return true;
}

bool map_initial_user_stack(PageTable* pml4, RamObject& boot_ram) {
    PhysFrame stack_phys0{};
    void* stack_mem0 = boot_ram.alloc_back_pages(1, stack_phys0, true);
    PhysFrame stack_phys1{};
    void* stack_mem1 = boot_ram.alloc_back_pages(1, stack_phys1, true);
    if (!stack_mem0 || !stack_mem1) return false;

    UserVirtAddr stack_va0{}, stack_va1{};
    if (!UserVirtAddr::try_from(0x700000000000ULL - 8192, stack_va0) ||
        !UserVirtAddr::try_from(0x700000000000ULL - 4096, stack_va1)) {
        return false;
    }
    constexpr PageFlags stack_flags =
        PageFlags::Present | PageFlags::Writable | PageFlags::User | PageFlags::NoExecute;
    if (!boot_map_user_page(pml4, boot_ram, stack_va0, stack_phys0, stack_flags)) return false;
    if (!boot_map_user_page(pml4, boot_ram, stack_va1, stack_phys1, stack_flags)) return false;
    return true;
}

Thread* create_initial_user_thread(RamObject& boot_ram,
                                   RefPtr<VSpace> vspace,
                                   std::uintptr_t entry_point) {
    RefPtr<CNode> init_root_cnode = boot_ram.retype_cnode(12);
    if (!init_root_cnode) return nullptr;
    CNode* cnode_ptr = init_root_cnode.get();

    RefPtr<Thread> user_thread = boot_ram.retype_tcb();
    if (!user_thread) return nullptr;
    Thread* thread_ptr = user_thread.get();

    CdtRoot* init_cn_root = init_root_cnode->cdt_root_ptr();
    CdtRoot* user_t_root = user_thread->cdt_root_ptr();
    CdtRoot* vs_root = vspace->cdt_root_ptr();
    thread_ptr->root_cslot = CNodeSlot::create(init_cn_root, CapRights::ALL, std::move(init_root_cnode));
    *cnode_ptr->getSlot(CAP_SELF_TCB) = CapSlot::create<TcbData>(user_t_root, CapRights::ALL, std::move(user_thread));

    // Slot 0: VSpace (Level 4 PageTableObject)
    *cnode_ptr->getSlot(0) = CapSlot::create<PageTableData>(
        vs_root, CapType::VSpace, CapRights::ALL, std::move(vspace));
    auto vspace_ref = CapSlotRefOf<PageTableData>::try_from(cnode_ptr->getSlot(0));
    if (!vspace_ref) {
        return nullptr;
    }
    thread_ptr->vspace_cslot = PageTableData::create_bound_vspace(*vspace_ref, thread_ptr);

    thread_ptr->trap_frame = TrapFrame{};
    thread_ptr->trap_frame.rip = entry_point;
    thread_ptr->trap_frame.cs = USER_CS_SELECTOR;
    thread_ptr->trap_frame.rflags = USER_RFLAGS_FIXED;
    thread_ptr->trap_frame.rsp = 0x700000000000ULL - 8;
    thread_ptr->trap_frame.ss = USER_DS_SELECTOR;
    thread_ptr->trap_frame.trap_num = TRAP_NUM_SYSCALL;
    thread_ptr->user_fs_base = 0;
    thread_ptr->user_gs_base = 0;
    thread_ptr->state = ThreadState::Runnable;

    return thread_ptr;
}

std::uint32_t transfer_remaining_ram_caps(CNode* init_root_cnode,
                                          RamObject& boot_ram,
                                          x86_64::FrameManager& fm,
                                          CapRights ram_all) {
    constexpr std::uint32_t ram_start_slot = CAP_RESERVED_SYSTEM_START;
    std::uint32_t ram_count = 0;
    auto add_ram_region = [&](std::uintptr_t rbase, std::size_t rsize) {
        if (rsize < 64uz * 1024) return;
        if (ram_start_slot + ram_count >= CAP_CPU_CONTROL) return;
        std::uintptr_t aligned_base = (rbase + 4095) & ~0xFFFULL;
        std::uintptr_t aligned_end  = (rbase + rsize) & ~0xFFFULL;
        if (aligned_end <= aligned_base) return;
        std::size_t pages = (aligned_end - aligned_base) / 4096ULL;
        if (pages < 16) return;
        void* region_meta = boot_ram.alloc_front(sizeof(RamObject), alignof(RamObject));
        if (!region_meta) {
            kernel_panic("Kernel: failed to allocate RamObject metadata");
        }
        RefPtr<RamObject> region_ram = make_ref_at<RamObject>(region_meta, PhysFrame::from_raw_checked(aligned_base), pages);
        CdtRoot* region_root = region_ram->cdt_root_ptr();
        *init_root_cnode->getSlot(ram_start_slot + ram_count) = CapSlot::create<RamData>(region_root, ram_all, std::move(region_ram));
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
    return ram_count;
}

void setup_boot_memory_caps(CNode* init_root_cnode,
                            RamObject& boot_ram,
                            const oz_boot::BootModuleInfo* initrd_file,
                            x86_64::FrameManager& fm,
                            const oz_boot::PlatformInfo* platform_info) {
    // Setup 64MB RAM for Init (Slot 240 CAP_RAM)
    auto ut_block = fm.allocateBlock(14); // 16384 pages = 64MB
    if (!ut_block) {
        kernel_panic("Kernel: failed to allocate init 64MB RAM block");
    }
    PhysFrame ut_phys = fm.getPhysicalAddress(ut_block);
    void* ram_meta = boot_ram.alloc_front(sizeof(RamObject), alignof(RamObject));
    if (!ram_meta) {
        kernel_panic("Kernel: failed to allocate init RamObject metadata");
    }
    RefPtr<RamObject> init_ram = make_ref_at<RamObject>(ram_meta, ut_phys, 16384);
    CdtRoot* init_ram_root = init_ram->cdt_root_ptr();
    constexpr CapRights ram_all = CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL);
    *init_root_cnode->getSlot(CAP_RAM) = CapSlot::create<RamData>(init_ram_root, ram_all, std::move(init_ram));

    // Allocate BootInfo frame BEFORE harvesting remaining physical memory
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
    bootinfo_virt->fb_phys_addr = platform_info->frame_buffer_base
        ? virt_to_phys_direct(platform_info->frame_buffer_base).raw()
        : 0;
    bootinfo_virt->fb_size = platform_info->frame_buffer_size;
    bootinfo_virt->fb_width = platform_info->frame_buffer_horizontal;
    bootinfo_virt->fb_height = platform_info->frame_buffer_vertical;

    // Transfer all remaining physical memory to Init as Ram capabilities (Slots 200..)
    std::uint32_t ram_count = transfer_remaining_ram_caps(init_root_cnode, boot_ram, fm, ram_all);
    if (bootinfo_virt) {
        bootinfo_virt->ram_cap_start = CAP_RESERVED_SYSTEM_START;
        bootinfo_virt->ram_cap_count = ram_count;

        *init_root_cnode->getSlot(CAP_BOOTINFO) = CapSlot::create<FrameData>(boot_frame_cdt_root_ptr(), CapRights::ALL, bootinfo_phys.raw(), 1u, 0u);
        dprint("[Kernel] BootInfo capability created.\n\r");
    }

    // Setup InitRD Read-Only Multi-page Frame capability (Slot 244)
    if (initrd_file && initrd_file->base_address) {
        PhysAddr initrd_raw_phys = virt_to_phys_direct(VirtAddr::from_raw(initrd_file->base_address));
        PhysAddr initrd_aligned_phys = initrd_raw_phys.align_down();
        std::size_t initrd_pages = (initrd_file->size + initrd_offset + 4095) / 4096;
        if (initrd_pages == 0) initrd_pages = 1;
        CapRights ro_rights = CapRights::for_frame(
            SlotRights::ALL,
            CommRights::ALL,
            ObjectRights::Memory::READ | ObjectRights::Memory::CACHED | ObjectRights::Memory::SUB_FRAME);
        *init_root_cnode->getSlot(CAP_INITRD) = CapSlot::create<FrameData>(
            boot_frame_cdt_root_ptr(), ro_rights, initrd_aligned_phys.raw(), static_cast<std::uint32_t>(initrd_pages), 0u);
        dprint("[Kernel] InitRD Frame capability created (Slot 244).\n\r");
    }

    // Setup FrameBuffer Multi-page Device Frame capability (Slot 246)
    std::uintptr_t fb_phys = platform_info->frame_buffer_base
        ? virt_to_phys_direct(platform_info->frame_buffer_base).raw()
        : 0;
    std::uint64_t fb_size = platform_info->frame_buffer_size;
    if (fb_phys != 0 && fb_size != 0) {
        std::size_t fb_pages = (fb_size + 4095) / 4096;
        *init_root_cnode->getSlot(CAP_FRAMEBUFFER) = CapSlot::create<FrameData>(
            boot_frame_cdt_root_ptr(), CapRights::ALL, fb_phys, static_cast<std::uint32_t>(fb_pages), FRAME_FLAG_IS_DEVICE);
        dprint("[Kernel] FrameBuffer Device Frame capability created (Slot 246).\n\r");
    }
}

void setup_hardware_device_caps(CNode* init_root_cnode, RamObject& boot_ram) {
    // DeviceControl root capability (Slot 241)
    *init_root_cnode->getSlot(CAP_DEVICE_CONTROL) = CapSlot::create<DeviceControlData>(
        DeviceManager::instance().device_cdt_root_ptr(), CapRights::ALL);
    dprint("[Kernel] DeviceControl root capability created (Slot 241).\n\r");

    // Root IOPort capabilities (Slots 247 & 242), excluding PCI config ports 0xCF8..0xCFF
    constexpr CapRights ioport_rights = CapRights::for_ioport(
        SlotRights::DUPLICATE | SlotRights::REVOKE,
        CommRights::ALL,
        ObjectRights::IOPort::PORT_IN | ObjectRights::IOPort::PORT_OUT);
    *init_root_cnode->getSlot(CAP_ROOT_IOPORT) = CapSlot::create<IOPortData>(ioport_cdt_root_ptr(), ioport_rights, 0x0000u, 0x0CF8u);
    *init_root_cnode->getSlot(CAP_ROOT_IOPORT_HIGH) = CapSlot::create<IOPortData>(ioport_cdt_root_ptr(), ioport_rights, 0x0D00u, 0xF300u);
    dprint("[Kernel] Root IOPort capabilities created (Slots 247 & 242, excluding 0xCF8..0xCFF).\n\r");

    // Root IRQ sub-CNode capability (Slot 249: temporary compatibility alias for CPU 0 IRQs)
    RefPtr<CNode> irq_cnode = boot_ram.retype_cnode(8);
    if (!irq_cnode) {
        kernel_panic("Kernel: failed to allocate root IRQ CNode");
    }
    CNode* irq_cnode_ptr = irq_cnode.get();
    for (std::size_t v = oz::irq::USER_IRQ_VECTOR_MIN; v <= oz::irq::USER_IRQ_VECTOR_MAX; ++v) {
        IRQHandler* h = oz::irq::getPerCpuHandler(0, static_cast<std::uint8_t>(v));
        if (!h) {
            kernel_panic("Kernel: missing per-CPU IRQHandler for BSP");
        }
        *irq_cnode_ptr->getSlot(v) = CapSlot::create<IRQHandlerData>(
            cpu_irq_cdt_root_ptr(), CapRights::ALL, static_cast<std::uint64_t>(v), h);
    }
    CdtRoot* irq_cn_root = irq_cnode->cdt_root_ptr();
    *init_root_cnode->getSlot(CAP_IRQ_CNODE) = CapSlot::create<CNodeData>(irq_cn_root, CapRights::ALL, std::move(irq_cnode));
    dprint("[Kernel] Root IRQ sub-CNode capability created (Slot 249, CPU 0 alias).\n\r");
}

void setup_execution_control_caps(Thread* init_thread,
                                  CNode* init_root_cnode,
                                  RamObject& boot_ram,
                                  Scheduler& scheduler) {
    // Self CNode capability (Slot 245)
    auto self_cnode_cap = init_thread->root_cslot.slot().derive();
    if (!self_cnode_cap) {
        kernel_panic("Kernel: failed to copy CAP_SELF_CNODE");
    }
    *init_root_cnode->getSlot(CAP_SELF_CNODE) = std::move(*self_cnode_cap);
    dprint("[Kernel] Self CNode capability created (Slot 245).\n\r");

    // CpuControl root capability (Slot 237)
    *init_root_cnode->getSlot(CAP_CPU_CONTROL) = CapSlot::create<CpuControlData>(
        cpu_irq_cdt_root_ptr(),
        CapRights::for_cpu_control(SlotRights::ALL, CommRights::ALL, ObjectRights::CpuControl::ALL));
    dprint("[Kernel] CpuControl root capability created (Slot 237).\n\r");

    // Root SchedNode capability (Slot 248) bound to BSP CPU 0 via unified BaseDomain model
    RefPtr<SchedNode> root_sched = boot_ram.retype_sched_node();
    if (!root_sched) {
        kernel_panic("Kernel: failed to allocate root sched_node");
    }
    SchedNode* root_sched_ptr = root_sched.get();
    root_sched_ptr->is_infinite = true;
    root_sched_ptr->set_remaining_time(~0ULL);
    root_sched_ptr->set_bound_base_cpu(0);
    init_thread->own_sched = root_sched_ptr;

    CpuLocal& bsp = get_cpu_local();
    scheduler.baseDomain() = SchedDomain{};
    scheduler.baseDomain().root_sched = bsp.virtual_base_sched;
    scheduler.baseDomain().owner_cpu_id = bsp.cpu_id;
    scheduler.currentDomain() = &scheduler.baseDomain();
    scheduler.baseDomain().push_leaf(nullptr, bsp.virtual_base_sched);
    scheduler.baseDomain().push_leaf(bsp.virtual_base_sched, root_sched_ptr);

    *init_root_cnode->getSlot(CAP_ROOT_SCHED_NODE) = CapSlot::create<SchedNodeData>(
        root_sched_ptr->cdt_root_ptr(), CapRights::ALL, std::move(root_sched));
    auto root_sched_ref = CapSlotRefOf<SchedNodeData>::try_from(init_root_cnode->getSlot(CAP_ROOT_SCHED_NODE));
    if (!root_sched_ref) {
        kernel_panic("Kernel: failed to bind root sched_node");
    }
    bsp.base_sched_cslot = SchedNodeData::create_bound_cpu_base_sched(*root_sched_ref, 0, &bsp);
    bsp.bound_base_sched = root_sched_ptr;
    init_thread->own_sched_cslot = SchedNodeData::create_bound_own_sched(*root_sched_ref, init_thread);
    auto self_tcb_ref = CapSlotRefOf<TcbData>::try_from(init_root_cnode->getSlot(CAP_SELF_TCB));
    if (!self_tcb_ref) {
        kernel_panic("Kernel: failed to bind root sched_node tcb_cslot");
    }
    root_sched_ptr->tcb_cslot = TcbData::create_bound_sched_tcb(*self_tcb_ref, root_sched_ptr);
    dprint("[Kernel] Root SchedNode capability created (Slot 248).\n\r");
}

} // namespace

const oz_boot::BootModuleInfo* find_boot_module(const oz_boot::PlatformInfo* platform_info,
                                                const char* name) {
    if (!platform_info || !name) return nullptr;
    std::uint64_t count = platform_info->num_modules;
    if (count > 16) count = 16;
    for (std::uint64_t i = 0; i < count; ++i) {
        bool match = true;
        int j = 0;
        for (; j < 32 && name[j] != '\0'; ++j) {
            if (platform_info->modules[i].name[j] != name[j]) {
                match = false;
                break;
            }
        }
        if (match && j < 32 && name[j] == '\0' && platform_info->modules[i].name[j] == '\0') {
            return &platform_info->modules[i];
        }
    }
    return nullptr;
}

Thread* load_process_from_elf_buffer(RamObject& boot_ram,
                                     const std::uint8_t* file_buf,
                                     std::size_t file_size) {
    elf::Elf64_Ehdr ehdr{};
    if (!validate_elf_header(file_buf, file_size, ehdr)) {
        return nullptr;
    }

    RefPtr<VSpace> vspace = boot_ram.retype_pagetable(4);
    if (!vspace) return nullptr;
    PageTable* pml4 = vspace->hw_table();

    if (!load_elf_segments(pml4, boot_ram, file_buf, file_size, ehdr)) {
        return nullptr;
    }
    if (!map_initial_user_stack(pml4, boot_ram)) {
        return nullptr;
    }
    return create_initial_user_thread(boot_ram, std::move(vspace), ehdr.e_entry);
}

Thread* load_root_server_from_initrd(RamObject& boot_ram,
                                     const oz_boot::BootModuleInfo* initrd_file) {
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
            return load_process_from_elf_buffer(boot_ram, file_data, static_cast<std::size_t>(file_size));
        }

        offset += 512 + aligned_size;
    }

    return nullptr;
}

void setup_root_server_caps(Thread* init_thread,
                            RamObject& boot_ram,
                            const oz_boot::BootModuleInfo* initrd_file,
                            x86_64::FrameManager& fm,
                            Scheduler& scheduler,
                            const oz_boot::PlatformInfo* platform_info) {
    const auto* root_cap = init_thread->root_cslot.get();
    if (!root_cap || !root_cap->cnode) return;
    CNode* init_root_cnode = root_cap->cnode.get();

    setup_boot_memory_caps(init_root_cnode, boot_ram, initrd_file, fm, platform_info);
    setup_hardware_device_caps(init_root_cnode, boot_ram);
    setup_execution_control_caps(init_thread, init_root_cnode, boot_ram, scheduler);
}

} // namespace oz
