#include "syscall.hpp"
#include "../common/ipc/Protocol.hpp"
#include "../common/ipc/StartupInfo.hpp"
#include "../common/utils/utils.hpp"

// User-space Scheduler Daemon (Ring 3)
// Architecture: SchedNode Scheduling Context & Radix-64 Multi-stage Notification Model
// Policy: SchedNode (Scheduling Context) management, priority, time accounting, and pure Notification wakeup.

[[maybe_unused]] static constexpr std::uint32_t CAP_CONSOLE_WRITE = 1;
static constexpr std::uint32_t CAP_SCHED_RECV    = 2;
static constexpr std::uint32_t CAP_SCHED_NOTIF   = 3; // Root Notification for waking up

static constexpr std::size_t MAX_GROUPS = 4;
static constexpr std::size_t SCHED_NODES_PER_GROUP = 64;
static constexpr std::size_t MAX_SCHED_NODES = MAX_GROUPS * SCHED_NODES_PER_GROUP;
[[maybe_unused]] static constexpr std::uint64_t BADGE_SCHED_IPC = 1ULL << 63;

static constexpr std::size_t MAX_FREE_SCHED_NODES = 128;
static std::uint32_t g_sched_pool[MAX_FREE_SCHED_NODES]{};
static std::size_t g_sched_pool_count = 0;

static constexpr std::size_t MAX_IRQ_HANDLERS = 8;
struct IrqHandlerControlBlock {
    bool in_use{false};
    std::uint32_t tcb_cap{oz::INVALID_CAP_ID};
    std::uint32_t sched_cap{oz::INVALID_CAP_ID};
    std::uint64_t budget_us{10000};
    std::uint64_t badge{0};
    std::size_t consecutive_timeouts{0};
};
static IrqHandlerControlBlock g_irq_handlers[MAX_IRQ_HANDLERS]{};

static std::uint32_t alloc_sched_node() {
    if (g_sched_pool_count > 0) {
        return g_sched_pool[--g_sched_pool_count];
    }
    return oz::sys_sched_node_create(oz::CAP_RAM);
}

static void free_sched_node(std::uint32_t sched_cap) {
    if (sched_cap == oz::INVALID_CAP_ID) return;
    if (g_sched_pool_count < MAX_FREE_SCHED_NODES) {
        g_sched_pool[g_sched_pool_count++] = sched_cap;
    } else {
        oz::sys_cap_delete(sched_cap);
    }
}

// SchedNode Control Block (Scheduling Context ledger)
struct SchedNodeControlBlock {
    std::uint64_t total_cycles{0};
    std::uint64_t time_slice_us{10000}; // 10ms default donation budget
    std::uint64_t bound_thread_id{0};
    std::uint32_t sched_cap{oz::INVALID_CAP_ID};
    std::uint32_t priority{1};
    // Debug & tracking context (bound TCB, if any)
    std::uint32_t bound_tcb_cap{oz::INVALID_CAP_ID};
    bool in_use{false};
    bool is_ready{true};
};

static SchedNodeControlBlock g_sched_nodes[MAX_SCHED_NODES]{};
static std::uint32_t g_sched_notif_send = oz::INVALID_CAP_ID;
static std::uint32_t g_group_notifs[MAX_GROUPS]{};
static std::uint32_t g_group_notif_sends[MAX_GROUPS]{};
static std::uint64_t g_ready_bitmaps[MAX_GROUPS]{};
static std::size_t g_current_index = MAX_SCHED_NODES - 1;
static std::size_t g_active_count = 0;

static void print_dec(std::uint64_t val) {
    if (val == 0) {
        oz::sys_debug_print("0");
        return;
    }
    char buf[24];
    int pos = 0;
    char tmp[24];
    int tpos = 0;
    while (val > 0) {
        tmp[tpos++] = static_cast<char>('0' + (val % 10));
        val /= 10;
    }
    while (tpos > 0) {
        buf[pos++] = tmp[--tpos];
    }
    buf[pos] = '\0';
    oz::sys_debug_print(buf);
}

