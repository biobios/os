#include "syscall.hpp"
#include "ioas_manager.hpp"
#include "xHCIDriver.hpp"
#include "HIDKeyboard.hpp"
#include "ring_buffer.hpp"
#include "../common/ipc/Protocol.hpp"
#include "../common/ipc/StartupInfo.hpp"
#include <atomic>

OZ_MANIFEST((oz::ProcessManifest{
    .magic = oz::ProcessManifest::MAGIC,
    .version = 1,
    .provides = 0,
    .required = static_cast<std::uint32_t>(oz::ServiceId::WM),
    .device_needed = oz::DeviceRequirement::XHCI,
    .needs_untyped = true,
    .default_data_dir = {}
}));

static constexpr std::uint32_t CAP_CONSOLE_WRITE  = 1;
[[maybe_unused]] static constexpr std::uint32_t CAP_IRQ_RECV       = 2;
static constexpr std::uint32_t CAP_IRQ_HANDLER    = 3;
static constexpr std::uint32_t CAP_KBD_RING_FRAME = 4;
static constexpr std::uint32_t CAP_NOTIF_WM       = 5;
static constexpr std::uint64_t KBD_RING_VIRT      = 0x210000000000ULL;
static constexpr std::uint64_t BADGE_KEYBOARD     = 1ULL << 1;

static HID::Keyboard g_keyboard;
static volatile oz::WMInputRing* g_kbd_ring = nullptr;

static void onHIDReport(const std::uint8_t* report) {
    g_keyboard.processReport(report);
    HID::KeyEvent event;
    while (g_keyboard.pop(event)) {
        if (event.state == HID::KeyState::Pressed) {
            oz::sys_debug_print("[xHCI] Key Pressed: ascii='");
            char cbuf[2] = {event.ascii ? event.ascii : '?', '\0'};
            oz::sys_debug_print(cbuf);
            oz::sys_debug_print("'\n\r");

            std::uint32_t mod = 0;
            if (event.modifiers.left_shift || event.modifiers.right_shift) mod |= static_cast<std::uint32_t>(oz::ipc::WMModifier::SHIFT);
            if (event.modifiers.left_ctrl || event.modifiers.right_ctrl)   mod |= static_cast<std::uint32_t>(oz::ipc::WMModifier::CTRL);
            if (event.modifiers.left_alt || event.modifiers.right_alt)     mod |= static_cast<std::uint32_t>(oz::ipc::WMModifier::ALT);
            if (event.modifiers.left_gui || event.modifiers.right_gui)     mod |= static_cast<std::uint32_t>(oz::ipc::WMModifier::SUPER);

            if (g_kbd_ring) {
                oz::WMInputEvent input_ev{};
                input_ev.type = static_cast<std::uint32_t>(oz::ipc::WMEventType::KEY_DOWN);
                input_ev.code = static_cast<std::uint32_t>(static_cast<std::uint8_t>(event.ascii)) |
                                (static_cast<std::uint32_t>(event.keycode) << 8);
                input_ev.modifiers = mod;

                bool pushed = g_kbd_ring->push(input_ev);
                oz::sys_debug_print("[xHCI] Pushed to kbd_ring: ");
                oz::sys_debug_print(pushed ? "OK, signaling WM\n\r" : "FULL!\n\r");
                oz::sys_notification_signal(CAP_NOTIF_WM, BADGE_KEYBOARD);
            } else {
                oz::IPCMessage msg{};
                msg.data[0] = static_cast<std::uint64_t>(oz::ipc::WMEventType::KEY_DOWN);
                msg.data[1] = static_cast<std::uint64_t>(static_cast<std::uint8_t>(event.ascii));
                msg.data[2] = static_cast<std::uint64_t>(event.keycode);
                msg.data[3] = static_cast<std::uint64_t>(mod);
                oz::IPCMessage resp{};
                oz::sys_call(CAP_CONSOLE_WRITE, &msg, &resp);
            }
        }
    }
}

