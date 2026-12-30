#include "syscall.hpp"
#include "handle/cpu_handle.hpp"
#include "../common/ipc/Protocol.hpp"
#include "../common/ipc/StartupInfo.hpp"
#include <oz/BootInfo.hpp>
#include "../common/utils/utils.hpp"

// DrivMan (Device Manager): Supervisor for hardware capabilities & driver lifecycle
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
static constexpr std::uint32_t CAP_DRIVMAN_RECV  = 2;
static constexpr std::uint32_t CAP_DRIVMAN_SEND  = 3;
static constexpr std::uint32_t CAP_PROCMAN_SEND  = 4;
static constexpr std::uint32_t CAP_VFS_SEND      = 6;
static constexpr std::uint32_t TEMP_XFER_SLOT    = 50;
static std::uint32_t g_bsp_core_slot = oz::INVALID_CAP_ID;

static std::uint32_t acquire_bsp_irq_handler(std::uint8_t vector) {
    if (g_bsp_core_slot == oz::INVALID_CAP_ID) {
        std::uint32_t core_slot = oz::g_slot_allocator.allocate_one();
        if (core_slot == oz::CSpaceSlotAllocator::INVALID_SLOT) {
            return oz::INVALID_CAP_ID;
        }
        if (oz::CpuControlHandle::root().create_core(0, oz::encode_cptr(core_slot, 12)) != 0) {
            oz::g_slot_allocator.free(core_slot);
            return oz::INVALID_CAP_ID;
        }
        g_bsp_core_slot = core_slot;
    }
    std::uint32_t irq_slot = oz::g_slot_allocator.allocate_one();
    if (irq_slot == oz::CSpaceSlotAllocator::INVALID_SLOT) {
        return oz::INVALID_CAP_ID;
    }
    if (oz::CpuCoreHandle::borrow_root_slot(g_bsp_core_slot)
            .create_irq_handler(vector, oz::encode_cptr(irq_slot, 12)) != 0) {
        oz::g_slot_allocator.free(irq_slot);
        return oz::INVALID_CAP_ID;
    }
    return irq_slot;
}

static constexpr std::uint64_t BOOTINFO_VADDR    = 0x600000000000ULL;
static const volatile oz::BootInfo* g_boot_info   = nullptr;

static bool match_name(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return (*a == *b);
}

static void to_hex_str(std::uint64_t val, char* out) {
    const char* digits = "0123456789ABCDEF";
    for (int i = 15; i >= 0; --i) {
        out[i] = digits[val & 0xF];
        val >>= 4;
    }
    out[16] = '\0';
}

static inline std::uint64_t get_tsc() {
    std::uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<std::uint64_t>(hi) << 32) | lo;
}

// ===== Device Supervisor State & Radix-64 Notification Tree =====
enum class DeviceState : std::uint8_t {
    FREE = 0,
    DETECTED,
    STARTING,
    ONLINE,
    FAULTED,
    QUARANTINED,
    FAILED,
    REMOVED
};

struct DeviceEntry {
    const char*   driver_binary{nullptr};
    std::uint64_t reconnect_token{0};
    std::size_t   crash_count{0};
    std::uint64_t last_crash_tsc{0};
    std::uint64_t mmio_phys[6]{};
    std::uint64_t mmio_size[6]{};

    std::uint32_t dev_id{0};
    std::uint32_t pid{0};
    std::uint32_t iommu_group_cap{oz::INVALID_CAP_ID};
    std::uint32_t device_cap{oz::INVALID_CAP_ID};
    std::uint32_t segment_bdf{0};
    std::uint32_t group_id{0};
    std::uint32_t exit_notif_cap{oz::INVALID_CAP_ID};
    std::uint32_t irq_handler_cap{oz::INVALID_CAP_ID};
    std::uint32_t mmio_caps[6]{};

    std::uint16_t vendor_id{0};
    std::uint16_t device_id{0};
    std::uint16_t instance_id{0};

    DeviceState   state{DeviceState::FREE};
    std::uint8_t  bus{0};
    std::uint8_t  dev{0};
    std::uint8_t  func{0};
    std::uint8_t  class_code{0};
    std::uint8_t  subclass{0};
    std::uint8_t  prog_if{0};
    std::uint8_t  num_bars{0};
    std::uint8_t  irq_type{0}; // 0 = none/INTx, 1 = MSI, 2 = MSI-X
    std::uint8_t  irq_line{0};
};

static constexpr std::size_t MAX_DEVICES = 64;
static constexpr std::size_t MAX_TREE_NODES = (MAX_DEVICES + 63) / 64;