static std::size_t add_sched_node(std::uint32_t sched_cap, std::uint32_t priority, std::uint64_t budget_us,
                             std::uint32_t bound_tcb_cap = oz::INVALID_CAP_ID) {
    if (sched_cap == oz::INVALID_CAP_ID) return MAX_SCHED_NODES;

    for (std::size_t i = 0; i < MAX_SCHED_NODES; ++i) {
        if (!g_sched_nodes[i].in_use) {
            std::size_t g = i / SCHED_NODES_PER_GROUP;
            std::size_t slot = i % SCHED_NODES_PER_GROUP;

            g_sched_nodes[i].in_use = true;
            g_sched_nodes[i].sched_cap = sched_cap;
            g_sched_nodes[i].priority = priority ? priority : 1;
            g_sched_nodes[i].time_slice_us = budget_us ? budget_us : 10000;
            g_sched_nodes[i].is_ready = true;
            g_sched_nodes[i].total_cycles = 0;
            g_sched_nodes[i].bound_tcb_cap = bound_tcb_cap;

            std::uint64_t tid = 0;
            if (bound_tcb_cap != oz::INVALID_CAP_ID) {
                oz::sys_tcb_get_id(bound_tcb_cap, &tid);
            }
            g_sched_nodes[i].bound_thread_id = tid;

            // Register Radix-128 group SendNotification with slot mask on the sched_node
            oz::sys_sched_node_bind_notification(sched_cap, g_group_notif_sends[g], 1ULL << slot);

            g_ready_bitmaps[g] |= (1ULL << slot);
            g_active_count++;

            oz::sys_debug_print("[Sched] Registered sched_node slot=");
            print_dec(i);
            oz::sys_debug_print(", sched_cap=");
            print_dec(sched_cap);
            if (tid != 0) {
                oz::sys_debug_print(", bound_tid=");
                print_dec(tid);
            }
            oz::sys_debug_print("\n\r");
            return i;
        }
    }
    return MAX_SCHED_NODES;
}

static void remove_sched_node_by_slot(std::size_t i) {
    if (i >= MAX_SCHED_NODES || !g_sched_nodes[i].in_use) return;

    std::size_t g = i / SCHED_NODES_PER_GROUP;
    std::size_t slot = i % SCHED_NODES_PER_GROUP;

    g_ready_bitmaps[g] &= ~(1ULL << slot);

    if (g_sched_nodes[i].bound_tcb_cap != oz::INVALID_CAP_ID) {
        oz::sys_tcb_bind_sched_node(g_sched_nodes[i].bound_tcb_cap, oz::CAP_NULL);
    }
    oz::sys_sched_node_bind_notification(g_sched_nodes[i].sched_cap, oz::CAP_NULL, 0);
    free_sched_node(g_sched_nodes[i].sched_cap);

    g_sched_nodes[i].in_use = false;
    g_sched_nodes[i].sched_cap = oz::INVALID_CAP_ID;
    g_sched_nodes[i].bound_tcb_cap = oz::INVALID_CAP_ID;
    g_sched_nodes[i].bound_thread_id = 0;
    g_sched_nodes[i].is_ready = false;

    if (g_active_count > 0) g_active_count--;
}

static void remove_sched_node_by_tid(std::uint64_t tid) {
    if (tid == 0) return;
    for (std::size_t i = 0; i < MAX_SCHED_NODES; ++i) {
        if (g_sched_nodes[i].in_use && g_sched_nodes[i].bound_thread_id == tid) {
            remove_sched_node_by_slot(i);
            return;
        }
    }
}

static void remove_sched_node_by_cap(std::uint32_t cap) {
    for (std::size_t i = 0; i < MAX_SCHED_NODES; ++i) {
        if (g_sched_nodes[i].in_use && (g_sched_nodes[i].sched_cap == cap || g_sched_nodes[i].bound_tcb_cap == cap)) {
            remove_sched_node_by_slot(i);
            return;
        }
    }
}