// Global storage for the Controller to avoid stack overflow
// (Controller is ~290KB due to devices_[256], stack is only 8KB)
static xHCIDriver::Controller* g_xhci = nullptr;
static std::uint32_t g_irq_handler_cap = 0;
static std::atomic<std::uint32_t> g_irq_recv_ep{0};
static std::atomic<std::uint32_t> g_irq_worker_tcb{0};
static constexpr std::uint64_t IRQ_BUDGET_US = 100000;
static constexpr std::uint64_t BADGE_IRQ_REPLENISH = 1ULL << 12;

static void xhci_irq_worker() {
    oz::sys_debug_print("[xHCI Worker] IRQ Worker Thread active, entering Recv/ReplyRecv loop...\n\r");
    oz::IPCMessage irq_msg{};
    while (true) {
        std::uint32_t ep = g_irq_recv_ep.load();
        if (ep == 0 || ep == oz::INVALID_CAP_ID) {
            std::uint32_t self_tcb = g_irq_worker_tcb.load();
            if (self_tcb != 0) {
                oz::sys_tcb_bind_sched_node(self_tcb, 0);
            }
            continue;
        }
        if (oz::sys_recv(ep, &irq_msg) == 0) {
            while (true) {
                if (g_xhci) {
                    g_xhci->processEvents();
                    g_xhci->clearEventInterruptStatus();
                }
                oz::IPCMessage dummy_rep{};
                if (oz::sys_reply_and_recv(ep, &dummy_rep, &irq_msg) != 0) {
                    break;
                }
            }
        } else {
            // If revoked due to budget exhaustion, wait to be re-dispatched after main replenishes EP
            std::uint32_t self_tcb = g_irq_worker_tcb.load();
            if (self_tcb != 0) {
                oz::sys_tcb_bind_sched_node(self_tcb, 0);
            }
        }
    }
}

