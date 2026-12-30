#include "ktest_helpers.hpp"
#include "smp_worker.hpp"
#include <atomic>

namespace oz::ktest::smp {

// ============================================================================
// Constants & Shared Helpers
// ============================================================================

static constexpr std::uint32_t MAX_TEST_CPUS     = 8;
static constexpr std::uint64_t SMP_STACK_BASE_VA = 0x702000000000ULL;
static constexpr std::uint64_t SMP_STACK_STRIDE  = 0x10000ULL;
static constexpr std::uint64_t PT_STRESS_BASE_VA = 0x702100000000ULL;
static constexpr std::uint64_t MAX_WAIT_SPINS    = 50000000ULL;

static constexpr std::uint64_t stack_va_for(std::uint32_t slot_idx) noexcept {
    return SMP_STACK_BASE_VA + static_cast<std::uint64_t>(slot_idx) * SMP_STACK_STRIDE;
}

template <typename Pred>
static bool wait_until(Pred&& pred, std::uint64_t max_spins = MAX_WAIT_SPINS) noexcept {
    for (std::uint64_t i = 0; i < max_spins; ++i) {
        if (pred()) return true;
        __asm__ volatile("pause" ::: "memory");
    }
    return pred();
}

static bool query_online_cpus(std::uint32_t& out_count, std::uint32_t& out_bsp_id) {
    out_count  = 0;
    out_bsp_id = 0;
    return CpuControlHandle::root().get_cpu_count(&out_count, &out_bsp_id) == 0 && out_count >= 1;
}

static bool is_slot_null(std::uint64_t cptr) {
    CapInfo info{};
    std::int64_t rc = sys_cnode_identify_cptr(CPTR_ROOT, cptr, &info);
    return rc != 0 || info.type == static_cast<std::uint8_t>(CapType::Null);
}

static void spin_pause(std::uint64_t iters) noexcept {
    for (std::uint64_t i = 0; i < iters; ++i) {
        __asm__ volatile("pause" ::: "memory");
    }
}

// ============================================================================
// Category 1: Core Enumeration, Info Query & Rights Attenuation
// ============================================================================

static void run_smp_core_enum_and_rights() {
    auto cc = CpuControlHandle::root();
    std::uint32_t cnt = 0;
    std::uint32_t bsp_id = 0xFFFFFFFFU;
    std::int64_t cnt_rc = cc.get_cpu_count(&cnt, &bsp_id);
    bool cnt_ok = (cnt_rc == 0 && cnt >= 1 && cnt <= MAX_TEST_CPUS && bsp_id == 0);

    // Out-of-range cpu_id rejection
    std::uint32_t bad_slot = g_slot_allocator.allocate_one();
    std::int64_t oor1 = cc.create_core(cnt, encode_cptr(bad_slot, 12));
    std::int64_t oor2 = cc.create_core(9999U, encode_cptr(bad_slot, 12));
    g_slot_allocator.free(bad_slot);
    bool oor_ok = (oor1 == SYS_ERR_INVALID && oor2 == SYS_ERR_INVALID);

    // Enumerate all online cores and check unique APIC IDs + BSP flag
    std::uint32_t apic_ids[MAX_TEST_CPUS]{};
    bool info_ok = cnt_ok;
    for (std::uint32_t c = 0; c < cnt && info_ok; ++c) {
        auto core_res = cc.create_core(c);
        if (!core_res.is_ok()) {
            info_ok = false;
            break;
        }
        CpuCoreInfo info{};
        if (core_res.value().get_info(&info) != 0) {
            info_ok = false;
            break;
        }
        if (info.cpu_id != c || info.is_bsp() != (c == 0)) {
            info_ok = false;
            break;
        }
        apic_ids[c] = info.apic_id;
        for (std::uint32_t prev = 0; prev < c; ++prev) {
            if (apic_ids[prev] == info.apic_id) {
                info_ok = false;
                break;
            }
        }
    }

    // Rights attenuation on CpuControl
    bool cc_perm_ok = false;
    {
        std::uint32_t s_no_info   = g_slot_allocator.allocate_one();
        std::uint32_t s_no_create = g_slot_allocator.allocate_one();
        std::uint32_t s_no_dup    = g_slot_allocator.allocate_one();
        std::uint32_t s_out       = g_slot_allocator.allocate_one();

        std::uint32_t r_no_info = CapRights::for_cpu_control(
            SlotRights::ALL, CommRights::NONE, ObjectRights::CpuControl::CREATE_CORE).raw();
        std::uint32_t r_no_create = CapRights::for_cpu_control(
            SlotRights::ALL, CommRights::NONE, ObjectRights::CpuControl::READ_INFO).raw();
        std::uint32_t r_no_dup = CapRights::for_cpu_control(
            SlotRights::NONE, CommRights::NONE, ObjectRights::CpuControl::ALL).raw();

        bool derived = (cc.derive(encode_cptr(s_no_info, 12), r_no_info) == 0 &&
                        cc.derive(encode_cptr(s_no_create, 12), r_no_create) == 0 &&
                        cc.derive(encode_cptr(s_no_dup, 12), r_no_dup) == 0);
        auto h_no_info   = CpuControlHandle::own_root_slot(s_no_info);
        auto h_no_create = CpuControlHandle::own_root_slot(s_no_create);
        auto h_no_dup    = CpuControlHandle::own_root_slot(s_no_dup);

        std::uint32_t tmp_cnt = 0;
        cc_perm_ok = derived &&
                     h_no_info.get_cpu_count(&tmp_cnt) == SYS_ERR_PERM &&
                     h_no_create.create_core(0, encode_cptr(s_out, 12)) == SYS_ERR_PERM &&
                     h_no_dup.create_core(0, encode_cptr(s_out, 12)) == SYS_ERR_PERM;
        g_slot_allocator.free(s_out);
    }

    // Rights attenuation on CpuCore & invalid IRQ vectors
    bool core_perm_ok = false;
    bool vec_err_ok   = false;
    if (cnt_ok) {
        auto core_res = cc.create_core(0);
        if (core_res.is_ok()) {
            const auto& core = core_res.value();
            std::uint32_t s_no_info  = g_slot_allocator.allocate_one();
            std::uint32_t s_no_bind  = g_slot_allocator.allocate_one();
            std::uint32_t s_no_irq   = g_slot_allocator.allocate_one();
            std::uint32_t s_no_dup   = g_slot_allocator.allocate_one();
            std::uint32_t s_out      = g_slot_allocator.allocate_one();

            std::uint32_t r_no_info = CapRights::for_cpu_core(
                SlotRights::ALL, CommRights::NONE,
                ObjectRights::CpuCore::BIND_BASE_SCHED | ObjectRights::CpuCore::CREATE_IRQ).raw();
            std::uint32_t r_no_bind = CapRights::for_cpu_core(
                SlotRights::ALL, CommRights::NONE,
                ObjectRights::CpuCore::READ_INFO | ObjectRights::CpuCore::CREATE_IRQ).raw();
            std::uint32_t r_no_irq = CapRights::for_cpu_core(
                SlotRights::ALL, CommRights::NONE,
                ObjectRights::CpuCore::READ_INFO | ObjectRights::CpuCore::BIND_BASE_SCHED).raw();
            std::uint32_t r_no_dup = CapRights::for_cpu_core(
                SlotRights::NONE, CommRights::NONE, ObjectRights::CpuCore::ALL).raw();

            bool derived = (core.derive(encode_cptr(s_no_info, 12), r_no_info) == 0 &&
                            core.derive(encode_cptr(s_no_bind, 12), r_no_bind) == 0 &&
                            core.derive(encode_cptr(s_no_irq, 12), r_no_irq) == 0 &&
                            core.derive(encode_cptr(s_no_dup, 12), r_no_dup) == 0);
            auto h_no_info = CpuCoreHandle::own_root_slot(s_no_info);
            auto h_no_bind = CpuCoreHandle::own_root_slot(s_no_bind);
            auto h_no_irq  = CpuCoreHandle::own_root_slot(s_no_irq);
            auto h_no_dup  = CpuCoreHandle::own_root_slot(s_no_dup);

            CpuCoreInfo tmp_info{};
            core_perm_ok = derived &&
                           h_no_info.get_info(&tmp_info) == SYS_ERR_PERM &&
                           h_no_bind.bind_base_sched(CPTR_NULL) == SYS_ERR_PERM &&
                           h_no_irq.create_irq_handler(0xA0, encode_cptr(s_out, 12)) == SYS_ERR_PERM &&
                           h_no_dup.create_irq_handler(0xA0, encode_cptr(s_out, 12)) == SYS_ERR_PERM;

            vec_err_ok = core.create_irq_handler(0x00, encode_cptr(s_out, 12)) == SYS_ERR_INVALID &&
                         core.create_irq_handler(0x1F, encode_cptr(s_out, 12)) == SYS_ERR_INVALID &&
                         core.create_irq_handler(0xFF, encode_cptr(s_out, 12)) == SYS_ERR_INVALID;
            g_slot_allocator.free(s_out);
        }
    }

    TEST_REPORT("KTEST", "SMP [1/6] Core enumeration, APIC IDs, rights attenuation & vector guards",
                cnt_ok && oor_ok && info_ok && cc_perm_ok && core_perm_ok && vec_err_ok);
}

REGISTER_TEST_SUITE("smp/core_enum_and_rights", run_smp_core_enum_and_rights);

// ============================================================================
// Category 2: AP Parallel Execution & BLOCKED / ORPHANED Auto-Resume
// ============================================================================

struct ParallelBarrierCtx {
    std::atomic<std::uint32_t> ready_count{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done_count{0};
    std::atomic<std::uint64_t> total_incs{0};
    std::uint32_t target_cores{0};
    std::uint32_t iters_per_core{10000};
};

static void parallel_barrier_worker(void* arg) {
    auto* ctx = static_cast<ParallelBarrierCtx*>(arg);
    ctx->ready_count.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }
    for (std::uint32_t i = 0; i < ctx->iters_per_core; ++i) {
        ctx->total_incs.fetch_add(1, std::impl::memory_order_relaxed);
    }
    ctx->done_count.fetch_add(1, std::impl::memory_order_release);
}

struct BlockedResumeCtx {
    std::uint64_t recv_notif_cptr{CPTR_NULL};
    std::atomic<std::uint32_t> stage{0};
    std::atomic<std::int64_t> wait_rc{-1};
    std::atomic<std::uint64_t> received_mask{0};
};

static void blocked_resume_worker(void* arg) {
    auto* ctx = static_cast<BlockedResumeCtx*>(arg);
    ctx->stage.store(1, std::impl::memory_order_release);
    std::uint64_t lo = 0;
    std::int64_t rc = RecvNotificationHandle::borrow(ctx->recv_notif_cptr).wait(&lo);
    ctx->wait_rc.store(rc, std::impl::memory_order_release);
    ctx->received_mask.store(lo, std::impl::memory_order_release);
    ctx->stage.store(2, std::impl::memory_order_release);
}

struct OrphanCounterCtx {
    std::atomic<std::uint64_t> count_a{0};
    std::atomic<std::uint64_t> count_b{0};
};

static void orphan_worker_a(void* arg) {
    auto* ctx = static_cast<OrphanCounterCtx*>(arg);
    while (true) {
        ctx->count_a.fetch_add(1, std::impl::memory_order_relaxed);
        __asm__ volatile("pause" ::: "memory");
    }
}

static void orphan_worker_b(void* arg) {
    auto* ctx = static_cast<OrphanCounterCtx*>(arg);
    while (true) {
        ctx->count_b.fetch_add(1, std::impl::memory_order_relaxed);
        __asm__ volatile("pause" ::: "memory");
    }
}

static void run_smp_ap_parallel_and_autoresume() {
    std::uint32_t cnt = 0, bsp_id = 0;
    if (!query_online_cpus(cnt, bsp_id) || cnt < 2) {
        TEST_REPORT("KTEST", "SMP [2/6] AP parallel execution & BLOCKED/ORPHANED auto-resume (single-core skip)", true);
        return;
    }

    auto cc = CpuControlHandle::root();

    // 2a. Multi-core parallel barrier + atomic increment
    bool parallel_ok = false;
    {
        ParallelBarrierCtx ctx{};
        ctx.target_cores = cnt;
        CpuCoreHandle ap_cores[MAX_TEST_CPUS]{};
        SmpWorker workers[MAX_TEST_CPUS]{};
        bool setup_ok = true;
        for (std::uint32_t c = 1; c < cnt; ++c) {
            auto cr = cc.create_core(c);
            if (!cr.is_ok()) {
                setup_ok = false;
                break;
            }
            ap_cores[c] = std::move(cr.value());
            if (workers[c].prepare(stack_va_for(c)) != 0 ||
                workers[c].start(ap_cores[c], parallel_barrier_worker, &ctx) != 0) {
                setup_ok = false;
                break;
            }
        }
        if (setup_ok) {
            bool all_ready = wait_until([&] {
                return ctx.ready_count.load(std::impl::memory_order_acquire) == cnt - 1;
            });
            if (all_ready) {
                ctx.go.store(1, std::impl::memory_order_release);
                for (std::uint32_t i = 0; i < ctx.iters_per_core; ++i) {
                    ctx.total_incs.fetch_add(1, std::impl::memory_order_relaxed);
                }
                bool all_done = wait_until([&] {
                    return ctx.done_count.load(std::impl::memory_order_acquire) == cnt - 1;
                });
                parallel_ok = all_done &&
                              ctx.total_incs.load(std::impl::memory_order_acquire) ==
                                  static_cast<std::uint64_t>(cnt) * ctx.iters_per_core;
            }
        }
        for (std::uint32_t c = 1; c < cnt; ++c) {
            workers[c].destroy();
        }
    }

    // 2b. BLOCKED -> Signal auto-resume on AP 1
    bool blocked_ok = false;
    {
        auto core1_res = cc.create_core(1);
        auto recv_n = RecvNotificationHandle::create();
        std::uint32_t send_slot = g_slot_allocator.allocate_one();
        bool init_ok = core1_res.is_ok() && recv_n.is_valid() &&
                       recv_n.create_send_notification(encode_cptr(send_slot, 12)) == 0;
        auto send_n = SendNotificationHandle::own_root_slot(send_slot);
        BlockedResumeCtx ctx{};
        ctx.recv_notif_cptr = recv_n.cptr();
        SmpWorker w{};
        if (init_ok && w.prepare(stack_va_for(1)) == 0 &&
            w.start(core1_res.value(), blocked_resume_worker, &ctx) == 0) {
            bool entered = wait_until([&] { return ctx.stage.load(std::impl::memory_order_acquire) == 1; });
            spin_pause(100000);
            bool stayed_blocked = (ctx.stage.load(std::impl::memory_order_acquire) == 1);
            std::int64_t sig_rc = send_n.signal(0xBEEFULL);
            bool resumed = wait_until([&] { return ctx.stage.load(std::impl::memory_order_acquire) == 2; });
            blocked_ok = entered && stayed_blocked && sig_rc == 0 && resumed &&
                         ctx.wait_rc.load(std::impl::memory_order_acquire) == 0 &&
                         ctx.received_mask.load(std::impl::memory_order_acquire) == 0xBEEFULL;
        }
        w.destroy();
    }

    // 2c. ORPHANED -> TCB rebind auto-resume on AP 1
    bool orphan_ok = false;
    {
        auto core1_res = cc.create_core(1);
        OrphanCounterCtx ctx{};
        SmpWorker w_a{};
        TCBHandle tcb_b = TCBHandle::create();
        std::uint32_t stk_b_slot = sys_frame_alloc(CAP_RAM, 4);
        FrameHandle stk_b = FrameHandle::own_root_slot(stk_b_slot);
        constexpr std::uint64_t STK_B_VA = stack_va_for(10);
        constexpr std::uint64_t STK_B_TOP = STK_B_VA + 16384ULL;

        bool setup_ok = core1_res.is_ok() &&
                        w_a.prepare(stack_va_for(1)) == 0 &&
                        tcb_b.is_valid() && stk_b.is_valid() &&
                        sys_vspace_map_with_pagetables(CAP_SELF_VSPACE, CAP_RAM, stk_b_slot,
                                                       STK_B_VA, MapFrameFlags::WRITABLE, 16384) == 0 &&
                        tcb_b.set_cspace(CAP_SELF_CSPACE) == 0 &&
                        tcb_b.set_vspace(CAP_SELF_VSPACE) == 0;
        if (setup_ok) {
            auto* init_b = reinterpret_cast<std::uint64_t*>(STK_B_TOP - 16);
            init_b[0] = reinterpret_cast<std::uint64_t>(&orphan_worker_b);
            init_b[1] = reinterpret_cast<std::uint64_t>(&ctx);
            setup_ok = (tcb_b.set_context(reinterpret_cast<std::uint64_t>(&oz_smp_worker_trampoline),
                                          STK_B_TOP - 16) == 0);
        }
        if (setup_ok && w_a.start(core1_res.value(), orphan_worker_a, &ctx) == 0) {
            bool a_ran = wait_until([&] { return ctx.count_a.load(std::impl::memory_order_acquire) >= 100; });
            std::int64_t unbind_rc = w_a.tcb().bind_sched_node(CPTR_NULL);
            SchedNodeStateInfo st{};
            std::int64_t st_rc = w_a.sched().get_state(&st);
            std::uint64_t snap_a = ctx.count_a.load(std::impl::memory_order_acquire);
            spin_pause(100000);
            bool a_stopped = (ctx.count_a.load(std::impl::memory_order_acquire) == snap_a);

            std::int64_t rebind_rc = tcb_b.bind_sched_node(w_a.sched().cptr());
            bool b_ran = wait_until([&] { return ctx.count_b.load(std::impl::memory_order_acquire) >= 100; });

            orphan_ok = a_ran && unbind_rc == 0 && st_rc == 0 && !st.has_tcb &&
                        a_stopped && rebind_rc == 0 && b_ran;
        }
        (void)core1_res.value().unbind_base_sched();
        (void)CNodeHandle::root().revoke(stk_b.cptr());
        tcb_b.reset();
        stk_b.reset();
        w_a.destroy();
    }

    TEST_REPORT("KTEST", "SMP [2/6] AP parallel execution & BLOCKED/ORPHANED auto-resume",
                parallel_ok && blocked_ok && orphan_ok);
}

REGISTER_TEST_SUITE("smp/ap_parallel_and_autoresume", run_smp_ap_parallel_and_autoresume);

// ============================================================================
// Category 3: BaseDomain Exclusivity, Overwrite, Unbind & Revoke / Ram Reset
// ============================================================================

static void busy_inc_worker(void* arg) {
    auto* counter = static_cast<std::atomic<std::uint64_t>*>(arg);
    while (true) {
        counter->fetch_add(1, std::impl::memory_order_relaxed);
        __asm__ volatile("pause" ::: "memory");
    }
}

static void run_smp_base_sched_exclusivity_and_teardown() {
    std::uint32_t cnt = 0, bsp_id = 0;
    if (!query_online_cpus(cnt, bsp_id) || cnt < 2) {
        TEST_REPORT("KTEST", "SMP [3/6] BaseDomain exclusivity, overwrite, unbind & revoke/reset (single-core skip)", true);
        return;
    }

    auto cc = CpuControlHandle::root();
    auto core1_res = cc.create_core(1);
    auto other_core_res = cc.create_core((cnt >= 3) ? 2U : 0U);
    if (!core1_res.is_ok() || !other_core_res.is_ok()) {
        TEST_REPORT("KTEST", "SMP [3/6] BaseDomain exclusivity, overwrite, unbind & revoke/reset", false);
        return;
    }
    const auto& core1 = core1_res.value();
    const auto& other_core = other_core_res.value();

    std::atomic<std::uint64_t> counter_a{0};
    std::atomic<std::uint64_t> counter_b{0};
    SmpWorker w_a{};
    SmpWorker w_b{};
    bool setup_ok = (w_a.prepare(stack_va_for(1)) == 0 && w_b.prepare(stack_va_for(2)) == 0);

    bool excl_ok = false;
    bool unbind_ok = false;
    bool overwrite_ok = false;
    bool revoke_ok = false;

    if (setup_ok) {
        // Start A on AP 1
        bool started_a = (w_a.start(core1, busy_inc_worker, &counter_a) == 0);
        bool a_ran1 = started_a && wait_until([&] { return counter_a.load(std::impl::memory_order_acquire) >= 50; });

        // Exclusivity: same SchedNode rejected on another core and via switch_to
        std::int64_t busy_bind = other_core.bind_base_sched(w_a.sched().cptr());
        std::int64_t busy_sw   = SchedNodeHandle::borrow_root_slot(CAP_ROOT_SCHED_NODE)
                                     .switch_to(w_a.sched().cptr(), 10000);
        excl_ok = a_ran1 && busy_bind == SYS_ERR_BUSY && busy_sw == SYS_ERR_DEADLK;

        // (a) Explicit Unbind stops AP 1 immediately & resets infinite/remaining_us
        std::int64_t stop_rc = w_a.stop();
        std::uint64_t snap_a1 = counter_a.load(std::impl::memory_order_acquire);
        spin_pause(100000);
        SchedNodeStateInfo st_a{};
        std::int64_t st_a_rc = w_a.sched().get_state(&st_a);
        unbind_ok = stop_rc == 0 && st_a_rc == 0 && !st_a.is_infinite && st_a.remaining_us == 0 &&
                    counter_a.load(std::impl::memory_order_acquire) == snap_a1;

        // (b) Rebind A, then overwrite AP 1 with B -> A freezes immediately, B advances
        counter_a.store(0, std::impl::memory_order_release);
        bool restarted_a = (w_a.start(core1, busy_inc_worker, &counter_a) == 0) &&
                           wait_until([&] { return counter_a.load(std::impl::memory_order_acquire) >= 50; });
        std::int64_t ow_rc = w_b.start(core1, busy_inc_worker, &counter_b);
        std::uint64_t snap_a2 = counter_a.load(std::impl::memory_order_acquire);
        bool b_ran1 = (ow_rc == 0) && wait_until([&] { return counter_b.load(std::impl::memory_order_acquire) >= 50; });
        spin_pause(100000);
        overwrite_ok = restarted_a && ow_rc == 0 && b_ran1 &&
                       counter_a.load(std::impl::memory_order_acquire) == snap_a2;

        // (c) Revoke bound SchedNode B while running on AP 1 -> B freezes immediately
        std::int64_t rev_rc = CNodeHandle::root().revoke(w_b.sched().cptr());
        std::uint64_t snap_b = counter_b.load(std::impl::memory_order_acquire);
        spin_pause(100000);
        SchedNodeStateInfo st_b{};
        std::int64_t st_b_rc = w_b.sched().get_state(&st_b);
        revoke_ok = rev_rc == 0 && st_b_rc == 0 && !st_b.is_infinite && st_b.remaining_us == 0 &&
                    counter_b.load(std::impl::memory_order_acquire) == snap_b;
    }
    w_a.destroy();
    w_b.destroy();

    // (d) RamObject::Reset while worker C runs on AP 1
    bool ram_reset_ok = false;
    {
        auto sub_ram_res = RamHandle::root_ram().slice(16);
        std::atomic<std::uint64_t> counter_c{0};
        constexpr std::uint64_t STK_C_VA = stack_va_for(12);
        // Pre-populate intermediate PT pages from CAP_RAM so g_pt_cache never holds a sub_ram PT
        std::uint32_t pt_ok = sys_ensure_intermediate_pt(CAP_SELF_VSPACE, CAP_RAM, STK_C_VA, 1);
        SmpWorker w_c{};
        if (sub_ram_res.is_ok() && pt_ok != static_cast<std::uint32_t>(-1)) {
            if (w_c.prepare(STK_C_VA, 4, sub_ram_res.value().root_slot()) == 0 &&
                w_c.start(core1, busy_inc_worker, &counter_c) == 0) {
                bool c_ran = wait_until([&] { return counter_c.load(std::impl::memory_order_acquire) >= 50; });
                std::int64_t rst_rc = sub_ram_res.value().reset_ram();
                std::uint64_t snap_c = counter_c.load(std::impl::memory_order_acquire);
                spin_pause(100000);
                ram_reset_ok = c_ran && rst_rc == 0 &&
                               counter_c.load(std::impl::memory_order_acquire) == snap_c;
            }
        }
        w_c.destroy();
    }

    TEST_REPORT("KTEST", "SMP [3/6] BaseDomain exclusivity, overwrite, unbind & revoke/reset",
                setup_ok && excl_ok && unbind_ok && overwrite_ok && revoke_ok && ram_reset_ok);
}

REGISTER_TEST_SUITE("smp/base_sched_exclusivity_and_teardown", run_smp_base_sched_exclusivity_and_teardown);

// ============================================================================
// Category 4: Per-CPU IRQHandler Delivery, IRQ SchedNode & CpuCore::Revoke
// ============================================================================

struct IrqWorkerCtx {
    std::uint64_t irq_cptr{CPTR_NULL};
    std::uint64_t notif_cptr{CPTR_NULL};
    std::atomic<std::uint32_t> count{0};
};

static void percpu_irq_worker(void* arg) {
    auto* ctx = static_cast<IrqWorkerCtx*>(arg);
    auto irq = IRQHandler::borrow(ctx->irq_cptr);
    auto notif = RecvNotificationHandle::borrow(ctx->notif_cptr);
    while (true) {
        ctx->count.fetch_add(1, std::impl::memory_order_release);
        (void)irq.ack();
        std::uint64_t lo = 0;
        if (notif.wait(&lo) != 0) {
            return;
        }
    }
}

static bool find_first_msi_device(std::uint32_t& out_grp, std::uint32_t& out_dev) {
    out_grp = INVALID_CAP_ID;
    out_dev = INVALID_CAP_ID;
    std::uint32_t gcnt = 0;
    if (sys_device_control_get_group_count(CAP_DEVICE_CONTROL, &gcnt) != 0) {
        return false;
    }
    for (std::uint32_t g = 0; g < gcnt; ++g) {
        std::uint32_t dcnt = 0;
        if (sys_device_control_get_group_device_count(CAP_DEVICE_CONTROL, g, &dcnt) != 0) continue;
        for (std::uint32_t i = 0; i < dcnt; ++i) {
            std::uint32_t sbdf = 0, vid_did = 0, cls = 0;
            if (sys_device_control_get_group_device_info(CAP_DEVICE_CONTROL, g, i, &sbdf, &vid_did, &cls) != 0) {
                continue;
            }
            std::uint32_t grp = g_slot_allocator.allocate_one();
            std::uint32_t dev = g_slot_allocator.allocate_one();
            if (sys_device_control_create_group(CAP_DEVICE_CONTROL, g, CAP_SELF_CSPACE, grp) == 0 &&
                sys_iommu_group_create_device(grp, sbdf, CAP_SELF_CSPACE, dev) == 0) {
                out_grp = grp;
                out_dev = dev;
                return true;
            }
            sys_cap_delete(dev);
            sys_cap_delete(grp);
            g_slot_allocator.free(dev);
            g_slot_allocator.free(grp);
        }
    }
    return false;
}

static void run_smp_percpu_irq_and_revoke() {
    std::uint32_t cnt = 0, bsp_id = 0;
    if (!query_online_cpus(cnt, bsp_id)) {
        TEST_REPORT("KTEST", "SMP [4/6] Per-CPU IRQHandler delivery & CpuCore::Revoke cascade", false);
        return;
    }

    auto cc = CpuControlHandle::root();
    auto dc = DeviceControlHandle::root();

    // 4a. Same vector (0xA0) isolated independently across all online CPUs
    bool iso_ok = true;
    if (cnt >= 2) {
        CpuCoreHandle cores[MAX_TEST_CPUS]{};
        IRQHandler irqs[MAX_TEST_CPUS]{};
        RecvNotificationHandle recv_n[MAX_TEST_CPUS]{};
        SendNotificationHandle send_n[MAX_TEST_CPUS]{};
        bool setup_ok = true;
        for (std::uint32_t c = 0; c < cnt; ++c) {
            auto cr = cc.create_core(c);
            if (!cr.is_ok()) {
                setup_ok = false;
                break;
            }
            cores[c] = std::move(cr.value());
            auto ir = cores[c].create_irq_handler(0xA0);
            if (!ir.is_ok()) {
                setup_ok = false;
                break;
            }
            irqs[c] = std::move(ir.value());
            recv_n[c] = RecvNotificationHandle::create();
            std::uint32_t s_slot = g_slot_allocator.allocate_one();
            if (!recv_n[c].is_valid() ||
                recv_n[c].create_send_notification(encode_cptr(s_slot, 12)) != 0) {
                g_slot_allocator.free(s_slot);
                setup_ok = false;
                break;
            }
            send_n[c] = SendNotificationHandle::own_root_slot(s_slot);
            std::uint64_t badge = 0x100ULL << c;
            if (irqs[c].set_notification(send_n[c].cptr(), badge) != 0 ||
                irqs[c].configure_budget(50000, 0) != 0 ||
                irqs[c].ack() != 0) {
                setup_ok = false;
                break;
            }
        }
        iso_ok = setup_ok;
        for (std::uint32_t target = 0; target < cnt && iso_ok; ++target) {
            if (irqs[target].trigger() != 0) {
                iso_ok = false;
                break;
            }
            std::uint64_t got = 0;
            bool arrived = wait_until([&] { return recv_n[target].poll(&got) == 0; });
            if (!arrived || got != (0x100ULL << target)) {
                iso_ok = false;
                break;
            }
            for (std::uint32_t other = 0; other < cnt; ++other) {
                if (other == target) continue;
                std::uint64_t stray = 0;
                if (recv_n[other].poll(&stray) != SYS_ERR_WOULDBLOCK) {
                    iso_ok = false;
                    break;
                }
            }
            (void)irqs[target].ack();
        }
        for (std::uint32_t c = 0; c < cnt; ++c) {
            if (irqs[c].is_valid()) {
                (void)irqs[c].set_notification(CPTR_NULL, 0);
                (void)irqs[c].configure_budget(0, 0);
            }
        }
    }

    // 4b. IRQ SchedNode immediate dispatch on AP 1 (both idle and preempting a base worker)
    bool irq_sched_ok = true;
    if (cnt >= 2) {
        auto core1_res = cc.create_core(1);
        auto irq_res = core1_res.is_ok() ? core1_res.value().create_irq_handler(0xA1)
                                         : Result<IRQHandler>(OzError::InvalidCptr);
        auto recv_n = RecvNotificationHandle::create();
        std::uint32_t s_slot = g_slot_allocator.allocate_one();
        bool n_ok = recv_n.is_valid() && recv_n.create_send_notification(encode_cptr(s_slot, 12)) == 0;
        auto send_n = SendNotificationHandle::own_root_slot(s_slot);

        SmpWorker irq_w{};
        SmpWorker base_w{};
        IrqWorkerCtx irq_ctx{};
        std::atomic<std::uint64_t> base_cnt{0};

        bool setup_ok = core1_res.is_ok() && irq_res.is_ok() && n_ok &&
                        irq_w.prepare(stack_va_for(14)) == 0 &&
                        base_w.prepare(stack_va_for(15)) == 0;
        if (setup_ok) {
            const auto& irq = irq_res.value();
            irq_ctx.irq_cptr   = irq.cptr();
            irq_ctx.notif_cptr = recv_n.cptr();
            std::uint64_t top = irq_w.stack_top();
            auto* init_f = reinterpret_cast<std::uint64_t*>(top - 16);
            init_f[0] = reinterpret_cast<std::uint64_t>(&percpu_irq_worker);
            init_f[1] = reinterpret_cast<std::uint64_t>(&irq_ctx);
            setup_ok = irq_w.tcb().set_context(reinterpret_cast<std::uint64_t>(&oz_smp_worker_trampoline),
                                               top - 16) == 0 &&
                       irq.set_notification(send_n.cptr(), 0x1ULL) == 0 &&
                       irq.bind_sched_node(irq_w.sched().cptr()) == 0 &&
                       irq.configure_budget(100000, 0) == 0 &&
                       irq.ack() == 0;
        }
        if (setup_ok) {
            const auto& irq = irq_res.value();
            // Trigger 1: AP 1 idle
            bool t1 = (irq.trigger() == 0) &&
                      wait_until([&] { return irq_ctx.count.load(std::impl::memory_order_acquire) >= 1; });
            // Trigger 2: AP 1 busy running base worker
            bool base_started = (base_w.start(core1_res.value(), busy_inc_worker, &base_cnt) == 0) &&
                                wait_until([&] { return base_cnt.load(std::impl::memory_order_acquire) >= 50; });
            bool t2 = base_started && (irq.trigger() == 0) &&
                      wait_until([&] { return irq_ctx.count.load(std::impl::memory_order_acquire) >= 2; });
            std::uint64_t b_snap = base_cnt.load(std::impl::memory_order_acquire);
            bool base_resumed = wait_until([&] { return base_cnt.load(std::impl::memory_order_acquire) > b_snap; });
            irq_sched_ok = t1 && t2 && base_resumed;

            (void)irq.bind_sched_node(CPTR_NULL);
            (void)irq.set_notification(CPTR_NULL, 0);
            (void)irq.configure_budget(0, 0);
        } else {
            irq_sched_ok = false;
        }
        base_w.destroy();
        irq_w.destroy();
    }

    // 4c. CpuCore::Revoke cascades to derived IRQHandler Caps & BoundLegacyIrq / BoundDeviceIrq
    bool revoke_ok = false;
    {
        std::uint32_t target_cpu = (cnt >= 2) ? 1U : 0U;
        auto core_res = cc.create_core(target_cpu);
        if (core_res.is_ok()) {
            const auto& core_tmp = core_res.value();
            auto irq_leg_res = core_tmp.create_irq_handler(0xA2);
            bool leg_bound = irq_leg_res.is_ok() &&
                             dc.configure_legacy_irq(5, LegacyIrqFlags::USE_MADT_DEFAULT,
                                                     irq_leg_res.value().cptr()) == 0;

            std::uint32_t grp_slot = INVALID_CAP_ID, dev_slot = INVALID_CAP_ID;
            bool has_dev = find_first_msi_device(grp_slot, dev_slot);
            IRQHandler irq_msi{};
            bool msi_bound = false;
            if (has_dev) {
                auto msi_res = core_tmp.create_irq_handler(0xA3);
                if (msi_res.is_ok()) {
                    irq_msi = std::move(msi_res.value());
                    msi_bound = (DeviceHandle::borrow_root_slot(dev_slot).configure_msi(0, irq_msi.cptr()) == 0);
                }
            }

            std::uint64_t leg_cptr = irq_leg_res.is_ok() ? irq_leg_res.value().cptr() : CPTR_NULL;
            std::uint64_t msi_cptr = irq_msi.is_valid() ? irq_msi.cptr() : CPTR_NULL;

            std::int64_t rev_rc = CNodeHandle::root().revoke(core_tmp.cptr());
            bool leg_nulled = leg_bound && is_slot_null(leg_cptr);
            bool msi_nulled = !msi_bound || is_slot_null(msi_cptr);

            // Re-acquiring and binding proves BoundLegacyIrq / BoundDeviceIrq released hw_mask_owner
            auto irq_leg2 = core_tmp.create_irq_handler(0xA2);
            bool leg_rebind_ok = irq_leg2.is_ok() &&
                                 dc.configure_legacy_irq(10, LegacyIrqFlags::USE_MADT_DEFAULT,
                                                         irq_leg2.value().cptr()) == 0;
            if (leg_rebind_ok) {
                (void)dc.configure_legacy_irq(10, 0, CPTR_NULL);
            }

            bool msi_rebind_ok = true;
            if (msi_bound) {
                auto irq_msi2 = core_tmp.create_irq_handler(0xA3);
                msi_rebind_ok = irq_msi2.is_ok() &&
                                dc.configure_legacy_irq(5, LegacyIrqFlags::USE_MADT_DEFAULT,
                                                        irq_msi2.value().cptr()) == 0;
                if (msi_rebind_ok) {
                    (void)dc.configure_legacy_irq(5, 0, CPTR_NULL);
                }
            }

            if (has_dev) {
                sys_cap_delete(dev_slot);
                sys_cap_delete(grp_slot);
                g_slot_allocator.free(dev_slot);
                g_slot_allocator.free(grp_slot);
            }

            revoke_ok = leg_bound && rev_rc == 0 && leg_nulled && msi_nulled &&
                        leg_rebind_ok && msi_rebind_ok;
        }
    }

    TEST_REPORT("KTEST", "SMP [4/6] Per-CPU IRQHandler delivery, IRQ SchedNode & CpuCore::Revoke cascade",
                iso_ok && irq_sched_ok && revoke_ok);
}

REGISTER_TEST_SUITE("smp/percpu_irq_and_revoke", run_smp_percpu_irq_and_revoke);

// ============================================================================
// Category 5: Legacy IOAPIC GSI Bind, Unbind, Conflict & Validation
// ============================================================================

static void run_smp_legacy_ioapic_gsi() {
    std::uint32_t cnt = 0, bsp_id = 0;
    if (!query_online_cpus(cnt, bsp_id)) {
        TEST_REPORT("KTEST", "SMP [5/6] Legacy IOAPIC GSI info, bind/unbind & conflict checks", false);
        return;
    }

    auto cc = CpuControlHandle::root();
    auto dc = DeviceControlHandle::root();

    LegacyIrqInfo info{};
    bool info_ok = (dc.get_legacy_irq_info(&info) == 0 &&
                    info.ioapic_count >= 1 &&
                    info.max_gsi_exclusive >= 16);

    bool invalid_ok = (dc.configure_legacy_irq(info.max_gsi_exclusive, 0, CPTR_NULL) == SYS_ERR_INVALID &&
                       dc.configure_legacy_irq(0xFFFFU, 0, CPTR_NULL) == SYS_ERR_INVALID &&
                       dc.configure_legacy_irq(5, 1ULL << 60, CPTR_NULL) == SYS_ERR_INVALID);

    // Rights attenuation checks
    bool perm_ok = false;
    {
        std::uint32_t s_no_enum = g_slot_allocator.allocate_one();
        std::uint32_t s_no_cfg  = g_slot_allocator.allocate_one();
        std::uint32_t r_no_enum = CapRights::for_device_control(
            SlotRights::ALL, CommRights::NONE, ObjectRights::DeviceControl::CONFIGURE_LEGACY_IRQ).raw();
        std::uint32_t r_no_cfg = CapRights::for_device_control(
            SlotRights::ALL, CommRights::NONE, ObjectRights::DeviceControl::ENUMERATE).raw();
        bool derived = (dc.derive(encode_cptr(s_no_enum, 12), r_no_enum) == 0 &&
                        dc.derive(encode_cptr(s_no_cfg, 12), r_no_cfg) == 0);
        auto h_no_enum = DeviceControlHandle::own_root_slot(s_no_enum);
        auto h_no_cfg  = DeviceControlHandle::own_root_slot(s_no_cfg);

        auto core0 = cc.create_core(0);
        auto irq0  = core0.is_ok() ? core0.value().create_irq_handler(0xA4)
                                   : Result<IRQHandler>(OzError::InvalidCptr);
        std::uint32_t s_irq_nobind = g_slot_allocator.allocate_one();
        bool irq_drv = irq0.is_ok() &&
                       irq0.value().derive(encode_cptr(s_irq_nobind, 12),
                                           CapRights::for_irq_handler(
                                               SlotRights::ALL, CommRights::NONE,
                                               ObjectRights::IRQHandler::ACK).raw()) == 0;
        auto h_irq_nobind = IRQHandler::own_root_slot(s_irq_nobind);

        LegacyIrqInfo dummy{};
        perm_ok = derived && irq_drv &&
                  h_no_enum.get_legacy_irq_info(&dummy) == SYS_ERR_PERM &&
                  h_no_cfg.configure_legacy_irq(5, 0, CPTR_NULL) == SYS_ERR_PERM &&
                  dc.configure_legacy_irq(5, LegacyIrqFlags::USE_MADT_DEFAULT, h_irq_nobind.cptr()) == SYS_ERR_PERM;
    }

    // Bind, conflict (SYS_ERR_BUSY), rebind flags, handoff to another core's IRQHandler, unbind
    bool bind_ok = false;
    {
        auto core_a = cc.create_core(0);
        auto core_b = cc.create_core((cnt >= 2) ? 1U : 0U);
        auto irq_a = core_a.is_ok() ? core_a.value().create_irq_handler(0xA5)
                                    : Result<IRQHandler>(OzError::InvalidCptr);
        auto irq_b = core_b.is_ok() ? core_b.value().create_irq_handler(0xA6)
                                    : Result<IRQHandler>(OzError::InvalidCptr);
        if (irq_a.is_ok() && irq_b.is_ok()) {
            const auto& ha = irq_a.value();
            const auto& hb = irq_b.value();
            std::int64_t b1     = dc.configure_legacy_irq(5, LegacyIrqFlags::USE_MADT_DEFAULT, ha.cptr());
            std::int64_t busy   = dc.configure_legacy_irq(10, LegacyIrqFlags::USE_MADT_DEFAULT, ha.cptr());
            std::int64_t re_flg = dc.configure_legacy_irq(5, LegacyIrqFlags::LEVEL | LegacyIrqFlags::ACTIVE_LOW, ha.cptr());
            std::int64_t hand   = dc.configure_legacy_irq(5, LegacyIrqFlags::USE_MADT_DEFAULT, hb.cptr());
            std::int64_t b2     = dc.configure_legacy_irq(10, LegacyIrqFlags::USE_MADT_DEFAULT, ha.cptr());
            std::int64_t u5     = dc.configure_legacy_irq(5, 0, CPTR_NULL);
            std::int64_t u10    = dc.configure_legacy_irq(10, 0, CPTR_NULL);
            bind_ok = (b1 == 0 && busy == SYS_ERR_BUSY && re_flg == 0 &&
                       hand == 0 && b2 == 0 && u5 == 0 && u10 == 0);
        }
    }

    TEST_REPORT("KTEST", "SMP [5/6] Legacy IOAPIC GSI info, bind/unbind & conflict checks",
                info_ok && invalid_ok && perm_ok && bind_ok);
}

REGISTER_TEST_SUITE("smp/legacy_ioapic_gsi", run_smp_legacy_ioapic_gsi);

// ============================================================================
// Category 6: Multicore Syscall Contention Stress
// ============================================================================

struct IpcStressCtx {
    std::uint64_t recv_ep_cptr{CPTR_NULL};
    std::uint64_t client_ep_cptrs[MAX_TEST_CPUS]{};
    std::atomic<std::uint32_t> ready{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> clients_done{0};
    std::atomic<std::uint32_t> errors{0};
    std::uint32_t total_clients{0};
    std::uint32_t calls_per_client{200};
};

struct IpcClientArg {
    IpcStressCtx* ctx{nullptr};
    std::uint32_t id{0};
};

static void ipc_stress_server(void* arg) {
    auto* ctx = static_cast<IpcStressCtx*>(arg);
    auto ep = EndpointHandle::borrow(ctx->recv_ep_cptr);
    std::uint32_t total = ctx->total_clients * ctx->calls_per_client;
    auto r = ep.recv();
    for (std::uint32_t i = 0; i < total; ++i) {
        if (r.code != 0) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            r = ep.recv();
            continue;
        }
        std::uint64_t reply_val = r.rsi ^ 0x5A5A0000ULL ^ r.badge;
        if (i + 1 < total) {
            r = ep.reply_recv(reply_val);
        } else {
            (void)ep.reply(reply_val);
        }
    }
}

static void run_ipc_client_loop(IpcStressCtx* ctx, std::uint32_t id) {
    auto ep = EndpointHandle::borrow(ctx->client_ep_cptrs[id]);
    std::uint64_t expected_badge = 0x1000ULL + id;
    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }
    for (std::uint32_t i = 0; i < ctx->calls_per_client; ++i) {
        std::uint64_t val = (static_cast<std::uint64_t>(id) << 32) | i;
        auto res = ep.call(val);
        std::uint64_t expected = val ^ 0x5A5A0000ULL ^ expected_badge;
        if (res.code != 0 || res.rsi != expected) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
    }
    ctx->clients_done.fetch_add(1, std::impl::memory_order_release);
}