static bool is_any_ready() {
    for (std::size_t g = 0; g < MAX_GROUPS; ++g) {
        if (g_ready_bitmaps[g] != 0) return true;
    }
    return false;
}

static std::size_t pick_next_ready_sched_node() {
    if (!is_any_ready()) return MAX_SCHED_NODES;

    for (std::size_t count = 0; count < MAX_SCHED_NODES; ++count) {
        g_current_index = (g_current_index + 1) % MAX_SCHED_NODES;
        std::size_t g = g_current_index / SCHED_NODES_PER_GROUP;
        std::size_t slot = g_current_index % SCHED_NODES_PER_GROUP;
        if ((g_ready_bitmaps[g] & (1ULL << slot)) != 0 && g_sched_nodes[g_current_index].in_use && g_sched_nodes[g_current_index].is_ready) {
            return g_current_index;
        }
    }
    return MAX_SCHED_NODES;
}

static void sched_ipc_worker() {
    bool has_reply = false;
    oz::IPCMessage req{};
    oz::IPCMessage resp{};
    std::uint32_t recv_slot = oz::g_slot_allocator.allocate_one();
    while (true) {
        int res = oz::sys_reply_recv(CAP_SCHED_RECV, has_reply ? &resp : nullptr, &req, recv_slot);
        if (res != 0) {
            has_reply = false;
            continue;
        }

        if (req.has_cap) {
            recv_slot = oz::g_slot_allocator.allocate_one();
        }

        auto cmd = static_cast<oz::ipc::SchedCmd>(req.data[0]);
        resp = oz::IPCMessage{};

        if (cmd == oz::ipc::SchedCmd::REGISTER_THREAD || cmd == oz::ipc::SchedCmd::REGISTER_SCHED_NODE) {
            if (req.has_cap) {
                std::uint32_t cap = req.transferred_cap;
                std::uint32_t priority = static_cast<std::uint32_t>(req.data[1]);
                std::uint64_t budget = req.data[2] ? req.data[2] : 10000;

                // Allocate sched_node and bind to TCB (Legacy helper / Active thread setup)
                std::uint32_t sched_node = alloc_sched_node();
                if (sched_node != oz::INVALID_CAP_ID) {
                    oz::sys_tcb_bind_sched_node(cap, sched_node);
                    std::size_t idx = add_sched_node(sched_node, priority, budget, cap);
                    resp.data[0] = (idx < MAX_SCHED_NODES) ? 0 : 1;
                } else {
                    resp.data[0] = 1;
                }
            } else {
                resp.data[0] = 1;
            }
        } else if (cmd == oz::ipc::SchedCmd::CREATE_SCHED_NODE) {
            std::uint32_t priority = static_cast<std::uint32_t>(req.data[1]);
            std::uint64_t budget = req.data[2] ? req.data[2] : 10000;
            std::uint32_t sched_node = alloc_sched_node();
            if (sched_node != oz::INVALID_CAP_ID) {
                std::size_t idx = add_sched_node(sched_node, priority, budget, oz::INVALID_CAP_ID);
                if (idx < MAX_SCHED_NODES) {
                    resp.data[0] = 0;
                    resp.transferred_cap = sched_node;
                    resp.has_cap = true;
                } else {
                    free_sched_node(sched_node);
                    resp.data[0] = 1;
                }
            } else {
                resp.data[0] = 1;
            }
        } else if (cmd == oz::ipc::SchedCmd::UNREGISTER_THREAD || cmd == oz::ipc::SchedCmd::UNREGISTER_SCHED_NODE) {
            if (req.data[1] != 0) {
                remove_sched_node_by_tid(req.data[1]);
            }
            if (req.has_cap) {
                std::uint64_t tid = 0;
                if (oz::sys_tcb_get_id(req.transferred_cap, &tid) == 0 && tid != 0) {
                    remove_sched_node_by_tid(tid);
                } else {
                    remove_sched_node_by_cap(req.transferred_cap);
                }
                oz::sys_cap_delete(req.transferred_cap);
                oz::g_slot_allocator.free(req.transferred_cap);
            }
            resp.data[0] = 0;
        } else if (cmd == oz::ipc::SchedCmd::GET_SCHED_INFO) {
            resp.data[0] = 0;
            resp.data[1] = g_active_count;
        } else if (cmd == oz::ipc::SchedCmd::REGISTER_IRQ_HANDLER) {
            if (req.has_cap) {
                std::uint64_t budget_us = req.data[2] ? req.data[2] : 5000;
                std::uint32_t sched_node = alloc_sched_node();
                oz::sys_tcb_bind_sched_node(req.transferred_cap, sched_node);

                // Register handler block for replenishment tracking
                std::size_t h_idx = MAX_IRQ_HANDLERS;
                for (std::size_t i = 0; i < MAX_IRQ_HANDLERS; ++i) {
                    if (!g_irq_handlers[i].in_use) {
                        h_idx = i;
                        break;
                    }
                }
                if (h_idx < MAX_IRQ_HANDLERS) {
                    std::uint64_t badge = (1ULL << (50 + h_idx));
                    g_irq_handlers[h_idx].in_use = true;
                    g_irq_handlers[h_idx].tcb_cap = req.transferred_cap;
                    g_irq_handlers[h_idx].sched_cap = sched_node;
                    g_irq_handlers[h_idx].budget_us = budget_us;
                    g_irq_handlers[h_idx].badge = badge;
                    g_irq_handlers[h_idx].consecutive_timeouts = 0;
                }

                resp.data[0] = 0;

                // Run handler once to let it initialize and enter reservation wait (sys_irq_wait)
                oz::SchedResult init_res = oz::sys_sched_node_switch(sched_node, budget_us);
                if (static_cast<std::int64_t>(init_res.reason) < 0) {
                    resp.data[0] = 1;
                }
            } else {
                resp.data[0] = 1;
            }
        } else {
            resp.data[0] = 1;
        }
        has_reply = true;
    }
}

