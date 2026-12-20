#include "syscall.hpp"
#include "loader.hpp"
#include <oz/BootInfo.hpp>
#include "../common/ipc/Protocol.hpp"
#include "../common/ipc/StartupInfo.hpp"

// Cap slot assignments for init:
//   0: CAP_SELF_VSPACE
//   1: write to console / COM1 (sys_write / sys_debug_print)
//   240: CAP_RAM
//   241: CAP_DEVICE_CONTROL
//   242: CAP_ROOT_IOPORT_HIGH
//   243: CAP_BOOTINFO
//   244: CAP_INITRD
//   245: CAP_SELF_CSPACE
//   246: CAP_FRAMEBUFFER
//   247: CAP_ROOT_IOPORT
//   248: CAP_ROOT_SCHED_NODE
//   249: CAP_IRQ_CNODE

static constexpr std::uint64_t BOOTINFO_VADDR = 0x600000000000ULL;
static constexpr std::uint64_t INITRD_VADDR   = 0x500000000000ULL;

extern "C" void _start() {
    oz::sys_debug_print("[Init] OZ OS Bootstrap Root Task started.\n\r");

    // 1. Map BootInfo Frame (slot 243)
    if (oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, oz::CAP_BOOTINFO, BOOTINFO_VADDR, 0x00, 4096) != 0) {
        oz::sys_debug_print("[Init] ERROR: Failed to map BootInfo!\n\r");
        oz::sys_exit(1);
    }
    const volatile auto* boot_info = reinterpret_cast<const volatile oz::BootInfo*>(BOOTINFO_VADDR);
    std::uint64_t initrd_size = boot_info->initrd_size;

    // 2. Map InitRD Frame (slot 244)
    if (initrd_size > 0) {
        if (oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, oz::CAP_INITRD, INITRD_VADDR, 0x00, initrd_size) != 0) {
            oz::sys_debug_print("[Init] ERROR: Failed to map InitRD!\n\r");
            oz::sys_exit(1);
        }
    }
    const std::uint8_t* initrd_ptr = reinterpret_cast<const std::uint8_t*>(INITRD_VADDR + boot_info->initrd_offset);
    oz::sys_debug_print("[Init] BootInfo and InitRD mapped successfully.\n\r");

    // 3. RAM Initial Slicing:
    // Slice 4MB (1024 pages) for Sched (Core 5 sched_node pool and notifications)
    std::uint32_t sched_ram = oz::sys_ram_slice(oz::CAP_RAM, (4 * 1024 * 1024) / 4096);
    if (sched_ram == oz::INVALID_CAP_ID) {
        oz::sys_debug_print("[Init] ERROR: Failed to slice Sched RAM!\n\r");
        oz::sys_exit(1);
    }

    // Slice 2MB (512 pages) for DrivMan (IRQ handlers and device objects)
    std::uint32_t drivman_ram = oz::sys_ram_slice(oz::CAP_RAM, (2 * 1024 * 1024) / 4096);
    if (drivman_ram == oz::INVALID_CAP_ID) {
        oz::sys_debug_print("[Init] ERROR: Failed to slice DrivMan RAM!\n\r");
        oz::sys_exit(1);
    }

    // Slice 2MB (512 pages) for VFS (file system buffers and objects)
    std::uint32_t vfs_ram = oz::sys_ram_slice(oz::CAP_RAM, (2 * 1024 * 1024) / 4096);
    if (vfs_ram == oz::INVALID_CAP_ID) {
        oz::sys_debug_print("[Init] ERROR: Failed to slice VFS RAM!\n\r");
        oz::sys_exit(1);
    }

    // =========================================================================
    // Core 5 Component 1: MemMan (Memory Manager)
    // =========================================================================
    oz::loader::TarFile mem_file = oz::loader::tar_find_file(initrd_ptr, initrd_size, "memman");
    if (!mem_file.data) {
        oz::sys_debug_print("[Init] ERROR: memman not found in initrd!\n\r");
        oz::sys_exit(1);
    }
    auto mem_proc = oz::loader::spawn_process(oz::CAP_RAM, oz::CAP_SELF_VSPACE, mem_file.data, mem_file.size);
    if (!mem_proc.success) {
        oz::sys_debug_print("[Init] ERROR: Failed to spawn memman!\n\r");
        oz::sys_exit(1);
    }

    std::uint32_t memman_req_send = 0, memman_req_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &memman_req_send, &memman_req_recv);
    std::uint32_t memman_reply_send = 0, memman_reply_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &memman_reply_send, &memman_reply_recv);

    oz::sys_cspace_cap_insert(mem_proc.cspace_cap, 2, memman_req_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT_REPLY, oz::ObjectRights::RecvEndpoint::RECV).raw());
    oz::sys_cspace_cap_insert(mem_proc.cspace_cap, 3, memman_reply_send, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
    oz::sys_debug_print("[Init] MemMan pre-configured.\n\r");

    // =========================================================================
    // Core 5 Component 2: VFS (Virtual File System)
    // =========================================================================
    oz::loader::TarFile vfs_file = oz::loader::tar_find_file(initrd_ptr, initrd_size, "vfs");
    if (!vfs_file.data) {
        oz::sys_debug_print("[Init] ERROR: vfs not found in initrd!\n\r");
        oz::sys_exit(1);
    }
    oz::ProcessStartupInfo vfs_startup_info{};
    vfs_startup_info.initrd_size = initrd_size;
    auto vfs_proc = oz::loader::spawn_process(oz::CAP_RAM, oz::CAP_SELF_VSPACE, vfs_file.data, vfs_file.size, &vfs_startup_info);
    if (!vfs_proc.success) {
        oz::sys_debug_print("[Init] ERROR: Failed to spawn vfs!\n\r");
        oz::sys_exit(1);
    }

    std::uint32_t vfs_req_send = 0, vfs_req_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &vfs_req_send, &vfs_req_recv);
    std::uint32_t vfs_procman_reply_send = 0, procman_vfs_reply_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &vfs_procman_reply_send, &procman_vfs_reply_recv);

    // Shared buffers for Shell (Client 0) and ProcMan (Client 1) as multi-page Frame
    std::uint32_t shell_client_pt_cap = oz::sys_alloc_shared_pt(oz::CAP_RAM, 16, 0x01);
    std::uint32_t procman_client_pt_cap = oz::sys_alloc_shared_pt(oz::CAP_RAM, 16, 0x01);

    oz::sys_cspace_cap_insert(vfs_proc.cspace_cap, 4, vfs_req_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT_REPLY, oz::ObjectRights::RecvEndpoint::RECV).raw());
    oz::sys_cspace_cap_insert(vfs_proc.cspace_cap, 6, vfs_procman_reply_send, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
    oz::sys_cspace_cap_insert(vfs_proc.cspace_cap, 231, shell_client_pt_cap, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(vfs_proc.cspace_cap, oz::CAP_RAM, vfs_ram, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
    oz::sys_cap_delete(vfs_ram);
    oz::sys_cspace_cap_insert(vfs_proc.cspace_cap, oz::CAP_INITRD, oz::CAP_INITRD, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(vfs_proc.cspace_cap, 232, procman_client_pt_cap, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_debug_print("[Init] VFS configured.\n\r");

    // =========================================================================
    // Core 5 Component 3: DrivMan (Device Manager Broker)
    // =========================================================================
    oz::loader::TarFile drivman_file = oz::loader::tar_find_file(initrd_ptr, initrd_size, "drivman");
    if (!drivman_file.data) {
        oz::sys_debug_print("[Init] ERROR: drivman not found in initrd!\n\r");
        oz::sys_exit(1);
    }
    auto drivman_proc = oz::loader::spawn_process(oz::CAP_RAM, oz::CAP_SELF_VSPACE, drivman_file.data, drivman_file.size);
    if (!drivman_proc.success) {
        oz::sys_debug_print("[Init] ERROR: Failed to spawn drivman!\n\r");
        oz::sys_exit(1);
    }

    std::uint32_t drivman_send = 0, drivman_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &drivman_send, &drivman_recv);

    oz::sys_cspace_cap_insert(drivman_proc.cspace_cap, 2, drivman_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT_REPLY, oz::ObjectRights::RecvEndpoint::RECV).raw());
    oz::sys_cspace_cap_insert(drivman_proc.cspace_cap, 3, drivman_send, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(drivman_proc.cspace_cap, oz::CAP_RAM, drivman_ram, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
    oz::sys_cap_delete(drivman_ram);
    oz::sys_cspace_cap_insert(drivman_proc.cspace_cap, oz::CAP_DEVICE_CONTROL, oz::CAP_DEVICE_CONTROL, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cap_delete(oz::CAP_DEVICE_CONTROL);
    oz::sys_cspace_cap_insert(drivman_proc.cspace_cap, oz::CAP_BOOTINFO, oz::CAP_BOOTINFO, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(drivman_proc.cspace_cap, oz::CAP_FRAMEBUFFER, oz::CAP_FRAMEBUFFER, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(drivman_proc.cspace_cap, oz::CAP_IRQ_CNODE, oz::CAP_IRQ_CNODE, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_debug_print("[Init] DrivMan configured.\n\r");

    // =========================================================================
    // Core 5 Component 4: Sched (Scheduler IPC & Notification Endpoints)
    // =========================================================================
    std::uint32_t sched_send = 0, sched_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &sched_send, &sched_recv);
    std::uint32_t sched_notif = oz::sys_notification_create(oz::CAP_RAM);
    std::uint32_t sched_notif_send = oz::sys_notification_create_sender(sched_notif);
    static constexpr std::uint64_t BADGE_SCHED_IPC = 1ULL << 63;
    oz::sys_endpoint_bind_notification(sched_recv, sched_notif_send, BADGE_SCHED_IPC);
    oz::sys_cap_delete(sched_notif_send);

    // =========================================================================
    // Core 5 Component 5: ProcMan (Process Manager & DAG Orchestrator)
    // =========================================================================
    oz::loader::TarFile proc_file = oz::loader::tar_find_file(initrd_ptr, initrd_size, "procman");
    if (!proc_file.data) {
        oz::sys_debug_print("[Init] ERROR: procman not found in initrd!\n\r");
        oz::sys_exit(1);
    }

    oz::ProcessStartupInfo procman_startup_info{};
    procman_startup_info.add_cap(6, oz::CapRole::ROOT_DIR, "/", oz::StartupNodeType::DIR);
    procman_startup_info.add_cap(11, oz::CapRole::DRIVMAN, "drivman", oz::StartupNodeType::STREAM);
    procman_startup_info.add_cap(12, oz::CapRole::CUSTOM, "sched", oz::StartupNodeType::STREAM);

    auto procman_proc = oz::loader::spawn_process(
        oz::CAP_RAM, oz::CAP_SELF_VSPACE,
        proc_file.data, proc_file.size, &procman_startup_info
    );
    if (!procman_proc.success) {
        oz::sys_debug_print("[Init] ERROR: Failed to spawn procman!\n\r");
        oz::sys_exit(1);
    }

    std::uint32_t procman_req_send = 0, procman_req_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &procman_req_send, &procman_req_recv);
    std::uint32_t procman_reply_send = 0, procman_reply_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &procman_reply_send, &procman_reply_recv);

    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 2, procman_req_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT_REPLY, oz::ObjectRights::RecvEndpoint::RECV).raw());
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 3, procman_reply_send, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 4, memman_req_send, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 5, memman_reply_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::RecvEndpoint::RECV).raw());
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 6, vfs_req_send, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 7, procman_vfs_reply_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::RecvEndpoint::RECV).raw());
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 8, procman_client_pt_cap, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 11, drivman_send, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 12, sched_send, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 13, shell_client_pt_cap, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(procman_proc.cspace_cap, oz::CAP_IRQ_CNODE, oz::CAP_IRQ_CNODE, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(drivman_proc.cspace_cap, 4, procman_req_send, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(drivman_proc.cspace_cap, 6, vfs_req_send, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_debug_print("[Init] ProcMan configured.\n\r");

    // =========================================================================
    // Core 5 Component 4 (Launch): Sched Process
    // =========================================================================
    oz::loader::TarFile sched_file = oz::loader::tar_find_file(initrd_ptr, initrd_size, "sched");
    if (!sched_file.data) {
        oz::sys_debug_print("[Init] ERROR: sched not found in initrd!\n\r");
        oz::sys_exit(1);
    }

    std::uint32_t drivman_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(drivman_proc.tcb_cap, drivman_sched);
    oz::sys_cspace_cap_insert(
        drivman_proc.cspace_cap, oz::CAP_ROOT_SCHED_NODE, drivman_sched,
        oz::CapRights::for_sched_node(
            oz::SlotRights::DUPLICATE, oz::CommRights::GRANT,
            oz::ObjectRights::SchedNode::USE | oz::ObjectRights::SchedNode::READ_STATE).raw());

    oz::ProcessStartupInfo sched_startup_info{};
    std::uint32_t tcb_mem_slot = sched_startup_info.alloc_and_add_cap(oz::CapRole::CUSTOM, "tcb:memman");
    std::uint32_t tcb_vfs_slot = sched_startup_info.alloc_and_add_cap(oz::CapRole::CUSTOM, "tcb:vfs");
    std::uint32_t sched_dm_slot = sched_startup_info.alloc_and_add_cap(oz::CapRole::CUSTOM, "sched:drivman");
    std::uint32_t tcb_pm_slot  = sched_startup_info.alloc_and_add_cap(oz::CapRole::CUSTOM, "tcb:procman");

    auto sched_proc = oz::loader::spawn_process(
        oz::CAP_RAM, oz::CAP_SELF_VSPACE,
        sched_file.data, sched_file.size, &sched_startup_info
    );
    if (!sched_proc.success) {
        oz::sys_debug_print("[Init] ERROR: Failed to spawn sched!\n\r");
        oz::sys_exit(1);
    }

    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, 2, sched_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT_REPLY, oz::ObjectRights::RecvEndpoint::RECV).raw());
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, 3, sched_notif, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, tcb_mem_slot, mem_proc.tcb_cap, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, tcb_vfs_slot, vfs_proc.tcb_cap, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, sched_dm_slot, drivman_sched, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cap_delete(drivman_sched);
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, tcb_pm_slot, procman_proc.tcb_cap, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, oz::CAP_RAM, sched_ram, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
    oz::sys_cap_delete(sched_ram);
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, oz::CAP_IRQ_CNODE, oz::CAP_IRQ_CNODE, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, oz::CAP_ROOT_SCHED_NODE, oz::CAP_ROOT_SCHED_NODE, static_cast<std::uint32_t>(oz::CapRights::ALL));
    oz::sys_debug_print("[Init] Sched configured with pre-wired Core 5 TCBs.\n\r");

    // Delegate remaining primary RAM (Slot 240) to MemMan
    oz::sys_cspace_cap_insert(mem_proc.cspace_cap, oz::CAP_RAM, oz::CAP_RAM, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
    oz::sys_cap_delete(oz::CAP_RAM);
    // Delegate all remaining physical memory blocks (slots 200..) to MemMan
    for (std::uint32_t i = 0; i < boot_info->ram_cap_count && (200 + i) < 238; ++i) {
        oz::sys_cspace_cap_insert(mem_proc.cspace_cap, 200 + i, 200 + i, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
        oz::sys_cap_delete(200 + i);
    }
    oz::sys_debug_print("[Init] MemMan untyped memory delegated.\n\r");

    // =========================================================================
    // Handover & Early Retirement: Rebind-and-Switch to Sched
    // =========================================================================
    oz::sys_debug_print("[Init] Core 5 bootstrap complete. Delegating Root SchedNode to Sched via Rebind-and-Switch...\n\r");
    oz::sys_tcb_bind_sched_node(sched_proc.tcb_cap, oz::CAP_ROOT_SCHED_NODE);

    // Init sleeps indefinitely as its sched_node was transferred
    oz::sys_park();
}