static void ipc_stress_client_worker(void* arg) {
    auto* ca = static_cast<IpcClientArg*>(arg);
    run_ipc_client_loop(ca->ctx, ca->id);
}

struct CNodeStressCtx {
    std::uint64_t src_cptr{CPTR_NULL};
    CoreSlotRange* ranges[MAX_TEST_CPUS]{};
    std::atomic<std::uint32_t> ready{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done{0};
    std::atomic<std::uint32_t> errors{0};
    std::uint32_t iters{200};
};

struct CoreLoopArg {
    void* ctx{nullptr};
    std::uint32_t core_idx{0};
};

static void run_cnode_stress_loop(CNodeStressCtx* ctx, std::uint32_t core_idx) {
    auto root = CNodeHandle::root();
    const CoreSlotRange& r = *ctx->ranges[core_idx];
    std::uint64_t s0 = r.cptr(0);
    std::uint64_t s1 = r.cptr(1);
    std::uint64_t s2 = r.cptr(2);
    std::uint32_t all_r = CapRights::ALL.raw();

    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }
    for (std::uint32_t i = 0; i < ctx->iters; ++i) {
        if (root.copy(s0, ctx->src_cptr, all_r) != 0 ||
            root.derive_slot(s0, s1, all_r) != 0 ||
            root.copy(s2, s1, all_r) != 0 ||
            root.revoke(s0) != 0 ||
            root.delete_slot(s0) != 0) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            (void)root.revoke(s0);
            (void)root.delete_slot(s2);
            (void)root.delete_slot(s1);
            (void)root.delete_slot(s0);
        }
    }
    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