static std::uint32_t g_root_notif = oz::INVALID_CAP_ID;
static std::uint32_t g_root_notif_send = oz::INVALID_CAP_ID;
static std::uint32_t g_tree_nodes[MAX_TREE_NODES]{};
static std::uint32_t g_tree_node_sends[MAX_TREE_NODES]{};
static DeviceEntry   g_devices[MAX_DEVICES]{};
static std::size_t   g_num_devices = 0;
static std::uint64_t g_token_seed = 0x9e3779b97f4a7c15ULL;

static DeviceEntry* find_device_by_id(std::uint32_t dev_id) {
    for (std::size_t i = 0; i < g_num_devices; ++i) {
        if (g_devices[i].dev_id == dev_id) return &g_devices[i];
    }
    return nullptr;
}

static const char* match_driver_rule(std::uint8_t c, std::uint8_t sc, std::uint8_t pi,
                                     std::uint16_t vid, std::uint16_t did) {
    constexpr std::size_t NUM_RULES = sizeof(oz::ipc::G_BINDING_RULES) / sizeof(oz::ipc::G_BINDING_RULES[0]);

    // Priority 1: Specific Match
    for (std::size_t i = 0; i < NUM_RULES; ++i) {
        const auto& r = oz::ipc::G_BINDING_RULES[i];
        if (r.vendor_id != 0xFFFF && r.device_id != 0xFFFF) {
            if (r.vendor_id == vid && r.device_id == did) {
                return r.driver_binary;
            }
        }
    }

    // Priority 2: Subsystem / Prog-IF Match
    for (std::size_t i = 0; i < NUM_RULES; ++i) {
        const auto& r = oz::ipc::G_BINDING_RULES[i];
        if (r.class_code == c && r.subclass == sc && r.prog_if == pi) {
            return r.driver_binary;
        }
    }

    // Priority 3: Class Match
    for (std::size_t i = 0; i < NUM_RULES; ++i) {
        const auto& r = oz::ipc::G_BINDING_RULES[i];
        if (r.class_code == c && r.subclass == sc) {
            return r.driver_binary;
        }
    }

    return nullptr;
}