static void process_woken_mask(std::uint64_t woken_mask) {
    // Check IRQ Handler Budget Exhaustion notifications (Section 4.1 & 6.2)
    for (std::size_t i = 0; i < MAX_IRQ_HANDLERS; ++i) {
        if (g_irq_handlers[i].in_use && (woken_mask & g_irq_handlers[i].badge)) {
            woken_mask &= ~g_irq_handlers[i].badge;

            oz::sys_debug_print("[Sched] IRQ Handler budget exhausted. Resuming handler on own_sched...\n\r");

            // Resume interrupted IRQ handler from its interrupted rip
            oz::SchedResult res = oz::sys_sched_node_switch(g_irq_handlers[i].sched_cap, g_irq_handlers[i].budget_us);
            oz::sys_debug_print("[Sched] Replenishment sched_node_switch returned reason=");
            print_dec(static_cast<std::uint64_t>(res.reason));
            oz::sys_debug_print("\n\r");

            // Handle SchedReason::TIMEOUT return reason
            if (res.reason == oz::SchedReason::TIMEOUT) {
                g_irq_handlers[i].consecutive_timeouts++;
                oz::sys_debug_print("[Sched] WARNING: IRQ handler timed out again on re-execution! consecutive=");
                print_dec(g_irq_handlers[i].consecutive_timeouts);
                oz::sys_debug_print("\n\r");
                if (g_irq_handlers[i].consecutive_timeouts >= 3) {
                    oz::sys_debug_print("[Sched] ERROR: IRQ handler live-lock detected. Stopping injection.\n\r");
                }
            } else {
                g_irq_handlers[i].consecutive_timeouts = 0;
            }
        }
    }

    while (woken_mask != 0) {
        int g = __builtin_ctzll(woken_mask);
        woken_mask &= ~(1ULL << g);

        if (static_cast<std::size_t>(g) < MAX_GROUPS && g_group_notifs[g] != oz::INVALID_CAP_ID) {
            std::uint64_t woken_sched_nodes = 0;
            if (oz::sys_notification_poll(g_group_notifs[g], &woken_sched_nodes) == 0 && woken_sched_nodes != 0) {
                g_ready_bitmaps[g] |= woken_sched_nodes;
                while (woken_sched_nodes != 0) {
                    int slot = __builtin_ctzll(woken_sched_nodes);
                    woken_sched_nodes &= ~(1ULL << slot);
                    std::size_t idx = g * SCHED_NODES_PER_GROUP + slot;
                    if (idx < MAX_SCHED_NODES && g_sched_nodes[idx].in_use) {
                        g_sched_nodes[idx].is_ready = true;
                    }
                }
            }
        }
    }
}