static void cnode_stress_worker(void* arg) {
    auto* ca = static_cast<CoreLoopArg*>(arg);
    run_cnode_stress_loop(static_cast<CNodeStressCtx*>(ca->ctx), ca->core_idx);
}

struct PtStressCtx {
    std::uint64_t pt_cptr{CPTR_NULL};
    std::uint64_t frame_a[MAX_TEST_CPUS]{};
    std::uint64_t frame_b[MAX_TEST_CPUS]{};
    std::uint64_t canary_a[MAX_TEST_CPUS]{};
    std::uint64_t canary_b[MAX_TEST_CPUS]{};
    std::atomic<std::uint32_t> ready{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done{0};
    std::atomic<std::uint32_t> errors{0};
    std::uint32_t iters{150};
};

static void run_pt_stress_loop(PtStressCtx* ctx, std::uint32_t core_idx) {
    auto pt = PageTableHandle::borrow(ctx->pt_cptr);
    auto* page_va = reinterpret_cast<volatile std::uint64_t*>(
        PT_STRESS_BASE_VA + static_cast<std::uint64_t>(core_idx) * 4096ULL);
    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }
    for (std::uint32_t i = 0; i < ctx->iters; ++i) {
        if (pt.map_frame(core_idx, ctx->frame_a[core_idx], MapFrameFlags::WRITABLE) != 0) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            continue;
        }
        if (*page_va != ctx->canary_a[core_idx]) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
        if (pt.unmap(core_idx) != 0) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
        if (pt.map_frame(core_idx, ctx->frame_b[core_idx], MapFrameFlags::WRITABLE) != 0) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            continue;
        }
        if (*page_va != ctx->canary_b[core_idx]) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
        if (pt.unmap(core_idx) != 0) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
    }
    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