static void scan_pci_bus(const volatile oz::BootInfo* boot_info) {
    oz::sys_write("[DrivMan] Enumerating PCI groups via DeviceControl capability...\n\r");

    std::uint32_t group_count = 0;
    if (oz::sys_device_control_get_group_count(oz::CAP_DEVICE_CONTROL, &group_count) != 0) {
        oz::sys_write("[DrivMan] WARNING: DeviceControl enumeration failed!\n\r");
        group_count = 0;
    }

    for (std::uint32_t gid = 0; gid < group_count; ++gid) {
        std::uint32_t dev_count = 0;
        if (oz::sys_device_control_get_group_device_count(oz::CAP_DEVICE_CONTROL, gid, &dev_count) != 0) {
            continue;
        }
        for (std::uint32_t idx = 0; idx < dev_count; ++idx) {
            std::uint32_t sbdf = 0, vid_did = 0, cls = 0;
            if (oz::sys_device_control_get_group_device_info(oz::CAP_DEVICE_CONTROL, gid, idx,
                                                             &sbdf, &vid_did, &cls) != 0) {
                continue;
            }
            std::uint16_t vendor_id = static_cast<std::uint16_t>(vid_did & 0xFFFFU);
            std::uint16_t device_id = static_cast<std::uint16_t>((vid_did >> 16) & 0xFFFFU);
            std::uint8_t class_code = static_cast<std::uint8_t>((cls >> 16) & 0xFFU);
            std::uint8_t subclass   = static_cast<std::uint8_t>((cls >> 8) & 0xFFU);
            std::uint8_t prog_if    = static_cast<std::uint8_t>(cls & 0xFFU);

            const char* binary = match_driver_rule(class_code, subclass, prog_if, vendor_id, device_id);
            if (!binary || g_num_devices >= MAX_DEVICES) continue;

            std::uint32_t grp_slot = oz::g_slot_allocator.allocate_one();
            std::uint32_t dev_slot = oz::g_slot_allocator.allocate_one();
            if (grp_slot == oz::INVALID_CAP_ID || dev_slot == oz::INVALID_CAP_ID) {
                if (grp_slot != oz::INVALID_CAP_ID) oz::g_slot_allocator.free(grp_slot);
                if (dev_slot != oz::INVALID_CAP_ID) oz::g_slot_allocator.free(dev_slot);
                continue;
            }
            if (oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, gid, oz::CAP_SELF_CSPACE, grp_slot) != 0 ||
                oz::sys_iommu_group_create_device(grp_slot, sbdf, oz::CAP_SELF_CSPACE, dev_slot) != 0) {
                oz::sys_cap_delete(dev_slot);
                oz::sys_cap_delete(grp_slot);
                oz::g_slot_allocator.free(dev_slot);
                oz::g_slot_allocator.free(grp_slot);
                continue;
            }

            std::uint32_t dev_id = static_cast<std::uint32_t>(g_num_devices + 1);
            std::size_t entry_idx = g_num_devices++;
            DeviceEntry& entry = g_devices[entry_idx];
            entry.dev_id = dev_id;
            entry.state = DeviceState::DETECTED;
            entry.bus = static_cast<std::uint8_t>((sbdf >> 8) & 0xFFU);
            entry.dev = static_cast<std::uint8_t>((sbdf >> 3) & 0x1FU);
            entry.func = static_cast<std::uint8_t>(sbdf & 0x7U);
            entry.vendor_id = vendor_id;
            entry.device_id = device_id;
            entry.class_code = class_code;
            entry.subclass = subclass;
            entry.prog_if = prog_if;
            entry.driver_binary = binary;
            entry.iommu_group_cap = grp_slot;
            entry.device_cap = dev_slot;
            entry.segment_bdf = sbdf;
            entry.group_id = gid;

            std::uint16_t inst = 0;
            for (std::size_t k = 0; k < entry_idx; ++k) {
                if (g_devices[k].driver_binary && match_name(g_devices[k].driver_binary, binary)) {
                    inst++;
                }
            }
            entry.instance_id = inst;

            if (match_name(binary, "/ahci")) {
                std::uint32_t bar_slot = oz::g_slot_allocator.allocate_one();
                if (bar_slot != oz::INVALID_CAP_ID &&
                    oz::sys_device_derive_bar_frame(dev_slot, 5, oz::CAP_SELF_CSPACE, bar_slot) == 0) {
                    entry.mmio_caps[0] = bar_slot;
                    entry.mmio_size[0] = oz::sys_frame_size(bar_slot);
                    entry.num_bars = 1;
                } else if (bar_slot != oz::INVALID_CAP_ID) {
                    oz::g_slot_allocator.free(bar_slot);
                }
            } else if (match_name(binary, "/xhci")) {
                std::uint32_t bar_slot = oz::g_slot_allocator.allocate_one();
                if (bar_slot != oz::INVALID_CAP_ID &&
                    oz::sys_device_derive_bar_frame(dev_slot, 0, oz::CAP_SELF_CSPACE, bar_slot) == 0) {
                    entry.mmio_caps[0] = bar_slot;
                    entry.mmio_size[0] = oz::sys_frame_size(bar_slot);
                    entry.num_bars = 1;
                } else if (bar_slot != oz::INVALID_CAP_ID) {
                    oz::g_slot_allocator.free(bar_slot);
                }
            } else if (match_name(binary, "/display")) {
                entry.mmio_caps[0] = oz::CAP_FRAMEBUFFER;
                if (boot_info && boot_info->fb_phys_addr != 0) {
                    entry.mmio_phys[0] = boot_info->fb_phys_addr;
                    entry.mmio_size[0] = boot_info->fb_size;
                    entry.num_bars = 1;
                }
            }

            oz::sys_write("[DrivMan] Detected device: ");
            oz::sys_write(binary);
            oz::sys_write(" (dev_id=");
            char num[16];
            to_hex_str(dev_id, num);
            oz::sys_write(&num[14]);
            oz::sys_write(", inst=");
            to_hex_str(inst, num);
            oz::sys_write(&num[14]);
            oz::sys_write(")\n\r");
        }
    }

    if (boot_info && boot_info->fb_phys_addr != 0) {
        bool has_display = false;
        for (std::size_t i = 0; i < g_num_devices; ++i) {
            if (match_name(g_devices[i].driver_binary, "/display")) {
                has_display = true;
                break;
            }
        }
        if (!has_display && g_num_devices < MAX_DEVICES) {
            std::uint32_t dev_id = static_cast<std::uint32_t>(g_num_devices + 1);
            DeviceEntry& entry = g_devices[g_num_devices++];
            entry.dev_id = dev_id;
            entry.state = DeviceState::DETECTED;
            entry.driver_binary = "/display";
            entry.instance_id = 0;
            entry.num_bars = 1;
            entry.mmio_phys[0] = boot_info->fb_phys_addr;
            entry.mmio_size[0] = boot_info->fb_size;
            entry.mmio_caps[0] = oz::CAP_FRAMEBUFFER;
            oz::sys_write("[DrivMan] Detected FrameBuffer from BootInfo -> /display (dev_id=");
            char num[16];
            to_hex_str(dev_id, num);
            oz::sys_write(&num[14]);
            oz::sys_write(")\n\r");
        }
    }
}

