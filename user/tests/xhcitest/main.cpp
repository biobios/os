#include "syscall.hpp"
#include "handle/cpu_handle.hpp"
#include "loader.hpp"
#include "../common/test_harness.hpp"
#include "../../src/common/ipc/Protocol.hpp"
#include <oz/BootInfo.hpp>

namespace oz::xhcitest {

static constexpr std::uint64_t BOOTINFO_VADDR = 0x600000000000ULL;
static constexpr std::uint64_t INITRD_VADDR   = 0x500000000000ULL;

} // namespace oz::xhcitest

extern "C" void _start() {
    oz::sys_debug_print("\n\r========================================================\n\r");
    oz::sys_debug_print(" [OZ_OS] xHCI & USB Keyboard Test Runner (xhcitest)\n\r");
    oz::sys_debug_print("========================================================\n\r");

    if (oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, oz::CAP_BOOTINFO, oz::xhcitest::BOOTINFO_VADDR, 0x00, 4096) != 0) {
        oz::test::report("XHCITEST", "Map BootInfo", false);
        oz::test::exit_qemu();
    }
    const volatile auto* boot_info = reinterpret_cast<const volatile oz::BootInfo*>(oz::xhcitest::BOOTINFO_VADDR);
    std::uint64_t initrd_size = boot_info->initrd_size;

    if (initrd_size > 0) {
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, oz::CAP_INITRD, oz::xhcitest::INITRD_VADDR, 0x00, initrd_size);
    }
    const std::uint8_t* initrd_ptr = reinterpret_cast<const std::uint8_t*>(oz::xhcitest::INITRD_VADDR + boot_info->initrd_offset);

    // Locate xHCI (0C:03:30) via DeviceControl capability
    std::uint32_t xhci_grp = oz::INVALID_CAP_ID;
    std::uint32_t xhci_dev = oz::INVALID_CAP_ID;
    std::uint32_t xhci_mmio = oz::INVALID_CAP_ID;
    std::uint64_t xhci_mmio_size = 0;
    {
        std::uint32_t gcnt = 0;
        oz::sys_device_control_get_group_count(oz::CAP_DEVICE_CONTROL, &gcnt);
        for (std::uint32_t g = 0; g < gcnt && xhci_mmio == oz::INVALID_CAP_ID; ++g) {
            std::uint32_t dcnt = 0;
            if (oz::sys_device_control_get_group_device_count(oz::CAP_DEVICE_CONTROL, g, &dcnt) != 0) continue;
            for (std::uint32_t i = 0; i < dcnt; ++i) {
                std::uint32_t sbdf = 0, vid_did = 0, cls = 0;
                if (oz::sys_device_control_get_group_device_info(oz::CAP_DEVICE_CONTROL, g, i, &sbdf, &vid_did, &cls) == 0 &&
                    cls == 0x0C0330U) {
                    xhci_grp = oz::g_slot_allocator.allocate_one();
                    xhci_dev = oz::g_slot_allocator.allocate_one();
                    xhci_mmio = oz::g_slot_allocator.allocate_one();
                    if (oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, g, oz::CAP_SELF_CSPACE, xhci_grp) == 0 &&
                        oz::sys_iommu_group_create_device(xhci_grp, sbdf, oz::CAP_SELF_CSPACE, xhci_dev) == 0 &&
                        oz::sys_device_derive_bar_frame(xhci_dev, 0, oz::CAP_SELF_CSPACE, xhci_mmio) == 0) {
                        xhci_mmio_size = oz::sys_frame_size(xhci_mmio);
                    } else {
                        xhci_mmio = oz::INVALID_CAP_ID;
                    }
                    break;
                }
            }
        }
    }

    TEST_REPORT("XHCITEST", "xHCI Device & BAR0 derived (MSI-X excluded)", xhci_mmio != oz::INVALID_CAP_ID && xhci_mmio_size == 3uz * 4096);

    oz::loader::TarFile xhci_file = oz::loader::tar_find_file(initrd_ptr, initrd_size, "xhci");
    TEST_REPORT("XHCITEST", "Find xhci binary in initrd", xhci_file.data != nullptr);

    if (xhci_file.data && xhci_mmio != oz::INVALID_CAP_ID) {
        auto xhci_proc = oz::loader::spawn_process(oz::CAP_RAM, oz::CAP_SELF_VSPACE, xhci_file.data, xhci_file.size, 0x550000000000ULL, nullptr, false);
        TEST_REPORT("XHCITEST", "Spawn xhci process", xhci_proc.success);

        if (xhci_proc.success) {
            std::uint32_t key_send = 0, key_recv = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &key_send, &key_recv);

            auto bsp_core = oz::CpuControlHandle::root().create_core(0);
            std::uint32_t irq_handler = oz::INVALID_CAP_ID;
            if (bsp_core.is_ok()) {
                auto irq_res = bsp_core.value().create_irq_handler(0x40);
                if (irq_res.is_ok()) {
                    irq_handler = oz::CapHandle::own(irq_res.value().release()).root_slot();
                }
            }
            std::uint32_t kbd_ring_frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            std::uint32_t notif_wm_kbd = oz::sys_notification_create(oz::CAP_RAM);

            oz::sys_cspace_cap_insert(xhci_proc.cspace_cap, 1, key_send, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
            oz::sys_cspace_cap_insert(xhci_proc.cspace_cap, 3, irq_handler, static_cast<std::uint32_t>(oz::CapRights::ALL));
            oz::sys_cap_delete(irq_handler);
            oz::sys_cspace_cap_insert(xhci_proc.cspace_cap, 4, kbd_ring_frame, static_cast<std::uint32_t>(oz::CapRights::ALL));
            oz::sys_notification_create_sender_in(
                notif_wm_kbd, xhci_proc.cspace_cap, 5,
                oz::CapRights::for_send_notification(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
            std::uint32_t xhci_ram = oz::sys_ram_slice(oz::CAP_RAM, 1024);
            oz::sys_cspace_cap_insert(xhci_proc.cspace_cap, oz::CAP_RAM, xhci_ram, static_cast<std::uint32_t>(oz::CapRights::ALL));
            oz::sys_cap_delete(xhci_ram);
            oz::sys_cspace_cap_insert(xhci_proc.cspace_cap, 241, xhci_mmio, static_cast<std::uint32_t>(oz::CapRights::ALL));
            oz::sys_cap_delete(xhci_mmio);
            oz::sys_cspace_cap_insert(xhci_proc.cspace_cap, 246, xhci_grp, static_cast<std::uint32_t>(oz::CapRights::ALL));
            oz::sys_cap_delete(xhci_grp);
            oz::sys_cspace_cap_insert(xhci_proc.cspace_cap, 247, xhci_dev, static_cast<std::uint32_t>(oz::CapRights::ALL));
            oz::sys_cap_delete(xhci_dev);

            // Bind sched and dispatch xhci driver
            std::uint32_t xhci_sched = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(xhci_proc.tcb_cap, xhci_sched);
            auto self_sched_rights = oz::CapRights::for_sched_node(
                oz::SlotRights::DUPLICATE, oz::CommRights::GRANT,
                oz::ObjectRights::SchedNode::USE | oz::ObjectRights::SchedNode::READ_STATE).raw();
            oz::sys_cspace_cap_insert(xhci_proc.cspace_cap, oz::CAP_ROOT_SCHED_NODE, xhci_sched, self_sched_rights);

            std::int64_t sw_res = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, xhci_sched, 100000);
            oz::SchedNodeStateInfo st{};
            int st_res = oz::sys_sched_node_get_state(xhci_sched, &st);
            TEST_REPORT("XHCITEST", "xHCI driver initialization executed cleanly",
                        sw_res == 0 && st_res == 0 && st.remaining_us > 0);
        }
    }

    oz::test::print_summary("XHCITEST");
    oz::test::exit_qemu();
}