static void pt_stress_worker(void* arg) {
    auto* ca = static_cast<CoreLoopArg*>(arg);
    run_pt_stress_loop(static_cast<PtStressCtx*>(ca->ctx), ca->core_idx);
}

struct RamResetStressCtx {
    std::uint64_t ram_cptr{CPTR_NULL};
    CoreSlotRange* ranges[MAX_TEST_CPUS]{};
    std::atomic<std::uint32_t> ready{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done{0};
    std::atomic<std::uint32_t> errors{0};
    std::uint32_t iters{150};
};

static void run_ram_resetter_loop(RamResetStressCtx* ctx) {
    auto ram = RamHandle::borrow(ctx->ram_cptr);
    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }
    for (std::uint32_t i = 0; i < ctx->iters; ++i) {
        std::int64_t rc = ram.reset_ram();
        if (rc != 0 && rc != SYS_ERR_BUSY) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
    }
    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

static void run_ram_retyper_loop(RamResetStressCtx* ctx, std::uint32_t core_idx) {
    auto ram = RamHandle::borrow(ctx->ram_cptr);
    auto root = CNodeHandle::root();
    std::uint64_t dest = ctx->ranges[core_idx]->cptr(0);
    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }
    for (std::uint32_t i = 0; i < ctx->iters; ++i) {
        std::int64_t rc = ram.retype(CapType::RecvNotification, 0, dest);
        if (rc != 0 && rc != SYS_ERR_BUSY && rc != SYS_ERR_NO_MEMORY &&
            rc != SYS_ERR_SLOT_OCCUPIED) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
        std::int64_t drc = root.delete_slot(dest);
        if (drc != 0 && drc != SYS_ERR_INVALID) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
    }
    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

static void ram_resetter_worker(void* arg) {
    auto* ca = static_cast<CoreLoopArg*>(arg);
    run_ram_resetter_loop(static_cast<RamResetStressCtx*>(ca->ctx));
}

static void ram_retyper_worker(void* arg) {
    auto* ca = static_cast<CoreLoopArg*>(arg);
    run_ram_retyper_loop(static_cast<RamResetStressCtx*>(ca->ctx), ca->core_idx);
}

static void run_smp_multicore_syscall_stress() {
    std::uint32_t cnt = 0, bsp_id = 0;
    if (!query_online_cpus(cnt, bsp_id) || cnt < 2) {
        TEST_REPORT("KTEST", "SMP [6/6] Multicore syscall stress (single-core skip)", true);
        return;
    }

    auto cc = CpuControlHandle::root();
    CpuCoreHandle ap_cores[MAX_TEST_CPUS]{};
    bool cores_ok = true;
    for (std::uint32_t c = 1; c < cnt; ++c) {
        auto cr = cc.create_core(c);
        if (!cr.is_ok()) {
            cores_ok = false;
            break;
        }
        ap_cores[c] = std::move(cr.value());
    }
    TEST_ASSERT("KTEST", "SMP [6/6] Acquire AP CpuCore handles", cores_ok);

    // 6a. Endpoint Call / ReplyRecv across all cores (AP 1 = server, BSP + AP 2..cnt-1 = clients)
    bool ipc_ok = false;
    {
        std::uint32_t base_send = 0, recv_ep = 0;
        bool ep_ok = sys_endpoint_create(CAP_RAM, &base_send, &recv_ep);
        EndpointHandle base_s = EndpointHandle::own_root_slot(base_send);
        EndpointHandle srv_r  = EndpointHandle::own_root_slot(recv_ep);
        EndpointHandle cli_eps[MAX_TEST_CPUS]{};
        IpcStressCtx ctx{};
        ctx.recv_ep_cptr  = srv_r.cptr();
        ctx.total_clients = cnt - 1;
        IpcClientArg cargs[MAX_TEST_CPUS]{};
        SmpWorker workers[MAX_TEST_CPUS]{};

        bool setup_ok = ep_ok;
        for (std::uint32_t id = 0; id < ctx.total_clients && setup_ok; ++id) {
            std::uint32_t m_slot = sys_cap_mint(base_s.root_slot(), CapRights::ALL.raw(), 0x1000ULL + id);
            if (m_slot == INVALID_CAP_ID) {
                setup_ok = false;
                break;
            }
            cli_eps[id] = EndpointHandle::own_root_slot(m_slot);
            ctx.client_ep_cptrs[id] = cli_eps[id].cptr();
            cargs[id] = {&ctx, id};
        }
        if (setup_ok) {
            setup_ok = (workers[1].prepare(stack_va_for(1)) == 0 &&
                        workers[1].start(ap_cores[1], ipc_stress_server, &ctx) == 0);
            for (std::uint32_t c = 2; c < cnt && setup_ok; ++c) {
                std::uint32_t cid = c - 1;
                setup_ok = (workers[c].prepare(stack_va_for(c)) == 0 &&
                            workers[c].start(ap_cores[c], ipc_stress_client_worker, &cargs[cid]) == 0);
            }
        }
        if (setup_ok) {
            bool ready_ok = wait_until([&] {
                return ctx.ready.load(std::impl::memory_order_acquire) == ctx.total_clients - 1;
            });
            ctx.go.store(1, std::impl::memory_order_release);
            // BSP acts as client 0
            run_ipc_client_loop(&ctx, 0);
            bool done_ok = wait_until([&] {
                return ctx.clients_done.load(std::impl::memory_order_acquire) == ctx.total_clients;
            });
            ipc_ok = ready_ok && done_ok && ctx.errors.load(std::impl::memory_order_acquire) == 0;
        }
        for (std::uint32_t c = 1; c < cnt; ++c) {
            workers[c].destroy();
        }
    }
    TEST_REPORT("KTEST", "SMP [6a/6] Multicore Endpoint Call/ReplyRecv stress", ipc_ok);

    // 6b. CNode Copy / Derive / Delete / Revoke across all cores
    bool cnode_ok = false;
    {
        auto src_n = RecvNotificationHandle::create();
        CoreSlotRange ranges[MAX_TEST_CPUS]{};
        CoreLoopArg args[MAX_TEST_CPUS]{};
        SmpWorker workers[MAX_TEST_CPUS]{};
        CNodeStressCtx ctx{};
        ctx.src_cptr = src_n.cptr();

        bool setup_ok = src_n.is_valid();
        for (std::uint32_t c = 0; c < cnt && setup_ok; ++c) {
            setup_ok = ranges[c].allocate(4);
            ctx.ranges[c] = &ranges[c];
            args[c] = {&ctx, c};
        }
        for (std::uint32_t c = 1; c < cnt && setup_ok; ++c) {
            setup_ok = (workers[c].prepare(stack_va_for(c)) == 0 &&
                        workers[c].start(ap_cores[c], cnode_stress_worker, &args[c]) == 0);
        }
        if (setup_ok) {
            bool ready_ok = wait_until([&] {
                return ctx.ready.load(std::impl::memory_order_acquire) == cnt - 1;
            });
            ctx.go.store(1, std::impl::memory_order_release);
            run_cnode_stress_loop(&ctx, 0);
            bool done_ok = wait_until([&] {
                return ctx.done.load(std::impl::memory_order_acquire) == cnt;
            });
            cnode_ok = ready_ok && done_ok && ctx.errors.load(std::impl::memory_order_acquire) == 0;
        }
        for (std::uint32_t c = 1; c < cnt; ++c) {
            workers[c].destroy();
        }
    }
    TEST_REPORT("KTEST", "SMP [6b/6] Multicore CNode Copy/Derive/Delete/Revoke stress", cnode_ok);

    // 6c. PageTable Map / Unmap + cross-core TLB shootdown verification
    bool pt_ok = false;
    {
        std::uint32_t l1_slot = sys_ensure_intermediate_pt(CAP_SELF_VSPACE, CAP_RAM, PT_STRESS_BASE_VA, 1);
        PtStressCtx ctx{};
        ctx.pt_cptr = encode_cptr(l1_slot, 12);
        FrameHandle fa[MAX_TEST_CPUS]{};
        FrameHandle fb[MAX_TEST_CPUS]{};
        CoreLoopArg args[MAX_TEST_CPUS]{};
        SmpWorker workers[MAX_TEST_CPUS]{};

        bool setup_ok = (l1_slot != static_cast<std::uint32_t>(-1));
        for (std::uint32_t c = 0; c < cnt && setup_ok; ++c) {
            std::uint32_t sa = sys_frame_alloc(CAP_RAM, 1);
            std::uint32_t sb = sys_frame_alloc(CAP_RAM, 1);
            if (sa == INVALID_CAP_ID || sb == INVALID_CAP_ID) {
                setup_ok = false;
                break;
            }
            fa[c] = FrameHandle::own_root_slot(sa);
            fb[c] = FrameHandle::own_root_slot(sb);
            ctx.frame_a[c]  = fa[c].cptr();
            ctx.frame_b[c]  = fb[c].cptr();
            ctx.canary_a[c] = 0xAAAA000000000000ULL | c;
            ctx.canary_b[c] = 0xBBBB000000000000ULL | c;
            args[c] = {&ctx, c};

            auto pt = PageTableHandle::borrow(ctx.pt_cptr);
            auto* page_va = reinterpret_cast<volatile std::uint64_t*>(
                PT_STRESS_BASE_VA + static_cast<std::uint64_t>(c) * 4096ULL);
            if (pt.map_frame(c, ctx.frame_a[c], MapFrameFlags::WRITABLE) != 0) {
                setup_ok = false;
                break;
            }
            *page_va = ctx.canary_a[c];
            (void)pt.unmap(c);
            if (pt.map_frame(c, ctx.frame_b[c], MapFrameFlags::WRITABLE) != 0) {
                setup_ok = false;
                break;
            }
            *page_va = ctx.canary_b[c];
            (void)pt.unmap(c);
        }
        for (std::uint32_t c = 1; c < cnt && setup_ok; ++c) {
            setup_ok = (workers[c].prepare(stack_va_for(c)) == 0 &&
                        workers[c].start(ap_cores[c], pt_stress_worker, &args[c]) == 0);
        }
        if (setup_ok) {
            bool ready_ok = wait_until([&] {
                return ctx.ready.load(std::impl::memory_order_acquire) == cnt - 1;
            });
            ctx.go.store(1, std::impl::memory_order_release);
            run_pt_stress_loop(&ctx, 0);
            bool done_ok = wait_until([&] {
                return ctx.done.load(std::impl::memory_order_acquire) == cnt;
            });
            pt_ok = ready_ok && done_ok && ctx.errors.load(std::impl::memory_order_acquire) == 0;
        }
        for (std::uint32_t c = 1; c < cnt; ++c) {
            workers[c].destroy();
        }
    }
    TEST_REPORT("KTEST", "SMP [6c/6] Multicore PageTable Map/Unmap & TLB shootdown stress", pt_ok);

    // 6d. RamObject::Reset contention (0140 resetting_ guard returns SYS_ERR_BUSY cleanly)
    bool ram_ok = false;
    {
        auto stress_ram_res = RamHandle::root_ram().slice(16);
        CoreSlotRange ranges[MAX_TEST_CPUS]{};
        CoreLoopArg args[MAX_TEST_CPUS]{};
        SmpWorker workers[MAX_TEST_CPUS]{};
        RamResetStressCtx ctx{};

        bool setup_ok = stress_ram_res.is_ok();
        if (setup_ok) {
            ctx.ram_cptr = stress_ram_res.value().cptr();
        }
        for (std::uint32_t c = 0; c < cnt && setup_ok; ++c) {
            setup_ok = ranges[c].allocate(2);
            ctx.ranges[c] = &ranges[c];
            args[c] = {&ctx, c};
        }
        for (std::uint32_t c = 1; c < cnt && setup_ok; ++c) {
            auto entry = (cnt >= 3 && c == 1) ? ram_resetter_worker : ram_retyper_worker;
            setup_ok = (workers[c].prepare(stack_va_for(c)) == 0 &&
                        workers[c].start(ap_cores[c], entry, &args[c]) == 0);
        }
        if (setup_ok) {
            bool ready_ok = wait_until([&] {
                return ctx.ready.load(std::impl::memory_order_acquire) == cnt - 1;
            });
            ctx.go.store(1, std::impl::memory_order_release);
            run_ram_resetter_loop(&ctx);
            bool done_ok = wait_until([&] {
                return ctx.done.load(std::impl::memory_order_acquire) == cnt;
            });
            std::int64_t final_rst = stress_ram_res.value().reset_ram();
            std::int64_t final_ret = stress_ram_res.value().retype(
                CapType::RecvNotification, 0, ranges[0].cptr(0));
            ram_ok = ready_ok && done_ok && ctx.errors.load(std::impl::memory_order_acquire) == 0 &&
                     final_rst == 0 && final_ret == 0;
        }
        for (std::uint32_t c = 1; c < cnt; ++c) {
            workers[c].destroy();
        }
    }
    TEST_REPORT("KTEST", "SMP [6d/6] Multicore RamObject::Reset contention stress", ram_ok);
}

REGISTER_TEST_SUITE("smp/multicore_syscall_stress", run_smp_multicore_syscall_stress);

} // namespace oz::ktest::smp