static bool spawn_driver(DeviceEntry& dev) {
    if (CAP_PROCMAN_SEND == 0) return false;

    // Mint badged session cap
    std::uint32_t transfer_cap = oz::sys_cap_mint(CAP_DRIVMAN_SEND, static_cast<std::uint32_t>(oz::CapRights::ALL), dev.dev_id);
    if (transfer_cap == oz::INVALID_CAP_ID) {
        oz::sys_write("[DrivMan] ERROR: Failed to mint badged session cap!\n\r");
        dev.state = DeviceState::FAILED;
        return false;
    }

    oz::IPCMessage req{};
    req.data[0] = static_cast<std::uint64_t>(oz::ipc::ProcCmd::SPAWN_DRIVER);
    char* dst = reinterpret_cast<char*>(&req.data[1]);
    const char* src = dev.driver_binary;
    int k = 0;
    for (; k < 15 && src[k] != '\0'; ++k) dst[k] = src[k];
    dst[k] = '\0';
    req.data[3] = dev.dev_id;
    if (transfer_cap != oz::INVALID_CAP_ID) {
        req.has_cap = true;
        req.transferred_cap = transfer_cap;
    }

    oz::IPCMessage resp{};
    if (oz::sys_call_recv_cap(CAP_PROCMAN_SEND, &req, &resp) && resp.data[0] == 0) {
        dev.pid = static_cast<std::uint32_t>(resp.data[1]);
        dev.exit_notif_cap = resp.has_cap ? resp.transferred_cap : oz::INVALID_CAP_ID;
        dev.state = DeviceState::STARTING;

        if (dev.exit_notif_cap != oz::INVALID_CAP_ID) {
            std::size_t node_idx = dev.dev_id / 64;
            std::size_t slot_idx = dev.dev_id % 64;
            if (node_idx < MAX_TREE_NODES) {
                oz::sys_notification_bind_parent(dev.exit_notif_cap, g_tree_node_sends[node_idx], 1ULL << slot_idx);
            }
        }

        oz::sys_write("[DrivMan] Driver spawned: ");
        oz::sys_write(dev.driver_binary);
        oz::sys_write(" (pid=");
        char pbuf[16];
        to_hex_str(dev.pid, pbuf);
        oz::sys_write(&pbuf[14]);
        oz::sys_write(")\n\r");
        return true;
    } else {
        oz::sys_write("[DrivMan] ERROR: ProcMan failed to spawn driver: ");
        oz::sys_write(dev.driver_binary);
        oz::sys_write("\n\r");
        dev.state = DeviceState::FAILED;
        return false;
    }
}

