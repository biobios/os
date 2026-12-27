#include "core/Kernel.hpp"

#include <cstddef>
#include <cstdint>

#include "arch/x86_64/SmpBootstrap.hpp"
#include "boot/KernelWXRemap.hpp"
#include "boot/RootServerLoader.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/device/IoApic.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/KernelUtils.hpp"
#include "core/mem/RamObject.hpp"
#include "core/sched/Thread.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "memory/paging.hpp"
#include "tests/KernelTests.hpp"
#include "utils/utils.hpp"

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

void Kernel::run() {
    initSyscallAndStubs();
    PhysFrame ap_trampoline_phys = fm.allocateLowPageBelow1MiB();
    remap_kernel_wx(fm);
    oz::x86_64::enableCpuProtections();
    oz::x86_64::initAPICTimer();
    boot_application_processors(platform_info_->RSDP, fm, ap_trampoline_phys);
    oz::irq::initPerCpuHandlers(detected_cpu_count(), fm);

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
    IoApicManager::instance().init(platform_info_->RSDP);

    const oz_boot::BootModuleInfo* initrd_file = find_boot_module(platform_info_, "initrd.tar");
    Thread* init_thread = load_root_server_from_initrd(boot_ram, initrd_file);

    if (init_thread) {
        setup_root_server_caps(init_thread, boot_ram, initrd_file, fm, scheduler, platform_info_);
        run_kernel_self_tests(boot_ram);
        dprint("[Kernel] Init process loaded successfully (Root Scheduler).\n\r");
    } else {
        kernel_panic("Failed to load init process");
    }

    // Initial dispatch to Root Scheduler (Init) via single-exit iretq path
    dispatch_to_user(init_thread);
}

}  // namespace oz