extern "C" void oz_main(const oz::ProcessStartupInfo* info) {
    oz::LocalNamespace::init(info);
    oz::sys_debug_print("xHCI Server started (Normal Thread)!\n\r");

    // Map shared Keyboard Ring Buffer Frame (slot 4)
    if (oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, CAP_KBD_RING_FRAME, KBD_RING_VIRT, 0x01, 4096) == 0) {
        g_kbd_ring = reinterpret_cast<volatile oz::WMInputRing*>(KBD_RING_VIRT);
        oz::sys_debug_print("[xHCI] Shared Keyboard Ring Buffer mapped successfully.\n\r");
    }

    std::uint32_t mmio_cap = oz::INVALID_CAP_ID;
    std::uint32_t iommu_group_cap = oz::INVALID_CAP_ID;
    std::uint32_t device_cap = oz::INVALID_CAP_ID;
    std::uint32_t drivman_cap = oz::LocalNamespace::get_cap(oz::CapRole::DRIVMAN);

    if (drivman_cap != 0) {
        // Phase 2 Supervisor Protocol
        oz::IPCMessage sess_req{};
        sess_req.data[0] = static_cast<std::uint64_t>(oz::ipc::DrivCmd::INIT_DEVICE_SESSION);
        oz::IPCMessage sess_resp{};
        if (oz::sys_call(drivman_cap, &sess_req, &sess_resp) && sess_resp.data[0] == 0) {
            oz::sys_debug_print("[xHCI] Initialized device session with DrivMan.\n\r");

            // 1. Request MMIO resource (res_type = 1, res_idx = 0)
            oz::IPCMessage res_req{};
            res_req.data[0] = static_cast<std::uint64_t>(oz::ipc::DrivCmd::GET_DEVICE_RESOURCE);
            res_req.data[1] = 1; // MMIO_BAR
            res_req.data[2] = 0; // BAR 0
            oz::IPCMessage res_resp{};
            if (oz::sys_call_recv_cap(drivman_cap, &res_req, &res_resp) && res_resp.data[0] == 0 && res_resp.has_cap) {
                mmio_cap = res_resp.transferred_cap;
                oz::sys_debug_print("[xHCI] Obtained MMIO frame cap from DrivMan.\n\r");
            } else {
                oz::sys_debug_print("[xHCI] Failed to obtain MMIO frame cap from DrivMan!\n\r");
                oz::sys_exit(1);
            }

            // 2. Request IRQ Handler resource (res_type = 2)
            oz::IPCMessage irq_req{};
            irq_req.data[0] = static_cast<std::uint64_t>(oz::ipc::DrivCmd::GET_DEVICE_RESOURCE);
            irq_req.data[1] = 2; // IRQ_HANDLER
            oz::IPCMessage irq_resp{};
            if (oz::sys_call_recv_cap(drivman_cap, &irq_req, &irq_resp) && irq_resp.data[0] == 0 && irq_resp.has_cap) {
                g_irq_handler_cap = irq_resp.transferred_cap;
                oz::sys_debug_print("[xHCI] Obtained IRQ Handler cap from DrivMan.\n\r");
            } else {
                oz::sys_debug_print("[xHCI] Failed to obtain IRQ Handler cap from DrivMan!\n\r");
                oz::sys_exit(1);
            }

            // 3. Request IommuGroup (res_type = 4) and Device (res_type = 5)
            oz::IPCMessage grp_req{};
            grp_req.data[0] = static_cast<std::uint64_t>(oz::ipc::DrivCmd::GET_DEVICE_RESOURCE);
            grp_req.data[1] = 4; // IOMMU_GROUP
            oz::IPCMessage grp_resp{};
            if (oz::sys_call_recv_cap(drivman_cap, &grp_req, &grp_resp) && grp_resp.data[0] == 0 && grp_resp.has_cap) {
                iommu_group_cap = grp_resp.transferred_cap;
            }
            oz::IPCMessage dev_req{};
            dev_req.data[0] = static_cast<std::uint64_t>(oz::ipc::DrivCmd::GET_DEVICE_RESOURCE);
            dev_req.data[1] = 5; // DEVICE
            oz::IPCMessage dev_resp{};
            if (oz::sys_call_recv_cap(drivman_cap, &dev_req, &dev_resp) && dev_resp.data[0] == 0 && dev_resp.has_cap) {
                device_cap = dev_resp.transferred_cap;
            }
        } else {
            oz::sys_debug_print("[xHCI] Failed to initialize device session with DrivMan!\n\r");
            oz::sys_exit(1);
        }
    } else {
        // Fallback for standalone test harness (xhcitest)
        mmio_cap = 241;
        g_irq_handler_cap = CAP_IRQ_HANDLER; // slot 3
        oz::CapInfo info{};
        if (oz::sys_cap_identify(246, &info) == 0 && info.type == static_cast<std::uint8_t>(oz::CapType::IommuGroup)) {
            iommu_group_cap = 246;
        }
        if (oz::sys_cap_identify(247, &info) == 0 && info.type == static_cast<std::uint8_t>(oz::CapType::Device)) {
            device_cap = 247;
        }
        oz::sys_debug_print("[xHCI] Using standalone pre-wired caps (slot 241, 3, 246, 247).\n\r");
    }

    static oz::IoasMapper g_xhci_ioas;
    oz::IoasMapper* ioas_ptr = nullptr;
    if (iommu_group_cap != oz::INVALID_CAP_ID) {
        if (!g_xhci_ioas.init(oz::CAP_RAM, iommu_group_cap)) {
            oz::sys_debug_print("[xHCI] Failed to initialize & bind IOAS!\n\r");
            oz::sys_exit(1);
        }
        ioas_ptr = &g_xhci_ioas;
    }
    if (device_cap != oz::INVALID_CAP_ID) {
        if (oz::sys_device_configure_msi(device_cap, 0, g_irq_handler_cap) != 0) {
            oz::sys_debug_print("[xHCI] WARNING: ConfigureMsi failed!\n\r");
        }
        if (oz::sys_device_set_bus_master(device_cap, true) != 0) {
            oz::sys_debug_print("[xHCI] Failed to enable PCI Bus Master!\n\r");
            oz::sys_exit(1);
        }
    }

    // Map xHCI MMIO (using actual BAR frame size, e.g. 3 pages with MSI-X page excluded)
    static constexpr std::uint64_t MMIO_VIRT = 0x200000000000;
    std::uint64_t mmio_size = oz::sys_frame_size(mmio_cap);
    if (mmio_size == 0) mmio_size = 16uz * 4096;
    if (oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, mmio_cap, MMIO_VIRT, 0x10 | 0x01, mmio_size) != 0) {
        oz::sys_debug_print("Failed to map xHCI MMIO!\n\r");
        oz::sys_exit(1);
    }

    // Heap allocation to avoid stack overflow
    g_xhci = new xHCIDriver::Controller(MMIO_VIRT, ioas_ptr);
    g_xhci->setReportCallback(onHIDReport);

    if (!g_xhci->initialize()) {
        oz::sys_debug_print("xHCI initialization failed!\n\r");
        oz::sys_exit(1);
    }

    g_xhci->scanInitialPorts();
    g_xhci->processEvents(); // Process initial port status changes

    // Spawn dedicated Worker Thread (normal TCB) for hardware IRQ processing
    static constexpr std::uint64_t IRQ_STACK_TOP = 0x700020000000ULL;
    std::uint32_t irq_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4); // 16KB stack
    if (irq_stack == oz::INVALID_CAP_ID ||
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, irq_stack, IRQ_STACK_TOP - 16384, oz::MapFrameFlags::WRITABLE, 16384) != 0) {
        oz::sys_debug_print("[xHCI] Failed to allocate IRQ Worker stack!\n\r");
        oz::sys_exit(1);
    }

    std::uint32_t ithread = oz::sys_tcb_create(oz::CAP_RAM);
    if (ithread == oz::INVALID_CAP_ID) {
        oz::sys_debug_print("[xHCI] Failed to create TCB object!\n\r");
        oz::sys_exit(1);
    }

    if (oz::sys_tcb_configure(ithread, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                              reinterpret_cast<std::uint64_t>(xhci_irq_worker), IRQ_STACK_TOP - 8) != 0) {
        oz::sys_debug_print("[xHCI] Failed to configure TCB!\n\r");
        oz::sys_exit(1);
    }

    std::uint32_t own_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(ithread, own_sched);
    g_irq_worker_tcb.store(ithread);

    std::uint32_t inotif = oz::sys_notification_create(oz::CAP_RAM);
    std::uint32_t inotif_send = oz::sys_notification_create_sender(inotif);
    oz::sys_irq_set_notification(g_irq_handler_cap, inotif_send, BADGE_IRQ_REPLENISH);
    oz::sys_cap_delete(inotif_send);

    std::uint32_t init_ep = oz::sys_irq_configure_budget_ep(g_irq_handler_cap, IRQ_BUDGET_US);
    if (init_ep == oz::INVALID_CAP_ID) {
        oz::sys_debug_print("[xHCI] Failed to configure IRQ budget / RecvEndpoint!\n\r");
        oz::sys_exit(1);
    }
    g_irq_recv_ep.store(init_ep);

    // Initial hand-off on own_sched to enter Recv(g_irq_recv_ep)
    oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, own_sched, 100000);

    // Notify DrivMan that device is online
    if (drivman_cap != 0) {
        oz::IPCMessage on_msg{};
        on_msg.data[0] = static_cast<std::uint64_t>(oz::ipc::DrivCmd::NOTIFY_DEVICE_ONLINE);
        oz::IPCMessage on_resp{};
        oz::sys_call(drivman_cap, &on_msg, &on_resp);
    }

    oz::sys_debug_print("xHCI ready, waiting for events (Supervisor Loop active)...\n\r");

    // Main Thread Supervisor Loop: Replenish IRQ budget & reissue RecvEndpoint on exhaustion
    while (true) {
        std::uint64_t badge = 0;
        int wait_res = oz::sys_notification_wait(inotif, &badge);
        if (wait_res == 0 && (badge & BADGE_IRQ_REPLENISH)) {
            oz::sys_debug_print("[xHCI Main] IRQ Thread budget replenishment / resume\n\r");
            std::uint32_t old_ep = g_irq_recv_ep.exchange(0);
            if (old_ep != 0 && old_ep != oz::INVALID_CAP_ID) {
                oz::sys_cap_delete(old_ep);
                oz::g_slot_allocator.free(old_ep);
            }
            std::uint32_t new_ep = oz::sys_irq_configure_budget_ep(g_irq_handler_cap, IRQ_BUDGET_US);
            g_irq_recv_ep.store(new_ep);
            oz::sys_tcb_bind_sched_node(ithread, own_sched);
            oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, own_sched, 100000);
        }
    }
}