static void handle_driver_crash(std::uint32_t dev_id) {
    DeviceEntry* dev_ptr = find_device_by_id(dev_id);
    if (!dev_ptr || dev_ptr->state == DeviceState::FREE) return;
    DeviceEntry& dev = *dev_ptr;

    oz::sys_write("[DrivMan] CRASH DETECTED: dev_id=");
    char dbuf[16];
    to_hex_str(dev_id, dbuf);
    oz::sys_write(&dbuf[14]);
    oz::sys_write(" (driver: ");
    oz::sys_write(dev.driver_binary ? dev.driver_binary : "unknown");
    oz::sys_write(")\n\r");

    dev.state = DeviceState::FAULTED;

    // 1. Disable Bus Master + Revoke Device/BAR Caps + Unbind IOAS + Best-effort FLR
    if (dev.device_cap != oz::INVALID_CAP_ID) {
        oz::sys_device_set_bus_master(dev.device_cap, false);
        oz::sys_cap_revoke(dev.device_cap);
        oz::sys_write("[DrivMan] Bus Master disabled & Device/BAR capabilities revoked.\n\r");
    }
    if (dev.iommu_group_cap != oz::INVALID_CAP_ID) {
        oz::sys_iommu_group_unbind_ioas(dev.iommu_group_cap);
        oz::sys_cap_revoke(dev.iommu_group_cap);
    }
    if (dev.device_cap != oz::INVALID_CAP_ID) {
        if (oz::sys_device_reset(dev.device_cap, 0) == 0) {
            for (std::size_t retry = 0; retry < 2000; ++retry) {
                for (int p = 0; p < 10000; ++p) {
                    __asm__ volatile("pause");
                }
                int r1 = oz::sys_device_reset(dev.device_cap, 1);
                if (r1 != oz::SYS_ERR_BUSY) {
                    break;
                }
            }
        }
    }
    if (dev.mmio_caps[0] != 0 && dev.mmio_caps[0] != oz::CAP_FRAMEBUFFER && dev.mmio_caps[0] != oz::INVALID_CAP_ID) {
        oz::sys_cap_delete(dev.mmio_caps[0]);
        oz::g_slot_allocator.free(dev.mmio_caps[0]);
        dev.mmio_caps[0] = 0;
        // Re-derive clean BAR frame on parent device_cap for driver restart
        if (dev.device_cap != oz::INVALID_CAP_ID) {
            std::uint32_t bar_idx = match_name(dev.driver_binary, "/ahci") ? 5U : 0U;
            std::uint32_t new_bar = oz::g_slot_allocator.allocate_one();
            if (new_bar != oz::INVALID_CAP_ID &&
                oz::sys_device_derive_bar_frame(dev.device_cap, bar_idx, oz::CAP_SELF_CSPACE, new_bar) == 0) {
                dev.mmio_caps[0] = new_bar;
                dev.mmio_size[0] = oz::sys_frame_size(new_bar);
            } else if (new_bar != oz::INVALID_CAP_ID) {
                oz::g_slot_allocator.free(new_bar);
            }
        }
    }

    // 3. ProcMan REAP_DRIVER(pid)
    if (CAP_PROCMAN_SEND != 0 && dev.pid != 0) {
        oz::IPCMessage reap_req{};
        reap_req.data[0] = static_cast<std::uint64_t>(oz::ipc::ProcCmd::REAP_DRIVER);
        reap_req.data[1] = dev.pid;
        oz::IPCMessage reap_resp{};
        oz::sys_call(CAP_PROCMAN_SEND, &reap_req, &reap_resp);
        oz::sys_write("[DrivMan] Reaped old process from ProcMan.\n\r");
    }

    // Clean old exit notif cap
    if (dev.exit_notif_cap != oz::INVALID_CAP_ID) {
        oz::sys_notification_unbind_parent(dev.exit_notif_cap);
        oz::sys_cap_delete(dev.exit_notif_cap);
        dev.exit_notif_cap = oz::INVALID_CAP_ID;
    }

    // Clean old irq handler cap
    if (dev.irq_handler_cap != oz::INVALID_CAP_ID) {
        oz::sys_cap_revoke(dev.irq_handler_cap);
        oz::sys_cap_delete(dev.irq_handler_cap);
        dev.irq_handler_cap = oz::INVALID_CAP_ID;
    }

    // 4. Circuit Breaker / Crash limit
    std::uint64_t now_tsc = get_tsc();
    dev.crash_count++;
    dev.last_crash_tsc = now_tsc;
    if (dev.crash_count >= 3) {
        dev.state = DeviceState::QUARANTINED;
        oz::sys_write("[DrivMan] Circuit Breaker: Driver crashed >= 3 times, QUARANTINED!\n\r");
        return;
    }

    // 5. Generate reconnect token
    g_token_seed = g_token_seed * 6364136223846793005ULL + 1442695040888963407ULL;
    dev.reconnect_token = g_token_seed ? g_token_seed : 1;

    // 6. Notify VFS of suspension if VFS channel is available
    if (CAP_VFS_SEND != 0) {
        oz::IPCMessage susp_msg{};
        susp_msg.data[0] = static_cast<std::uint64_t>(oz::ipc::VfsCmd::NOTIFY_DEVICE_SUSPENDED);
        susp_msg.data[1] = dev_id;
        susp_msg.data[2] = 1; // CRASH_RECOVERY
        susp_msg.data[3] = dev.reconnect_token;
        oz::IPCMessage susp_resp{};
        oz::sys_call(CAP_VFS_SEND, &susp_msg, &susp_resp);
    }

    // 7. Restart driver
    oz::sys_write("[DrivMan] Self-Healing: Restarting driver...\n\r");
    spawn_driver(dev);
}

