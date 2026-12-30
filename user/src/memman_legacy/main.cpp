#include "syscall.hpp"
#include "../common/ipc/Protocol.hpp"
#include "../common/ipc/StartupInfo.hpp"

// Memory Manager requires UntypedMemory to serve system allocations
OZ_MANIFEST((oz::ProcessManifest{
    .magic = oz::ProcessManifest::MAGIC,
    .version = 1,
    .provides = 0,
    .required = static_cast<std::uint32_t>(oz::ServiceId::CONSOLE),
    .device_needed = oz::DeviceRequirement::NONE,
    .needs_untyped = true,
    .default_data_dir = {}
}));

[[maybe_unused]] static constexpr std::uint32_t CAP_CONSOLE_WRITE = 1;
static constexpr std::uint32_t CAP_MEMMAN_RECV   = 2;
[[maybe_unused]] static constexpr std::uint32_t CAP_MEMMAN_REPLY  = 3;

extern "C" void _start() {
    oz::sys_write("[MemMan] Memory Manager server started (Ring 3)!\n\r");
    oz::sys_write("[MemMan] Dedicated UntypedMemory manager active.\n\r");

    bool has_reply = false;
    oz::IPCMessage resp{};
    oz::IPCMessage req{};

    std::uint32_t recv_slot = oz::g_slot_allocator.allocate_one();

    while (true) {
        int res = oz::sys_reply_and_recv(
            CAP_MEMMAN_RECV,
            has_reply ? &resp : nullptr,
            &req,
            has_reply ? oz::IPC_FLAG_CAP_COPY_DELETE : 0,
            recv_slot);
        if (has_reply && resp.has_cap && resp.transferred_cap != 0 && resp.transferred_cap != oz::INVALID_CAP_ID) {
            oz::sys_cap_delete(resp.transferred_cap);
            oz::g_slot_allocator.free(resp.transferred_cap);
            resp.has_cap = false;
            resp.transferred_cap = 0;
        }
        if (res != 0) {
            has_reply = false;
            continue;
        }

        has_reply = true;

        if (req.has_cap) {
            recv_slot = oz::g_slot_allocator.allocate_one();
        }

        auto cmd = static_cast<oz::ipc::MemCmd>(req.data[0]);
        resp = oz::IPCMessage{};

        if (cmd == oz::ipc::MemCmd::ALLOC_UNTYPED) {
            std::size_t size = static_cast<std::size_t>(req.data[1]);
            if (size == 0) size = 2uz * 1024 * 1024;
            std::uint64_t pages = (size + 4095) / 4096;

            std::uint32_t child_ram = oz::sys_ram_slice(oz::CAP_RAM, pages);

            if (child_ram == oz::INVALID_CAP_ID) {
                for (std::uint32_t pool = 200; pool < 238; ++pool) {
                    child_ram = oz::sys_ram_slice(pool, pages);
                    if (child_ram != oz::INVALID_CAP_ID) break;
                }
            }

            if (child_ram != oz::INVALID_CAP_ID) {
                resp.data[0] = 0; // Success
                resp.has_cap = true;
                resp.transferred_cap = child_ram;
            } else {
                resp.data[0] = 1; // Out of memory / failure
                resp.has_cap = false;
                oz::sys_write("[MemMan] ERROR: Failed to slice child RAM!\n\r");
            }

        } else if (cmd == oz::ipc::MemCmd::REVOKE_UNTYPED) {
            if (req.has_cap && req.transferred_cap != oz::INVALID_CAP_ID) {
                oz::sys_ram_reset(req.transferred_cap);
                oz::sys_cap_delete(req.transferred_cap);
                resp.data[0] = 0; // Success
            } else {
                resp.data[0] = 1; // Error: missing capability
            }
            resp.has_cap = false;

        } else if (cmd == oz::ipc::MemCmd::GET_INFO) {
            std::uint64_t total_bytes = 0, rem_bytes = 0;
            oz::sys_ram_get_info(oz::CAP_RAM, &total_bytes, &rem_bytes);
            resp.data[0] = 0;
            resp.data[1] = total_bytes;
            resp.data[2] = rem_bytes;
            resp.has_cap = false;

        } else {
            resp.data[0] = 0xFF; // Unknown command
            resp.has_cap = false;
        }
    }
}