extern "C" void oz_main(const oz::ProcessStartupInfo* info) {
    oz::LocalNamespace::init(info);
    oz::sys_debug_print("[Sched] User-space Scheduler Daemon started (Pure SchedNode Scheduling Context Model)!\n\r");

    // Initialize Radix-128 Child Notifications for groups
    g_sched_notif_send = oz::sys_notification_create_sender(CAP_SCHED_NOTIF);
    for (std::size_t g = 0; g < MAX_GROUPS; ++g) {
        g_group_notifs[g] = oz::sys_notification_create(oz::CAP_RAM);
        g_group_notif_sends[g] = oz::sys_notification_create_sender(g_group_notifs[g]);
        oz::sys_notification_bind_parent(g_group_notifs[g], g_sched_notif_send, 1ULL << g);
    }

    // Pre-wire Core 5 TCBs from StartupInfo (MemMan, VFS, DrivMan, ProcMan)
    if (info && info->magic == oz::ProcessStartupInfo::MAGIC) {
        for (std::size_t i = 0; i < info->num_caps; ++i) {
            const auto& cap = info->caps[i];
            if (cap.role == oz::CapRole::CUSTOM &&
                cap.name[0] == 't' && cap.name[1] == 'c' && cap.name[2] == 'b' && cap.name[3] == ':') {
                std::uint32_t sched_node = alloc_sched_node();
                if (sched_node != oz::INVALID_CAP_ID) {
                    oz::sys_tcb_bind_sched_node(cap.slot, sched_node);
                    add_sched_node(sched_node, 1, 50000, cap.slot);
                    oz::sys_debug_print("[Sched] Pre-wired Core 5 TCB registered: ");
                    oz::sys_debug_print(cap.name);
                    oz::sys_debug_print("\n\r");
                }
            }
        }
    }

    // Spawn passive worker thread for CAP_SCHED_RECV (Thread-per-Endpoint model)
    std::uint32_t worker_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t worker_stack = oz::sys_frame_alloc(oz::CAP_RAM, 2);
    static constexpr std::uint64_t WORKER_STACK_TOP = 0x700010000000ULL;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, worker_stack, WORKER_STACK_TOP - 8192, 0x01, 8192);
    oz::sys_tcb_configure(worker_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(sched_ipc_worker), WORKER_STACK_TOP - 8);

    // Initial hand-off to let worker reach sys_reply_recv and unbind
    std::uint32_t worker_sched = alloc_sched_node();
    oz::sys_tcb_bind_sched_node(worker_tcb, worker_sched);
    oz::SchedResult w_res = oz::sys_sched_node_switch(worker_sched, 10000);
    if (w_res.reason == oz::SchedReason::ORPHANED || w_res.reason == oz::SchedReason::BLOCKED) {
        oz::sys_debug_print("[Sched] IPC worker initialized and passive.\n\r");
    }
    free_sched_node(worker_sched);

    while (true) {
        // 1. Batch collect woken up sched_nodes via O(K) Radix-64 Notification polling
        std::uint64_t woken_mask = 0;
        if (oz::sys_notification_poll(CAP_SCHED_NOTIF, &woken_mask) == 0 && woken_mask != 0) {
            process_woken_mask(woken_mask);
        }

        // 2. If no sched_nodes are ready, sleep in low-power idle (HLT) until an event arrives
        if (!is_any_ready()) {
            std::uint64_t idle_woken = 0;
            oz::sys_debug_print("[Sched] No ready sched_nodes! Calling notification_wait...\n\r");
            oz::sys_notification_wait(CAP_SCHED_NOTIF, &idle_woken);
            oz::sys_debug_print("[Sched] Woke from notification_wait, idle_woken=");
            print_dec(idle_woken);
            oz::sys_debug_print("\n\r");
            process_woken_mask(idle_woken);
            continue;
        }

        // 3. Pick next ready sched_node
        std::size_t next_idx = pick_next_ready_sched_node();
        if (next_idx >= MAX_SCHED_NODES) {
            continue;
        }

        SchedNodeControlBlock& target = g_sched_nodes[next_idx];
        std::size_t g = next_idx / SCHED_NODES_PER_GROUP;
        std::size_t slot = next_idx % SCHED_NODES_PER_GROUP;

        // 4. Inject time and switch to target sched_node (Pure SchedNode Model)
        oz::SchedResult res = oz::sys_sched_node_switch(target.sched_cap, target.time_slice_us);

        oz::sys_debug_print("[Sched] sched_node_switch slot=");
        print_dec(next_idx);
        oz::sys_debug_print(", sched_cap=");
        print_dec(target.sched_cap);
        if (target.bound_thread_id != 0) {
            oz::sys_debug_print(", tid=");
            print_dec(target.bound_thread_id);
        }
        oz::sys_debug_print(" returned reason=");
        print_dec(static_cast<std::uint64_t>(res.reason));
        oz::sys_debug_print("\n\r");

        // 5. Account consumed microseconds (unless PREEMPTED, where irq_vector contains vector)
        if (res.reason != oz::SchedReason::PREEMPTED) {
            target.total_cycles += res.consumed_us;
        }

        // 6. Handle return reason
        switch (res.reason) {
            case oz::SchedReason::TIMEOUT:
                // Timeslice expired: still ready, round-robin continue (replenish next turn)
                break;
            case oz::SchedReason::BLOCKED: {
                // Blocked on IPC/Notification: mark unready until notified
                target.is_ready = false;
                g_ready_bitmaps[g] &= ~(1ULL << slot);
                break;
            }
            case oz::SchedReason::PREEMPTED: {
                // Preempted by hardware interrupt handler timeout (Clean Unwind)
                std::uint64_t irq_vector = res.irq_vector;
                oz::sys_debug_print("[Sched] Handled PREEMPTED: IRQ handler timed out on vector ");
                print_dec(irq_vector);
                oz::sys_debug_print("\n\r");
                // The interrupted sched_node target remains Ready in scheduler queue
                break;
            }
            case oz::SchedReason::ORPHANED: {
                // Target thread became passive, parked (sys_exit -> sys_park), or unlinked sched_node
                // Keep sched_node non-ready; Sched reclaims it on UNREGISTER_THREAD when ProcMan reaps
                oz::sys_debug_print("[Sched] SchedNode unlinked/orphaned on slot=");
                print_dec(next_idx);
                oz::sys_debug_print("\n\r");
                target.is_ready = false;
                g_ready_bitmaps[g] &= ~(1ULL << slot);
                break;
            }
            default: {
                if (static_cast<std::int64_t>(res.reason) < 0) {
                    target.is_ready = false;
                    g_ready_bitmaps[g] &= ~(1ULL << slot);
                }
                break;
            }
        }
    }
}