static void process_ipc_message(oz::IPCMessage& req, oz::IPCMessage& resp, const volatile oz::BootInfo* boot_info) {
    auto cmd = static_cast<oz::ipc::DrivCmd>(req.data[0]);
    resp = oz::IPCMessage{};

    oz::sys_write("[DrivMan] Received IPC command: ");
    char num[16];
    to_hex_str(static_cast<std::uint64_t>(cmd), num);
    oz::sys_write(&num[14]);
    oz::sys_write("\n\r");

    if (cmd == oz::ipc::DrivCmd::INIT_DEVICE_SESSION) {
        // Transmitter dev_id is authenticated by IPC badge
        std::uint32_t dev_id = static_cast<std::uint32_t>(req.badge);
        DeviceEntry* dev = find_device_by_id(dev_id);
        if (dev) {
            resp.data[0] = 0; // Success
            resp.data[1] = (dev->num_bars & 0xFF) |
                           ((dev->irq_type & 0xFF) << 8) |
                           ((static_cast<std::uint64_t>(dev->instance_id) & 0xFFFF) << 16);
            resp.data[2] = dev->vendor_id | (static_cast<std::uint64_t>(dev->device_id) << 16);
            resp.data[3] = dev->reconnect_token;
            oz::sys_write("[DrivMan] Initialized device session for dev_id=");
            char num[16];
            to_hex_str(dev_id, num);
            oz::sys_write(&num[14]);
            oz::sys_write("\n\r");
        } else {
            resp.data[0] = 1; // Device not found
        }
    } else if (cmd == oz::ipc::DrivCmd::GET_DEVICE_RESOURCE) {
        std::uint32_t dev_id = static_cast<std::uint32_t>(req.badge);
        DeviceEntry* dev = find_device_by_id(dev_id);
        std::uint64_t res_type = req.data[1]; // 1=MMIO, 2=IRQ, 3=FB
        std::uint64_t res_idx = req.data[2];
        oz::sys_write("[DrivMan] GET_DEVICE_RESOURCE dev_id=");
        char num[16];
        to_hex_str(dev_id, num);
        oz::sys_write(&num[14]);
        oz::sys_write(" type=");
        to_hex_str(res_type, num);
        oz::sys_write(&num[14]);
        oz::sys_write("\n\r");

        if (dev) {
            if (res_type == 1) { // MMIO_BAR
                if (res_idx < 6 && dev->mmio_caps[res_idx] != 0) {
                    if (oz::sys_cap_copy(TEMP_XFER_SLOT, dev->mmio_caps[res_idx], static_cast<std::uint32_t>(oz::CapRights::ALL)) == 0) {
                        resp.data[0] = 0;
                        resp.data[1] = dev->mmio_phys[res_idx];
                        resp.data[2] = dev->mmio_size[res_idx];
                        resp.has_cap = true;
                        resp.transferred_cap = TEMP_XFER_SLOT;
                    } else {
                        resp.data[0] = 2; // Cap copy failed
                    }
                } else {
                    resp.data[0] = 1; // Invalid BAR index
                }
            } else if (res_type == 4) { // IOMMU_GROUP
                if (dev->iommu_group_cap != oz::INVALID_CAP_ID) {
                    oz::CapRights child_r = oz::CapRights::for_iommu_group(
                        oz::SlotRights::DUPLICATE, oz::CommRights::ALL, oz::ObjectRights::IommuGroup::ALL);
                    if (oz::sys_cap_copy(TEMP_XFER_SLOT, dev->iommu_group_cap, child_r.raw()) == 0) {
                        resp.data[0] = 0;
                        resp.has_cap = true;
                        resp.transferred_cap = TEMP_XFER_SLOT;
                    } else {
                        resp.data[0] = 2;
                    }
                } else {
                    resp.data[0] = 1;
                }
            } else if (res_type == 5) { // DEVICE
                if (dev->device_cap != oz::INVALID_CAP_ID) {
                    oz::CapRights child_r = oz::CapRights::for_device(
                        oz::SlotRights::DUPLICATE, oz::CommRights::ALL, oz::ObjectRights::Device::ALL);
                    if (oz::sys_cap_copy(TEMP_XFER_SLOT, dev->device_cap, child_r.raw()) == 0) {
                        resp.data[0] = 0;
                        resp.has_cap = true;
                        resp.transferred_cap = TEMP_XFER_SLOT;
                    } else {
                        resp.data[0] = 2;
                    }
                } else {
                    resp.data[0] = 1;
                }
            } else if (res_type == 3) { // FRAMEBUFFER
                if (oz::sys_cap_copy(TEMP_XFER_SLOT, oz::CAP_FRAMEBUFFER, static_cast<std::uint32_t>(oz::CapRights::ALL)) == 0) {
                    resp.data[0] = 0;
                    resp.data[1] = boot_info ? boot_info->fb_phys_addr : 0;
                    resp.data[2] = boot_info ? boot_info->fb_size : 0;
                    resp.data[3] = boot_info ? ((static_cast<std::uint64_t>(boot_info->fb_width) << 32) | boot_info->fb_height) : 0;
                    resp.has_cap = true;
                    resp.transferred_cap = TEMP_XFER_SLOT;
                } else {
                    resp.data[0] = 1;
                }
            } else if (res_type == 2) { // IRQ_HANDLER
                if (dev->irq_handler_cap != oz::INVALID_CAP_ID) {
                    oz::sys_cap_revoke(dev->irq_handler_cap);
                    oz::sys_cap_delete(dev->irq_handler_cap);
                    dev->irq_handler_cap = oz::INVALID_CAP_ID;
                }
                if (req.has_cap && req.transferred_cap != oz::INVALID_CAP_ID) {
                    oz::sys_cap_delete(req.transferred_cap);
                }
                std::uint32_t irq_handler = acquire_bsp_irq_handler(0x40);
                if (irq_handler != oz::INVALID_CAP_ID) {
                    dev->irq_handler_cap = oz::INVALID_CAP_ID;
                    oz::sys_cap_delete(TEMP_XFER_SLOT);
                    if (oz::sys_cap_copy(TEMP_XFER_SLOT, irq_handler, static_cast<std::uint32_t>(oz::CapRights::ALL.raw())) == 0) {
                        oz::sys_cap_delete(irq_handler);
                        resp.data[0] = 0;
                        resp.has_cap = true;
                        resp.transferred_cap = TEMP_XFER_SLOT;
                    } else {
                        oz::sys_cap_delete(irq_handler);
                        resp.data[0] = 2;
                    }
                } else {
                    resp.data[0] = 2;
                }
            } else {
                resp.data[0] = 0xFE;
            }
        } else {
            resp.data[0] = 1;
        }
    } else if (cmd == oz::ipc::DrivCmd::NOTIFY_DEVICE_ONLINE) {
        std::uint32_t dev_id = static_cast<std::uint32_t>(req.badge);
        DeviceEntry* dev = find_device_by_id(dev_id);
        if (dev) {
            dev->state = DeviceState::ONLINE;
            dev->reconnect_token = 0;
            resp.data[0] = 0;
            oz::sys_write("[DrivMan] Device ONLINE: dev_id=");
            char num[16];
            to_hex_str(dev_id, num);
            oz::sys_write(&num[14]);
            oz::sys_write("\n\r");
        } else {
            resp.data[0] = 1;
        }
    } else if (cmd == oz::ipc::DrivCmd::GET_DEVICE_CAP) {
        // Phase 1 legacy compatibility
        char dev_name[25] = {};
        const char* src = reinterpret_cast<const char*>(&req.data[1]);
        for (int i = 0; i < 24 && src[i] != '\0'; ++i) {
            dev_name[i] = src[i];
        }

        if (match_name(dev_name, "ahci") || match_name(dev_name, "xhci")) {
            resp.data[0] = 1; // Legacy hardcoded MMIO slots abolished; use GET_DEVICE_RESOURCE
        } else if (match_name(dev_name, "xhci_irq")) {
            DeviceEntry* xhci_dev = nullptr;
            for (std::size_t i = 0; i < g_num_devices; ++i) {
                if (g_devices[i].class_code == 0x0C && g_devices[i].subclass == 0x03 && g_devices[i].prog_if == 0x30) {
                    xhci_dev = &g_devices[i];
                    break;
                }
            }
            if (xhci_dev && xhci_dev->irq_handler_cap != oz::INVALID_CAP_ID) {
                oz::sys_cap_revoke(xhci_dev->irq_handler_cap);
                oz::sys_cap_delete(xhci_dev->irq_handler_cap);
                xhci_dev->irq_handler_cap = oz::INVALID_CAP_ID;
            }
            if (req.has_cap && req.transferred_cap != oz::INVALID_CAP_ID) {
                oz::sys_cap_delete(req.transferred_cap);
            }
            std::uint32_t irq_handler = acquire_bsp_irq_handler(0x40);
            if (irq_handler != oz::INVALID_CAP_ID) {
                if (xhci_dev) xhci_dev->irq_handler_cap = oz::INVALID_CAP_ID;
                oz::sys_cap_delete(TEMP_XFER_SLOT);
                if (oz::sys_cap_copy(TEMP_XFER_SLOT, irq_handler, static_cast<std::uint32_t>(oz::CapRights::ALL.raw())) == 0) {
                    oz::sys_cap_delete(irq_handler);
                    resp.data[0] = 0;
                    resp.has_cap = true;
                    resp.transferred_cap = TEMP_XFER_SLOT;
                } else {
                    oz::sys_cap_delete(irq_handler);
                    resp.data[0] = 2;
                }
                oz::sys_write("[DrivMan] Brokered xHCI IRQ handler capability to driver.\n\r");
            } else {
                resp.data[0] = 2;
            }
        } else if (match_name(dev_name, "fb")) {
            if (oz::sys_cap_copy(TEMP_XFER_SLOT, oz::CAP_FRAMEBUFFER, static_cast<std::uint32_t>(oz::CapRights::ALL)) == 0) {
                resp.data[0] = 0;
                std::uint64_t w = boot_info ? boot_info->fb_width : 0;
                std::uint64_t h = boot_info ? boot_info->fb_height : 0;
                resp.data[1] = (w << 32) | h;
                resp.data[2] = boot_info ? boot_info->fb_size : 0;
                resp.data[3] = boot_info ? boot_info->fb_phys_addr : 0;
                resp.has_cap = true;
                resp.transferred_cap = TEMP_XFER_SLOT;
                oz::sys_write("[DrivMan] Brokered FrameBuffer capability to display server.\n\r");
            } else {
                resp.data[0] = 1;
            }
        } else {
            resp.data[0] = 0xFE;
        }
    } else if (cmd == oz::ipc::DrivCmd::GET_BOOT_INFO) {
        oz::sys_write("[DrivMan] Brokered BootInfo capability to driver.\n\r");
        if (oz::sys_cap_copy(TEMP_XFER_SLOT, oz::CAP_BOOTINFO, static_cast<std::uint32_t>(oz::CapRights::ALL)) == 0) {
            resp.data[0] = 0;
            resp.has_cap = true;
            resp.transferred_cap = TEMP_XFER_SLOT;
        } else {
            resp.data[0] = 1;
        }
    } else {
        oz::sys_write("[DrivMan] ERROR: Unknown IPC command received.\n\r");
        resp.data[0] = 0xFF;
    }
}

