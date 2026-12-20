#include "syscall.hpp"
#include "loader.hpp"
#include "../common/test_harness.hpp"
#include "../../src/common/ipc/Protocol.hpp"
#include "../../src/common/ipc/StartupInfo.hpp"
#include <oz/BootInfo.hpp>

namespace oz::ptest {

static constexpr std::uint64_t BOOTINFO_VADDR = 0x600000000000ULL;
static constexpr std::uint64_t INITRD_VADDR   = 0x500000000000ULL;

} // namespace oz::ptest

extern "C" void _start() {
    oz::sys_debug_print("\n\r========================================================\n\r");
    oz::sys_debug_print(" [OZ_OS] Process & Memory Manager Test Runner (ptest)\n\r");
    oz::sys_debug_print("========================================================\n\r");

    if (oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, oz::CAP_BOOTINFO, oz::ptest::BOOTINFO_VADDR, 0x00, 4096) != 0) {
        oz::test::report("PTEST", "Map BootInfo", false);
        oz::test::exit_qemu();
    }
    const volatile auto* boot_info = reinterpret_cast<const volatile oz::BootInfo*>(oz::ptest::BOOTINFO_VADDR);
    std::uint64_t initrd_size = boot_info->initrd_size;

    if (initrd_size > 0) {
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, oz::CAP_INITRD, oz::ptest::INITRD_VADDR, 0x00, initrd_size);
    }
    const std::uint8_t* initrd_ptr = reinterpret_cast<const std::uint8_t*>(oz::ptest::INITRD_VADDR + boot_info->initrd_offset);

    std::uint32_t init_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    auto init_coroutine = [&](std::uint32_t tcb_cap) {
        if (tcb_cap == oz::INVALID_CAP_ID) return;
        oz::sys_tcb_bind_sched_node(tcb_cap, init_sched);
        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, init_sched, 1000000);
    };

    // Dummy console endpoints
    std::uint32_t cons_send = 0, cons_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &cons_send, &cons_recv);

    // =========================================================================
    // 1. MemMan (Memory Manager) Tests
    // =========================================================================
    oz::sys_debug_print("\n\r--- 1. MemMan Service Tests ---\n\r");

    oz::loader::TarFile mem_file = oz::loader::tar_find_file(initrd_ptr, initrd_size, "memman");
    TEST_REPORT("PTEST", "Find memman binary in initrd", mem_file.data != nullptr);
    if (!mem_file.data) {
        oz::test::print_summary("PTEST");
        oz::test::exit_qemu();
    }

    auto mem_proc = oz::loader::spawn_process(oz::CAP_RAM, oz::CAP_SELF_VSPACE, mem_file.data, mem_file.size);
    TEST_REPORT("PTEST", "Spawn memman daemon process", mem_proc.success);

    std::uint32_t mem_req_send = 0, mem_req_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &mem_req_send, &mem_req_recv);

    std::uint32_t mem_reply_send = 0, mem_reply_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &mem_reply_send, &mem_reply_recv);

    oz::sys_cspace_cap_insert(mem_proc.cspace_cap, 1, cons_send, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
    oz::sys_cspace_cap_insert(mem_proc.cspace_cap, 2, mem_req_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT_REPLY, oz::ObjectRights::RecvEndpoint::RECV).raw());
    oz::sys_cspace_cap_insert(mem_proc.cspace_cap, 3, mem_reply_send, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
    std::uint32_t mem_ut = oz::sys_ram_slice(oz::CAP_RAM, (16 * 1024 * 1024) / 4096);
    oz::sys_cspace_cap_insert(mem_proc.cspace_cap, oz::CAP_RAM, mem_ut, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
    oz::sys_cap_delete(mem_ut);

    init_coroutine(mem_proc.tcb_cap);

    // Test 1.1: MemCmd::GET_INFO
    oz::IPCMessage info_req{};
    info_req.data[0] = static_cast<std::uint64_t>(oz::ipc::MemCmd::GET_INFO);
    oz::IPCMessage info_resp{};
    bool info_ok = oz::sys_call(mem_req_send, &info_req, &info_resp) && (info_resp.data[0] == 0);
    TEST_REPORT("PTEST", "MemMan GET_INFO IPC query", info_ok);

    // Test 1.2: MemCmd::ALLOC_UNTYPED (using type-safe marshalling)
    oz::IPCMessage alloc_req = oz::ipc::MemAllocReq{2uz * 1024 * 1024}.encode(); // 2MB
    oz::IPCMessage alloc_resp_msg{};
    bool alloc_ok = oz::sys_call_recv_cap(mem_req_send, &alloc_req, &alloc_resp_msg);
    auto alloc_resp = oz::ipc::MemAllocResp::decode(alloc_resp_msg);
    alloc_ok = alloc_ok && (alloc_resp.status == 0) && (alloc_resp.untyped_cap != 0);
    TEST_REPORT("PTEST", "MemMan ALLOC_UNTYPED cap transfer", alloc_ok && alloc_resp.untyped_cap != oz::INVALID_CAP_ID);

    std::uint32_t child_untyped = alloc_resp.untyped_cap;

    // Test 1.3: MemCmd::REVOKE_UNTYPED (using type-safe marshalling)
    if (alloc_ok) {
        oz::IPCMessage rev_req = oz::ipc::MemRevokeReq{child_untyped}.encode();
        oz::IPCMessage rev_resp_msg{};
        bool rev_ok = oz::sys_call(mem_req_send, &rev_req, &rev_resp_msg) && (rev_resp_msg.data[0] == 0);
        TEST_REPORT("PTEST", "MemMan REVOKE_UNTYPED cap reclaim", rev_ok);
    }

    // =========================================================================
    // 2. ProcMan (Process Manager) Tests
    // =========================================================================
    oz::sys_debug_print("\n\r--- 2. ProcMan Service Tests ---\n\r");

    oz::loader::TarFile proc_file = oz::loader::tar_find_file(initrd_ptr, initrd_size, "procman");
    TEST_REPORT("PTEST", "Find procman binary in initrd", proc_file.data != nullptr);
    if (proc_file.data) {
        auto procman_proc = oz::loader::spawn_process(oz::CAP_RAM, oz::CAP_SELF_VSPACE, proc_file.data, proc_file.size);
        TEST_REPORT("PTEST", "Spawn procman daemon process", procman_proc.success);

        if (procman_proc.success) {
            std::uint32_t proc_req_send = 0, proc_req_recv = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &proc_req_send, &proc_req_recv);

            std::uint32_t proc_reply_send = 0, proc_reply_recv = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &proc_reply_send, &proc_reply_recv);

            std::uint32_t proc_mem_send = 0, proc_mem_recv = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &proc_mem_send, &proc_mem_recv);

            std::uint32_t dummy_vfs_send = 0, dummy_vfs_recv = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &dummy_vfs_send, &dummy_vfs_recv);

            std::uint32_t dummy_shared_buf = oz::sys_frame_alloc(oz::CAP_RAM, 16);

            // ProcMan CSpace layout:
            // 1: Console, 2: ProcReq Recv, 3: ProcReply Send, 4: MemSend, 5: MemRecv, 6: VFSSend, 7: VFSRecv, 8: VFS SharedBuf
            oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 1, cons_send, oz::CapRights::for_endpoint(oz::SlotRights::DUPLICATE, oz::CommRights::GRANT).raw());
            oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 2, proc_req_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT_REPLY, oz::ObjectRights::RecvEndpoint::RECV).raw());
            oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 3, proc_reply_send, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
            oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 4, mem_req_send, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT).raw());
            oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 5, mem_reply_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::RecvEndpoint::RECV).raw());
            oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 6, dummy_vfs_send, oz::CapRights::for_endpoint(oz::SlotRights::DUPLICATE, oz::CommRights::GRANT).raw());
            oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 7, dummy_vfs_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::RecvEndpoint::RECV).raw());
            oz::sys_cspace_cap_insert(procman_proc.cspace_cap, 8, dummy_shared_buf, static_cast<std::uint32_t>(oz::CapRights::ALL));

            init_coroutine(procman_proc.tcb_cap);

            // Test 2.1: ProcCmd::CREATE_PIPE (using type-safe marshalling)
            oz::IPCMessage pipe_req{};
            pipe_req.data[0] = static_cast<std::uint64_t>(oz::ipc::ProcCmd::CREATE_PIPE);
            oz::IPCMessage pipe_resp_msg{};
            bool pipe_ok = oz::sys_call_recv_cap(proc_req_send, &pipe_req, &pipe_resp_msg);
            auto pipe_resp = oz::ipc::ProcCreatePipeResp::decode(pipe_resp_msg);
            pipe_ok = pipe_ok && (pipe_resp.status == 0) && (pipe_resp.read_cap != oz::INVALID_CAP_ID);
            TEST_REPORT("PTEST", "ProcMan CREATE_PIPE IPC", pipe_ok && pipe_resp.read_cap != oz::INVALID_CAP_ID);

            if (pipe_ok && pipe_resp.read_cap != oz::INVALID_CAP_ID) {
                oz::sys_cap_delete(pipe_resp.read_cap);
            }
        }
    }

    oz::test::print_summary("PTEST");
    oz::test::exit_qemu();
}