static void drivman_ipc_worker() {
    bool has_reply = false;
    oz::IPCMessage req{};
    oz::IPCMessage resp{};
    std::uint32_t recv_slot = oz::g_slot_allocator.allocate_one();

    while (true) {
        int res = oz::sys_reply_and_recv(
            CAP_DRIVMAN_RECV,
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

        if (req.has_cap) {
            recv_slot = oz::g_slot_allocator.allocate_one();
        }

        resp = oz::IPCMessage{};
        process_ipc_message(req, resp, g_boot_info);
        has_reply = true;
    }
}

extern "C" void _start() {
    oz::sys_write("[DrivMan] Device Manager server started (Supervisor Model)!\n\r");

    // Map BootInfo Frame (slot 243) if present
    if (oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, oz::CAP_BOOTINFO, BOOTINFO_VADDR, 0x00, 4096) == 0) {
        g_boot_info = reinterpret_cast<const volatile oz::BootInfo*>(BOOTINFO_VADDR);
    }

    // Initialize Radix-128 Notification Tree
    g_root_notif = oz::sys_notification_create(oz::CAP_RAM);
    g_root_notif_send = oz::sys_notification_create_sender(g_root_notif);
    for (std::size_t n = 0; n < MAX_TREE_NODES; ++n) {
        g_tree_nodes[n] = oz::sys_notification_create(oz::CAP_RAM);
        g_tree_node_sends[n] = oz::sys_notification_create_sender(g_tree_nodes[n]);
        oz::sys_notification_bind_parent(g_tree_nodes[n], g_root_notif_send, 1ULL << n);
    }

    // Spawn passive IPC worker thread for CAP_DRIVMAN_RECV (Driver IPC requests)
    std::uint32_t worker_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t worker_stack = oz::sys_frame_alloc(oz::CAP_RAM, 2);
    static constexpr std::uint64_t WORKER_STACK_TOP = 0x700010000000ULL;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, worker_stack, WORKER_STACK_TOP - 8192, 0x01, 8192);
    oz::sys_tcb_configure(worker_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(drivman_ipc_worker), WORKER_STACK_TOP - 8);

    // Initial hand-off to let worker reach sys_reply_recv and unbind
    std::uint32_t worker_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(worker_tcb, worker_sched);
    std::int64_t w_res = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, worker_sched, 10000);
    oz::SchedNodeStateInfo w_st{};
    if (w_res == 0 && oz::sys_sched_node_get_state(worker_sched, &w_st) == 0 &&
        w_st.dispatch_state == oz::SchedNodeDispatchState::Unready) {
        oz::sys_write("[DrivMan] IPC worker initialized and passive.\n\r");
    }
    oz::sys_cap_delete(worker_sched);

    // Scan PCI bus and register devices
    scan_pci_bus(g_boot_info);

    // Spawn detected drivers via ProcMan (Factory)
    for (std::size_t i = 0; i < g_num_devices; ++i) {
        if (g_devices[i].state == DeviceState::DETECTED) {
            spawn_driver(g_devices[i]);
        }
    }

    oz::sys_write("[DrivMan] Supervisor event loop active.\n\r");

    while (true) {
        std::uint64_t badge = 0;
        int wait_res = oz::sys_notification_wait(g_root_notif, &badge);
        if (wait_res != 0 || badge == 0) continue;

        // Radix-64 Driver Exit / Crash notifications
        for (std::size_t n = 0; n < MAX_TREE_NODES; ++n) {
            if (badge & (1ULL << n)) {
                std::uint64_t node_badge = 0;
                if (oz::sys_notification_poll(g_tree_nodes[n], &node_badge) == 0 && node_badge != 0) {
                    while (node_badge != 0) {
                        int slot = __builtin_ctzll(node_badge);
                        node_badge &= ~(1ULL << slot);
                        std::uint32_t crashed_dev = static_cast<std::uint32_t>(n * 64 + slot);
                        handle_driver_crash(crashed_dev);
                    }
                }
            }
        }
    }
}
