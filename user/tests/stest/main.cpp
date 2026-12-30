#include <oz/BootInfo.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Result.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/boot_env/boot_env.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/cpu.hpp>
#include <oz/kproto/ioport.hpp>
#include <oz/kproto/ipc.hpp>
#include <oz/kproto/notif.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/sched.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/loader/loader.hpp>
#include <oz/rt/rt.hpp>
#include <oz/sched/protocol.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace {

constexpr std::uint64_t INITRD_VADDR = 0x500000000000ULL;
constexpr std::uint64_t STAGING_VADDR = 0x550000000000ULL;
constexpr std::size_t MAX_TEST_CPUS = 8;
constexpr std::size_t WORKER_STACK_SIZE = 16384;
constexpr std::uint64_t MAX_WAIT_SPINS = 50000000ULL;
constexpr std::uint64_t SHORT_PAUSE_SPINS = 300000ULL;
constexpr std::uint64_t FINITE_WORK_ITERS = 50000ULL;

int g_passes = 0;
int g_failures = 0;

void log_str(const char* s) noexcept {
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, s);
}

void log_dec(std::uint64_t val) noexcept {
    char tmp[24]{};
    int len = 0;
    if (val == 0) {
        tmp[len++] = '0';
    } else {
        while (val > 0 && len < 23) {
            tmp[len++] = static_cast<char>('0' + (val % 10));
            val /= 10;
        }
    }
    char out[24]{};
    for (int i = 0; i < len; ++i) {
        out[i] = tmp[len - 1 - i];
    }
    out[len] = '\0';
    log_str(out);
}

void report(const char* name, bool ok) noexcept {
    log_str(ok ? "[STEST][PASS] " : "[STEST][FAIL] ");
    log_str(name);
    log_str("\n\r");
    if (ok) {
        ++g_passes;
    } else {
        ++g_failures;
    }
}

[[noreturn]] void exit_qemu() noexcept {
    const std::uint32_t exit_val = (g_failures == 0) ? 0x10U : 0x11U;
    (void)oz::kproto::ioport::out(oz::boot_env::root_ioport_cap(), 0xF4, 1, exit_val);
    oz::boot_env::halt();
}

void spin_pause(std::uint64_t iters) noexcept {
    for (std::uint64_t i = 0; i < iters; ++i) {
        __asm__ volatile("pause" ::: "memory");
    }
}

template <typename Pred>
bool wait_until(Pred&& pred, std::uint64_t max_spins = MAX_WAIT_SPINS) noexcept {
    for (std::uint64_t i = 0; i < max_spins; ++i) {
        if (pred()) {
            return true;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    return pred();
}

void format_cpu_cap_name(std::uint32_t idx, char (&out)[32]) noexcept {
    const char* prefix = oz::sched::init_caps::CPU_CORE_PREFIX;
    std::size_t pos = 0;
    while (prefix[pos] != '\0' && pos < sizeof(out) - 1) {
        out[pos] = prefix[pos];
        ++pos;
    }
    char digits[12]{};
    std::size_t dlen = 0;
    if (idx == 0) {
        digits[dlen++] = '0';
    } else {
        std::uint32_t v = idx;
        while (v > 0 && dlen < sizeof(digits)) {
            digits[dlen++] = static_cast<char>('0' + (v % 10));
            v /= 10;
        }
    }
    while (dlen > 0 && pos < sizeof(out) - 1) {
        out[pos++] = digits[--dlen];
    }
    out[pos] = '\0';
}

[[nodiscard]] bool create_notif_pair(oz::rt::OwnedCPtr& out_recv,
                                     oz::rt::OwnedCPtr& out_send) noexcept {
    auto r_res = oz::rt::RootCSpace::alloc();
    auto s_res = oz::rt::RootCSpace::alloc();
    if (!r_res.is_ok() || !s_res.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr r = std::move(r_res.value());
    oz::rt::OwnedCPtr s = std::move(s_res.value());
    if (!oz::kproto::ram::retype(
             oz::boot_env::ram_cap(), oz::CapType::RecvNotification, 0, r.cptr())
             .is_ok()) {
        return false;
    }
    if (!oz::kproto::notif::create_send_notification(r.cptr(), s.cptr()).is_ok()) {
        return false;
    }
    out_recv = std::move(r);
    out_send = std::move(s);
    return true;
}

[[nodiscard]] bool create_ep_pair(oz::rt::OwnedCPtr& out_recv,
                                  oz::rt::OwnedCPtr& out_send) noexcept {
    auto r_res = oz::rt::RootCSpace::alloc();
    auto s_res = oz::rt::RootCSpace::alloc();
    if (!r_res.is_ok() || !s_res.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr r = std::move(r_res.value());
    oz::rt::OwnedCPtr s = std::move(s_res.value());
    if (!oz::kproto::ram::retype(
             oz::boot_env::ram_cap(), oz::CapType::RecvEndpoint, 0, r.cptr())
             .is_ok()) {
        return false;
    }
    if (!oz::kproto::ipc::create_send_endpoint(r.cptr(), s.cptr()).is_ok()) {
        return false;
    }
    out_recv = std::move(r);
    out_send = std::move(s);
    return true;
}

[[nodiscard]] bool create_sched_node(oz::rt::OwnedCPtr& out_sched) noexcept {
    auto res = oz::rt::RootCSpace::alloc();
    if (!res.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr s = std::move(res.value());
    if (!oz::kproto::ram::retype(
             oz::boot_env::ram_cap(), oz::CapType::SchedNode, 0, s.cptr())
             .is_ok()) {
        return false;
    }
    out_sched = std::move(s);
    return true;
}

[[nodiscard]] bool create_tcb(oz::rt::OwnedCPtr& out_tcb) noexcept {
    auto res = oz::rt::RootCSpace::alloc();
    if (!res.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr t = std::move(res.value());
    if (!oz::kproto::ram::retype(
             oz::boot_env::ram_cap(), oz::CapType::TCB, 0, t.cptr())
             .is_ok()) {
        return false;
    }
    out_tcb = std::move(t);
    return true;
}

// ============================================================================
// Worker launch helper (static stacks + naked ABI alignment trampoline)
// ============================================================================

using WorkerFn = void (*)(void*) noexcept;

struct WorkerLaunch {
    WorkerFn fn{nullptr};
    void* arg{nullptr};
    oz::sys::CPtr self_tcb{oz::sys::CPTR_NULL};
};

struct TestWorker {
    oz::rt::OwnedCPtr tcb{};
    oz::rt::OwnedCPtr sched{};
    WorkerLaunch launch{};

    void cleanup() noexcept {
        if (tcb.is_valid()) {
            (void)oz::kproto::tcb::unbind_sched_node(tcb.cptr());
        }
        sched.reset();
        tcb.reset();
    }
};

extern "C" [[noreturn]] void _stest_worker_entry(const WorkerLaunch* launch) noexcept {
    if (launch && launch->fn) {
        launch->fn(launch->arg);
    }
    while (true) {
        if (launch && launch->self_tcb.is_valid()) {
            (void)oz::kproto::tcb::unbind_sched_node(launch->self_tcb);
        }
        __asm__ volatile("pause" ::: "memory");
    }
}

[[gnu::naked]] void stest_worker_trampoline() noexcept {
    __asm__ volatile(
        "movq (%%rsp), %%rdi\n"
        "andq $-16, %%rsp\n"
        "call _stest_worker_entry\n"
        "1:\n"
        "pause\n"
        "jmp 1b\n"
        ::: "memory"
    );
}

[[nodiscard]] bool init_test_worker(TestWorker& out,
                                    std::uint8_t (&stack)[WORKER_STACK_SIZE],
                                    WorkerFn fn,
                                    void* arg) noexcept {
    if (!create_tcb(out.tcb) || !create_sched_node(out.sched)) {
        out.cleanup();
        return false;
    }
    out.launch = WorkerLaunch{
        .fn = fn,
        .arg = arg,
        .self_tcb = out.tcb.cptr(),
    };
    const std::uint64_t sp = reinterpret_cast<std::uint64_t>(&stack[WORKER_STACK_SIZE]) - 8;
    *reinterpret_cast<std::uint64_t*>(sp) = reinterpret_cast<std::uint64_t>(&out.launch);

    if (!oz::kproto::tcb::set_cspace(out.tcb.cptr(), oz::boot_env::self_cnode()).is_ok() ||
        !oz::kproto::tcb::set_vspace(out.tcb.cptr(), oz::boot_env::self_vspace()).is_ok() ||
        !oz::kproto::tcb::set_context(
             out.tcb.cptr(), reinterpret_cast<std::uint64_t>(&stest_worker_trampoline), sp)
             .is_ok() ||
        !oz::kproto::tcb::bind_sched_node(out.tcb.cptr(), out.sched.cptr()).is_ok()) {
        out.cleanup();
        return false;
    }
    return true;
}

// ============================================================================
// Persistent test state (keeps root task stack tiny)
// ============================================================================

struct RunawayCtx {
    std::atomic<std::uint64_t> ticks{0};
};

struct FiniteSignalCtx {
    std::atomic<std::uint64_t> ticks{0};
    oz::sys::CPtr done_notif{oz::sys::CPTR_NULL};
    std::uint64_t target_iters{FINITE_WORK_ITERS};
};

struct SelfUnbindCtx {
    oz::sys::CPtr admin_ep{oz::sys::CPTR_NULL};
    oz::sys::CPtr done_notif{oz::sys::CPTR_NULL};
    std::atomic<std::uint32_t> unbind_ok{0};
    std::atomic<std::uint32_t> unbound_observed{0};
};

struct BarrierCtx {
    std::atomic<std::uint32_t> arrived{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done{0};
    std::atomic<std::uint64_t> counters[MAX_TEST_CPUS]{};
};

struct ApBarrierArg {
    BarrierCtx* shared{nullptr};
    std::uint32_t cpu_id{0};
    std::uint32_t pad{0};
};

struct SchedHarness {
    oz::rt::OwnedCPtr ctrl_recv{};
    oz::rt::OwnedCPtr admin_ep{};
    oz::rt::OwnedCPtr bsp_doorbell{};
    oz::rt::OwnedCPtr ctrl_worker_tcb{};
    oz::rt::OwnedCPtr ctrl_worker_sched{};
    oz::rt::OwnedCPtr sched_base{};
    oz::rt::OwnedCPtr bsp_core{};
    oz::rt::OwnedCPtr cpu_cores[MAX_TEST_CPUS]{};
    oz::rt::OwnedCPtr cpu_cores_attenuated[MAX_TEST_CPUS]{};
    oz::loader::SpawnedProcess sched_proc{};
    oz::rt::OwnedCPtr ap_tcbs[MAX_TEST_CPUS]{};
    oz::rt::OwnedCPtr ap_bases[MAX_TEST_CPUS]{};
    oz::rt::OwnedCPtr ap_db_r[MAX_TEST_CPUS]{};
    oz::rt::OwnedCPtr dummy_sched{};
    oz::rt::OwnedCPtr dummy_notif_r{};
    oz::rt::OwnedCPtr dummy_notif_s{};
    std::uint32_t test_cpu_count{0};
    std::uint32_t bsp_id{0};
};

SchedHarness g_harness{};

alignas(16) std::uint8_t g_stack_ux_runaway[WORKER_STACK_SIZE]{};
alignas(16) std::uint8_t g_stack_wl_finite[WORKER_STACK_SIZE]{};
alignas(16) std::uint8_t g_stack_verify[WORKER_STACK_SIZE]{};
alignas(16) std::uint8_t g_stack_rebind[WORKER_STACK_SIZE]{};
alignas(16) std::uint8_t g_stack_self_unbind[WORKER_STACK_SIZE]{};
alignas(16) std::uint8_t g_stack_ap_barrier[MAX_TEST_CPUS][WORKER_STACK_SIZE]{};
alignas(16) std::uint8_t g_stack_ap1_runaway[WORKER_STACK_SIZE]{};
alignas(16) std::uint8_t g_stack_ap1_probe[WORKER_STACK_SIZE]{};
alignas(16) std::uint8_t g_stack_ap1_ux[WORKER_STACK_SIZE]{};
alignas(16) std::uint8_t g_stack_ap1_wl[WORKER_STACK_SIZE]{};

RunawayCtx g_ux_runaway_ctx{};
FiniteSignalCtx g_wl_finite_ctx{};
FiniteSignalCtx g_verify_ctx{};
FiniteSignalCtx g_rebind_ctx{};
SelfUnbindCtx g_self_unbind_ctx{};
BarrierCtx g_barrier_ctx{};
ApBarrierArg g_ap_barrier_args[MAX_TEST_CPUS]{};
RunawayCtx g_ap1_runaway_ctx{};
FiniteSignalCtx g_ap1_probe_ctx{};
RunawayCtx g_ap1_ux_ctx{};
FiniteSignalCtx g_ap1_wl_ctx{};

TestWorker g_ap_workers[MAX_TEST_CPUS]{};

// ============================================================================
// Group 1: Radix-128 Multi-stage Notification Tests (pure Tier-0 port)
// ============================================================================

void run_radix128_notification_tests() noexcept {
    log_str("\n\r--- 1. Radix-128 Multi-stage Notification Tests ---\n\r");

    oz::rt::OwnedCPtr root_r{}, root_s{}, child_r{}, child_s{};
    if (!create_notif_pair(root_r, root_s) || !create_notif_pair(child_r, child_s)) {
        report("Allocate notification pairs", false);
        return;
    }

    const auto zero_res = oz::kproto::notif::bind_parent(child_r.cptr(), root_s.cptr(), 0, 0);
    report("Zero 128-bit mask rejected on BindParent",
           !zero_res.is_ok() && zero_res.error() == oz::OzError::InvalidArgument);

    const auto non_one_hot =
        oz::kproto::notif::bind_parent(child_r.cptr(), root_s.cptr(), 3, (1ULL << 5));
    report("Non-one-hot 128-bit mask allowed on BindParent", non_one_hot.is_ok());

    const auto cyc_self =
        oz::kproto::notif::bind_parent(root_r.cptr(), root_s.cptr(), 1ULL << 0, 0);
    (void)oz::kproto::notif::signal(root_s.cptr(), 1ULL << 2, 1ULL << 7);
    const auto r_poll = oz::kproto::notif::poll(root_r.cptr());
    report("Self-cycle signal terminates naturally",
           cyc_self.is_ok() && r_poll.is_ok() &&
               r_poll.value().lo == ((1ULL << 2) | (1ULL << 0)) &&
               r_poll.value().hi == (1ULL << 7));
    (void)oz::kproto::notif::unbind_parent(root_r.cptr());

    const auto cyc_direct =
        oz::kproto::notif::bind_parent(root_r.cptr(), child_s.cptr(), 1ULL << 2, 1ULL << 3);
    (void)oz::kproto::notif::signal(child_s.cptr(), 1ULL << 4, 0);
    const auto p_poll = oz::kproto::notif::poll(root_r.cptr());
    (void)oz::kproto::notif::poll(child_r.cptr());
    report("Direct cycle A->B->A propagates once and stops",
           cyc_direct.is_ok() && p_poll.is_ok() &&
               p_poll.value().lo == 3 && p_poll.value().hi == (1ULL << 5));
    (void)oz::kproto::notif::unbind_parent(root_r.cptr());

    constexpr std::size_t CHAIN_LEN = 18;
    oz::rt::OwnedCPtr chain_r[CHAIN_LEN]{};
    oz::rt::OwnedCPtr chain_s[CHAIN_LEN]{};
    bool chain_alloc_ok = true;
    for (std::size_t i = 0; i < CHAIN_LEN; ++i) {
        if (!create_notif_pair(chain_r[i], chain_s[i])) {
            chain_alloc_ok = false;
            break;
        }
    }
    bool chain_bind_ok = chain_alloc_ok;
    for (std::size_t i = 0; chain_bind_ok && i + 1 < CHAIN_LEN; ++i) {
        if (!oz::kproto::notif::bind_parent(
                 chain_r[i].cptr(),
                 chain_s[i + 1].cptr(),
                 1ULL << (i % 64),
                 1ULL << ((i + 1) % 64))
                 .is_ok()) {
            chain_bind_ok = false;
        }
    }
    report("Deep notification chain (>4 levels) binding succeeded", chain_bind_ok);
    if (chain_bind_ok) {
        (void)oz::kproto::notif::signal(chain_s[0].cptr(), 1ULL, 0ULL);
        const auto h16 = oz::kproto::notif::poll(chain_r[16].cptr());
        const auto h17 = oz::kproto::notif::poll(chain_r[17].cptr());
        report("Propagation stops at hop limit 16",
               h16.is_ok() && h16.value().non_zero() &&
                   !h17.is_ok() && h17.error() == oz::OzError::WouldBlock);
        const auto unbind_res = oz::kproto::notif::unbind_parent(chain_r[0].cptr());
        report("notif::unbind_parent succeeded", unbind_res.is_ok());
    }
    for (std::size_t i = 0; i < CHAIN_LEN; ++i) {
        if (chain_r[i].is_valid()) {
            (void)oz::kproto::notif::unbind_parent(chain_r[i].cptr());
        }
    }

    oz::rt::OwnedCPtr edge_pr{}, edge_ps{}, edge_cr{}, edge_cs{};
    const bool edge_ok =
        create_notif_pair(edge_pr, edge_ps) &&
        create_notif_pair(edge_cr, edge_cs) &&
        oz::kproto::notif::bind_parent(
            edge_cr.cptr(), edge_ps.cptr(), 1ULL << 10, 1ULL << 20)
            .is_ok();
    if (edge_ok) {
        (void)oz::kproto::notif::signal(edge_cs.cptr(), 1ULL << 2, 0);
        const auto ep1 = oz::kproto::notif::poll(edge_pr.cptr());
        report("Edge-triggered cascading (0 -> non-zero signalled parent 128-bit)",
               ep1.is_ok() && ep1.value().lo == (1ULL << 10) && ep1.value().hi == (1ULL << 20));

        (void)oz::kproto::notif::signal(edge_cs.cptr(), 0, 1ULL << 3);
        const auto ep2 = oz::kproto::notif::poll(edge_pr.cptr());
        report("Shortcut optimization (no cascade when child already non-zero)",
               !ep2.is_ok() && ep2.error() == oz::OzError::WouldBlock);

        const auto ec = oz::kproto::notif::poll(edge_cr.cptr());
        (void)oz::kproto::notif::signal(edge_cs.cptr(), 1ULL << 4, 0);
        const auto ep3 = oz::kproto::notif::poll(edge_pr.cptr());
        report("Rising edge after clear cascaded to parent again",
               ec.is_ok() && ec.value().lo == (1ULL << 2) && ec.value().hi == (1ULL << 3) &&
                   ep3.is_ok() && ep3.value().lo == (1ULL << 10) &&
                   ep3.value().hi == (1ULL << 20));
        (void)oz::kproto::notif::unbind_parent(edge_cr.cptr());
    } else {
        report("Edge-triggered cascading setup", false);
    }

    (void)oz::kproto::notif::unbind_parent(child_r.cptr());
}

// ============================================================================
// Worker bodies for Groups 4 & 5
// ============================================================================

void runaway_worker(void* arg) noexcept {
    auto* ctx = static_cast<RunawayCtx*>(arg);
    while (true) {
        ctx->ticks.fetch_add(1, std::impl::memory_order_relaxed);
        __asm__ volatile("pause" ::: "memory");
    }
}

void finite_signal_worker(void* arg) noexcept {
    auto* ctx = static_cast<FiniteSignalCtx*>(arg);
    for (std::uint64_t i = 0; i < ctx->target_iters; ++i) {
        ctx->ticks.fetch_add(1, std::impl::memory_order_relaxed);
    }
    if (ctx->done_notif.is_valid()) {
        (void)oz::kproto::notif::signal(ctx->done_notif, 1ULL, 0);
    }
}

void self_unbind_worker(void* arg) noexcept {
    auto* ctx = static_cast<SelfUnbindCtx*>(arg);
    const auto u_res =
        oz::sched::client::unbind_role_node(ctx->admin_ep, 0, oz::sched::Role::UxSeat);
    if (u_res.is_ok()) {
        ctx->unbind_ok.store(1, std::impl::memory_order_release);
    }
    const auto q_res =
        oz::sched::client::query_role_state(ctx->admin_ep, 0, oz::sched::Role::UxSeat);
    if (q_res.is_ok() && q_res.value().bound == 0) {
        ctx->unbound_observed.store(1, std::impl::memory_order_release);
    }
    if (ctx->done_notif.is_valid()) {
        (void)oz::kproto::notif::signal(ctx->done_notif, 1ULL, 0);
    }
}

void ap_barrier_worker(void* arg) noexcept {
    auto* ba = static_cast<ApBarrierArg*>(arg);
    BarrierCtx* ctx = ba->shared;
    ctx->arrived.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }
    for (std::uint64_t i = 0; i < 20000ULL; ++i) {
        ctx->counters[ba->cpu_id].fetch_add(1, std::impl::memory_order_relaxed);
    }
    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

// ============================================================================
// Group 2: sched Manifest Verification + init Phase 1 -> Phase 2 Handoff
// ============================================================================

[[nodiscard]] bool run_group2_handoff(const oz::loader::TarFile& sched_elf) noexcept {
    log_str("\n\r--- 2. sched Manifest & Phase 1 -> Phase 2 Handoff ---\n\r");

    oz::proc_env::Manifest sched_mf{};
    const bool mf_ok = oz::loader::parse_manifest(sched_elf.data, sched_elf.size, sched_mf) &&
                       sched_mf.heap_policy == oz::proc_env::HeapPolicy::None &&
                       sched_mf.initial_heap_size == 0 &&
                       sched_mf.provides_name("svc/sched") &&
                       !sched_mf.requires_name("ram");
    report("sched manifest is Ram-free (HeapPolicy::None, provides svc/sched)", mf_ok);

    const auto cnt_res = oz::kproto::cpu::get_cpu_count(oz::boot_env::cpu_control_cap());
    if (!cnt_res.is_ok() || cnt_res.value().online_count == 0) {
        report("Query online CPU count from CpuControl", false);
        return false;
    }
    const std::uint32_t cpu_count = cnt_res.value().online_count;
    g_harness.bsp_id = cnt_res.value().bsp_cpu_id;
    g_harness.test_cpu_count =
        (cpu_count > MAX_TEST_CPUS) ? static_cast<std::uint32_t>(MAX_TEST_CPUS) : cpu_count;

    char cpu_cap_names[MAX_TEST_CPUS][32]{};
    const oz::CapRights core_sched_rights = oz::CapRights::for_cpu_core(
        oz::SlotRights::DUPLICATE,
        oz::CommRights::GRANT,
        oz::ObjectRights::CpuCore::READ_INFO | oz::ObjectRights::CpuCore::BIND_BASE_SCHED);

    bool cores_ok = true;
    for (std::uint32_t c = 0; c < g_harness.test_cpu_count; ++c) {
        auto slot_full = oz::rt::RootCSpace::alloc();
        auto slot_att = oz::rt::RootCSpace::alloc();
        if (!slot_full.is_ok() || !slot_att.is_ok()) {
            cores_ok = false;
            break;
        }
        g_harness.cpu_cores[c] = std::move(slot_full.value());
        g_harness.cpu_cores_attenuated[c] = std::move(slot_att.value());
        if (!oz::kproto::cpu::create_core(
                 oz::boot_env::cpu_control_cap(), c, g_harness.cpu_cores[c].cptr())
                 .is_ok() ||
            !oz::kproto::cnode::derive(
                 oz::sys::CPTR_ROOT,
                 g_harness.cpu_cores[c].cptr(),
                 g_harness.cpu_cores_attenuated[c].cptr(),
                 core_sched_rights)
                 .is_ok()) {
            cores_ok = false;
            break;
        }
        format_cpu_cap_name(c, cpu_cap_names[c]);
    }
    if (cores_ok) {
        auto bsp_slot = oz::rt::RootCSpace::alloc();
        if (!bsp_slot.is_ok()) {
            cores_ok = false;
        } else {
            g_harness.bsp_core = std::move(bsp_slot.value());
            cores_ok = oz::kproto::cpu::create_core(
                           oz::boot_env::cpu_control_cap(), g_harness.bsp_id, g_harness.bsp_core.cptr())
                           .is_ok();
        }
    }
    report("Create attenuated CpuCore Caps (READ_INFO | BIND_BASE_SCHED, no CREATE_IRQ)", cores_ok);
    if (!cores_ok) {
        return false;
    }

    oz::rt::OwnedCPtr bsp_doorbell_send{};
    const bool obj_ok =
        create_ep_pair(g_harness.ctrl_recv, g_harness.admin_ep) &&
        create_notif_pair(g_harness.bsp_doorbell, bsp_doorbell_send) &&
        create_tcb(g_harness.ctrl_worker_tcb) &&
        create_sched_node(g_harness.ctrl_worker_sched) &&
        create_sched_node(g_harness.sched_base);
    report("Allocate sched bootstrap objects (EP, Doorbell, Worker TCB, SchedNodes)", obj_ok);
    if (!obj_ok) {
        return false;
    }
    bsp_doorbell_send.reset();

    oz::loader::InitialCap init_caps[6 + MAX_TEST_CPUS]{};
    std::size_t cap_count = 0;
    init_caps[cap_count++] = {
        oz::sched::init_caps::CTRL_EP,
        g_harness.ctrl_recv.cptr(),
        oz::CapRights::for_recv_endpoint(
            oz::SlotRights::NONE,
            oz::CommRights::GRANT_REPLY,
            oz::ObjectRights::RecvEndpoint::RECV),
        0,
    };
    init_caps[cap_count++] = {
        oz::sched::init_caps::ROOT_SCHED,
        g_harness.sched_base.cptr(),
        oz::CapRights::for_sched_node(
            oz::SlotRights::DUPLICATE,
            oz::CommRights::GRANT,
            oz::ObjectRights::SchedNode::USE | oz::ObjectRights::SchedNode::READ_STATE),
        0,
    };
    init_caps[cap_count++] = {
        oz::sched::init_caps::BSP_DOORBELL,
        g_harness.bsp_doorbell.cptr(),
        oz::CapRights::for_recv_notification(
            oz::SlotRights::DUPLICATE,
            oz::CommRights::GRANT,
            oz::ObjectRights::RecvNotification::WAIT |
                oz::ObjectRights::RecvNotification::CREATE_SEND),
        0,
    };
    init_caps[cap_count++] = {
        oz::sched::init_caps::CTRL_WORKER_TCB,
        g_harness.ctrl_worker_tcb.cptr(),
        oz::CapRights::for_tcb(
            oz::SlotRights::DUPLICATE,
            oz::CommRights::GRANT,
            oz::ObjectRights::Tcb::CONFIGURE | oz::ObjectRights::Tcb::SET_CONTEXT |
                oz::ObjectRights::Tcb::BIND_SCHED_NODE),
        0,
    };
    init_caps[cap_count++] = {
        oz::sched::init_caps::CTRL_WORKER_SCHED,
        g_harness.ctrl_worker_sched.cptr(),
        oz::CapRights::for_sched_node(
            oz::SlotRights::DUPLICATE,
            oz::CommRights::GRANT,
            oz::ObjectRights::SchedNode::USE | oz::ObjectRights::SchedNode::READ_STATE),
        0,
    };
    init_caps[cap_count++] = {
        oz::sched::init_caps::INIT_HOST_SCHED,
        oz::boot_env::root_sched_node_cap(),
        oz::CapRights::for_sched_node(
            oz::SlotRights::DUPLICATE | oz::SlotRights::REVOKE,
            oz::CommRights::GRANT,
            oz::ObjectRights::SchedNode::USE | oz::ObjectRights::SchedNode::BIND_NOTIF |
                oz::ObjectRights::SchedNode::READ_STATE),
        0,
    };
    for (std::uint32_t c = 0; c < g_harness.test_cpu_count; ++c) {
        init_caps[cap_count++] = {
            cpu_cap_names[c],
            g_harness.cpu_cores_attenuated[c].cptr(),
            core_sched_rights,
            0,
        };
    }

    oz::loader::SpawnConfig spawn_cfg{};
    spawn_cfg.ram = oz::boot_env::ram_cap();
    spawn_cfg.self_vspace = oz::boot_env::self_vspace();
    spawn_cfg.staging_vaddr = STAGING_VADDR;
    spawn_cfg.caps = init_caps;
    spawn_cfg.cap_count = cap_count;

    auto sched_proc_res = oz::loader::spawn_process(spawn_cfg, sched_elf.data, sched_elf.size);
    report("Spawn Tier-1 sched via oz_loader (no Ram cap)", sched_proc_res.is_ok());
    if (!sched_proc_res.is_ok()) {
        return false;
    }
    g_harness.sched_proc = std::move(sched_proc_res.value());

    const bool bound_sched =
        oz::kproto::tcb::bind_sched_node(g_harness.sched_proc.tcb.cptr(), g_harness.sched_base.cptr())
            .is_ok();
    report("Bind sched TCB to BSP base SchedNode", bound_sched);
    if (!bound_sched) {
        return false;
    }

    // Real init Phase 1 -> Phase 2 handoff: BindBaseSched switches CPU 0 to sched,
    // and sched immediately dispatches stest via Role::HostCore.
    const auto handoff_res =
        oz::kproto::cpu::bind_base_sched(g_harness.bsp_core.cptr(), g_harness.sched_base.cptr());
    g_harness.bsp_core.reset();
    for (std::uint32_t c = 0; c < g_harness.test_cpu_count; ++c) {
        g_harness.cpu_cores[c].reset();
        g_harness.cpu_cores_attenuated[c].reset();
    }

    const auto host_st_after_handoff = oz::sched::client::query_role_state(
        g_harness.admin_ep.cptr(), g_harness.bsp_id, oz::sched::Role::HostCore);
    report("Phase 1 -> Phase 2 handoff resumed stest on BSP HostCore",
           handoff_res.is_ok() &&
               host_st_after_handoff.is_ok() &&
               host_st_after_handoff.value().bound == 1 &&
               host_st_after_handoff.value().dispatch_state ==
                   static_cast<std::uint32_t>(oz::SchedNodeDispatchState::Active));
    return handoff_res.is_ok();
}

// ============================================================================
// Group 3: Control IPC, TimeLimit, Badge Separation & Input Validation
// ============================================================================

void run_group3_control_and_badges() noexcept {
    log_str("\n\r--- 3. Control IPC, Badge Separation & Validation ---\n\r");

    const oz::sys::CPtr admin_ep = g_harness.admin_ep.cptr();
    const std::uint32_t bsp_id = g_harness.bsp_id;

    const auto q_cpu = oz::sched::client::query_cpu_count(admin_ep);
    report("QueryCpuCount matches online core count and BSP online mask",
           q_cpu.is_ok() &&
               q_cpu.value().cpu_count == g_harness.test_cpu_count &&
               q_cpu.value().bsp_cpu_id == bsp_id &&
               q_cpu.value().online_ap_mask == (1ULL << bsp_id));

    const auto upd_ok =
        oz::sched::client::update_role_time_limit(admin_ep, bsp_id, oz::sched::Role::HostCore, 5000);
    const auto upd_zero =
        oz::sched::client::update_role_time_limit(admin_ep, bsp_id, oz::sched::Role::HostCore, 0);
    const auto upd_huge = oz::sched::client::update_role_time_limit(
        admin_ep, bsp_id, oz::sched::Role::HostCore, oz::sched::MAX_TIME_LIMIT_US + 1);
    const auto host_st_upd =
        oz::sched::client::query_role_state(admin_ep, bsp_id, oz::sched::Role::HostCore);
    report("UpdateRoleTimeLimit accepts 5000 us and rejects 0 / >MAX",
           upd_ok.is_ok() &&
               !upd_zero.is_ok() && upd_zero.error() == oz::OzError::InvalidArgument &&
               !upd_huge.is_ok() && upd_huge.error() == oz::OzError::InvalidArgument &&
               host_st_upd.is_ok() && host_st_upd.value().time_limit_us == 5000);

    auto osman_slot = oz::rt::RootCSpace::alloc();
    auto query_slot = oz::rt::RootCSpace::alloc();
    auto bad_slot = oz::rt::RootCSpace::alloc();
    oz::rt::OwnedCPtr osman_ep{}, query_ep{}, bad_ep{};
    const oz::CapRights mint_ep_rights =
        oz::CapRights::for_endpoint(oz::SlotRights::DUPLICATE, oz::CommRights::GRANT);
    bool mint_ok = osman_slot.is_ok() && query_slot.is_ok() && bad_slot.is_ok();
    if (mint_ok) {
        osman_ep = std::move(osman_slot.value());
        query_ep = std::move(query_slot.value());
        bad_ep = std::move(bad_slot.value());
        mint_ok =
            oz::kproto::cnode::mint(
                oz::sys::CPTR_ROOT,
                osman_ep.cptr(),
                admin_ep,
                mint_ep_rights,
                oz::sched::badge::PERM_OSMAN)
                .is_ok() &&
            oz::kproto::cnode::mint(
                oz::sys::CPTR_ROOT,
                query_ep.cptr(),
                admin_ep,
                mint_ep_rights,
                oz::sched::badge::PERM_QUERY)
                .is_ok() &&
            oz::kproto::cnode::mint(
                oz::sys::CPTR_ROOT,
                bad_ep.cptr(),
                admin_ep,
                mint_ep_rights,
                1ULL << 60)
                .is_ok();
    }

    const bool dummy_ok = create_sched_node(g_harness.dummy_sched) &&
                          create_notif_pair(g_harness.dummy_notif_r, g_harness.dummy_notif_s);

    bool badge_ok = mint_ok && dummy_ok;
    if (badge_ok) {
        const auto o_q = oz::sched::client::query_cpu_count(osman_ep.cptr());
        const auto o_host_u =
            oz::sched::client::unbind_role_node(osman_ep.cptr(), bsp_id, oz::sched::Role::HostCore);
        const auto o_host_b = oz::sched::client::bind_role_node(
            osman_ep.cptr(), bsp_id, oz::sched::Role::HostCore, g_harness.dummy_sched.cptr(), 5000);
        const auto o_ap =
            oz::sched::client::ap_register_tcb(osman_ep.cptr(), 1, g_harness.ctrl_worker_tcb.cptr());
        const auto o_ux_b = oz::sched::client::bind_role_node(
            osman_ep.cptr(), bsp_id, oz::sched::Role::UxSeat, g_harness.dummy_sched.cptr(), 5000);
        const auto o_ux_u =
            oz::sched::client::unbind_role_node(osman_ep.cptr(), bsp_id, oz::sched::Role::UxSeat);

        const auto q_ok_call = oz::sched::client::query_cpu_count(query_ep.cptr());
        const auto q_deny_wl =
            oz::sched::client::unbind_role_node(query_ep.cptr(), bsp_id, oz::sched::Role::Workload);
        const auto q_deny_tl = oz::sched::client::update_role_time_limit(
            query_ep.cptr(), bsp_id, oz::sched::Role::HostCore, 8000);

        const auto b_deny_q = oz::sched::client::query_cpu_count(bad_ep.cptr());
        const auto b_deny_u =
            oz::sched::client::unbind_role_node(bad_ep.cptr(), bsp_id, oz::sched::Role::UxSeat);

        badge_ok =
            o_q.is_ok() &&
            !o_host_u.is_ok() && o_host_u.error() == oz::OzError::PermissionDenied &&
            !o_host_b.is_ok() && o_host_b.error() == oz::OzError::PermissionDenied &&
            !o_ap.is_ok() && o_ap.error() == oz::OzError::PermissionDenied &&
            o_ux_b.is_ok() && o_ux_u.is_ok() &&
            q_ok_call.is_ok() &&
            !q_deny_wl.is_ok() && q_deny_wl.error() == oz::OzError::PermissionDenied &&
            !q_deny_tl.is_ok() && q_deny_tl.error() == oz::OzError::PermissionDenied &&
            !b_deny_q.is_ok() && b_deny_q.error() == oz::OzError::PermissionDenied &&
            !b_deny_u.is_ok() && b_deny_u.error() == oz::OzError::PermissionDenied;
    }
    report("Badge privilege separation (osman/query/unknown badge fail-closed)", badge_ok);

    bool val_ok = dummy_ok;
    if (val_ok) {
        const auto wrong_cap = oz::sched::client::bind_role_node(
            admin_ep, bsp_id, oz::sched::Role::UxSeat, g_harness.dummy_notif_r.cptr(), 5000);
        const oz::sched::BindRoleNodeReq no_cap_req{
            .op = static_cast<std::uint32_t>(oz::sched::Op::BindRoleNode),
            .cpu_id = bsp_id,
            .role = static_cast<std::uint32_t>(oz::sched::Role::UxSeat),
            .reserved = 0,
            .time_limit_us = 5000,
        };
        const auto missing_cap =
            oz::ipc::call<oz::sched::StatusResp>(admin_ep, oz::ipc::pack(no_cap_req));
        val_ok = !wrong_cap.is_ok() && wrong_cap.error() == oz::OzError::InvalidArgument &&
                 missing_cap.is_ok() &&
                 missing_cap.value().status ==
                     static_cast<std::int32_t>(oz::OzError::InvalidArgument);
    }
    report("BindRoleNode rejects wrong Cap type and missing Cap", val_ok);
}

// ============================================================================
// Group 4: BSP 2-Lane Dispatch, Anti-Starvation, Local Cutoff & Self-Unbind
// ============================================================================

void run_group4_bsp_dispatch() noexcept {
    log_str("\n\r--- 4. BSP 2-Lane Dispatch, Anti-Starvation & Cutoff ---\n\r");

    const oz::sys::CPtr admin_ep = g_harness.admin_ep.cptr();
    const std::uint32_t bsp_id = g_harness.bsp_id;

    oz::rt::OwnedCPtr wl_done_r{}, wl_done_s{};
    oz::rt::OwnedCPtr verify_done_r{}, verify_done_s{};
    oz::rt::OwnedCPtr rebind_done_r{}, rebind_done_s{};
    oz::rt::OwnedCPtr self_unbind_done_r{}, self_unbind_done_s{};
    TestWorker ux_runaway{}, wl_finite{}, verify_worker{}, rebind_worker{}, self_unbind_w{};

    g_wl_finite_ctx.ticks.store(0, std::impl::memory_order_relaxed);
    g_ux_runaway_ctx.ticks.store(0, std::impl::memory_order_relaxed);
    g_verify_ctx.ticks.store(0, std::impl::memory_order_relaxed);
    g_rebind_ctx.ticks.store(0, std::impl::memory_order_relaxed);

    const bool g4_prep_ok =
        create_notif_pair(wl_done_r, wl_done_s) &&
        create_notif_pair(verify_done_r, verify_done_s) &&
        create_notif_pair(rebind_done_r, rebind_done_s) &&
        create_notif_pair(self_unbind_done_r, self_unbind_done_s) &&
        init_test_worker(ux_runaway, g_stack_ux_runaway, runaway_worker, &g_ux_runaway_ctx) &&
        init_test_worker(wl_finite, g_stack_wl_finite, finite_signal_worker, &g_wl_finite_ctx);
    if (g4_prep_ok) {
        g_wl_finite_ctx.done_notif = wl_done_s.cptr();
        g_wl_finite_ctx.target_iters = FINITE_WORK_ITERS;

        const bool b_ok =
            oz::sched::client::bind_role_node(
                admin_ep, bsp_id, oz::sched::Role::UxSeat, ux_runaway.sched.cptr(), 2000)
                .is_ok() &&
            oz::sched::client::bind_role_node(
                admin_ep, bsp_id, oz::sched::Role::Workload, wl_finite.sched.cptr(), 2000)
                .is_ok();
        const auto wait_wl = b_ok ? oz::kproto::notif::wait(wl_done_r.cptr())
                                  : oz::Result<oz::NotifMask>{oz::OzError::SystemError};
        const auto ux_st =
            oz::sched::client::query_role_state(admin_ep, bsp_id, oz::sched::Role::UxSeat);
        const auto wl_st =
            oz::sched::client::query_role_state(admin_ep, bsp_id, oz::sched::Role::Workload);
        const auto host_st_after =
            oz::sched::client::query_role_state(admin_ep, bsp_id, oz::sched::Role::HostCore);

        report("BSP anti-starvation (Workload finishes despite runaway UxSeat)",
               b_ok && wait_wl.is_ok() &&
                   g_ux_runaway_ctx.ticks.load(std::impl::memory_order_acquire) > 0 &&
                   g_wl_finite_ctx.ticks.load(std::impl::memory_order_acquire) >= FINITE_WORK_ITERS &&
                   ux_st.is_ok() && ux_st.value().timeout_count >= 1 &&
                   wl_st.is_ok() && wl_st.value().dispatch_count >= 1 &&
                   host_st_after.is_ok() && host_st_after.value().dispatch_count >= 1);

        const auto cut_res =
            oz::sched::client::unbind_role_node(admin_ep, bsp_id, oz::sched::Role::UxSeat);
        const auto cut_st =
            oz::sched::client::query_role_state(admin_ep, bsp_id, oz::sched::Role::UxSeat);
        const std::uint64_t ticks_at_cut =
            g_ux_runaway_ctx.ticks.load(std::impl::memory_order_acquire);

        g_verify_ctx.done_notif = verify_done_s.cptr();
        g_verify_ctx.target_iters = 5000ULL;
        const bool v_ok =
            init_test_worker(verify_worker, g_stack_verify, finite_signal_worker, &g_verify_ctx) &&
            oz::sched::client::bind_role_node(
                admin_ep, bsp_id, oz::sched::Role::Workload, verify_worker.sched.cptr(), 2000)
                .is_ok() &&
            oz::kproto::notif::wait(verify_done_r.cptr()).is_ok();
        const std::uint64_t ticks_after_verify =
            g_ux_runaway_ctx.ticks.load(std::impl::memory_order_acquire);
        (void)oz::sched::client::unbind_role_node(admin_ep, bsp_id, oz::sched::Role::Workload);

        g_rebind_ctx.done_notif = rebind_done_s.cptr();
        g_rebind_ctx.target_iters = 1000ULL;
        const bool reb_ok =
            init_test_worker(rebind_worker, g_stack_rebind, finite_signal_worker, &g_rebind_ctx) &&
            oz::sched::client::bind_role_node(
                admin_ep, bsp_id, oz::sched::Role::UxSeat, rebind_worker.sched.cptr(), 5000)
                .is_ok() &&
            oz::kproto::notif::wait(rebind_done_r.cptr()).is_ok();
        (void)oz::sched::client::unbind_role_node(admin_ep, bsp_id, oz::sched::Role::UxSeat);

        report("BSP local emergency cutoff stops runaway UxSeat and allows re-bind",
               cut_res.is_ok() && cut_st.is_ok() && cut_st.value().bound == 0 &&
                   v_ok && ticks_after_verify == ticks_at_cut && reb_ok);

        g_self_unbind_ctx.admin_ep = admin_ep;
        g_self_unbind_ctx.done_notif = self_unbind_done_s.cptr();
        g_self_unbind_ctx.unbind_ok.store(0, std::impl::memory_order_relaxed);
        g_self_unbind_ctx.unbound_observed.store(0, std::impl::memory_order_relaxed);
        const bool su_ok =
            init_test_worker(
                self_unbind_w, g_stack_self_unbind, self_unbind_worker, &g_self_unbind_ctx) &&
            oz::sched::client::bind_role_node(
                admin_ep, bsp_id, oz::sched::Role::UxSeat, self_unbind_w.sched.cptr(), 5000)
                .is_ok() &&
            oz::kproto::notif::wait(self_unbind_done_r.cptr()).is_ok();
        const auto su_st =
            oz::sched::client::query_role_state(admin_ep, bsp_id, oz::sched::Role::UxSeat);
        report("Self-unbind from inside active role slot (init Phase 2 teardown path)",
               su_ok &&
                   g_self_unbind_ctx.unbind_ok.load(std::impl::memory_order_acquire) == 1 &&
                   g_self_unbind_ctx.unbound_observed.load(std::impl::memory_order_acquire) == 1 &&
                   su_st.is_ok() && su_st.value().bound == 0);
    } else {
        report("Group 4 worker setup", false);
    }

    ux_runaway.cleanup();
    wl_finite.cleanup();
    verify_worker.cleanup();
    rebind_worker.cleanup();
    self_unbind_w.cleanup();
}

// ============================================================================
// Group 5: SMP AP Startup, Parallel Dispatch, Remote Cutoff & Anti-Starvation
// ============================================================================

void run_group5_smp() noexcept {
    log_str("\n\r--- 5. SMP AP Startup, Parallel Roles & Remote Cutoff ---\n\r");

    const std::uint32_t test_cpu_count = g_harness.test_cpu_count;
    if (test_cpu_count < 2) {
        report("SMP AP startup, parallel roles, remote cutoff & anti-starvation (single-core skip)", true);
        return;
    }

    const oz::sys::CPtr admin_ep = g_harness.admin_ep.cptr();
    const std::uint32_t bsp_id = g_harness.bsp_id;

    const auto rej_bsp =
        oz::sched::client::ap_register_tcb(admin_ep, bsp_id, g_harness.ctrl_worker_tcb.cptr());
    const auto rej_oor = oz::sched::client::ap_register_tcb(
        admin_ep, test_cpu_count, g_harness.ctrl_worker_tcb.cptr());
    const auto rej_unstaged =
        oz::sched::client::start_ap(admin_ep, 1, g_harness.dummy_notif_r.cptr());
    report("StartAp rejects BSP, out-of-range cpu_id, and unstaged AP",
           !rej_bsp.is_ok() && rej_bsp.error() == oz::OzError::InvalidArgument &&
               !rej_oor.is_ok() && rej_oor.error() == oz::OzError::InvalidArgument &&
               !rej_unstaged.is_ok() && rej_unstaged.error() == oz::OzError::InvalidArgument);

    bool start_all_ok = true;
    std::uint64_t expected_mask = (1ULL << bsp_id);
    for (std::uint32_t c = 1; c < test_cpu_count; ++c) {
        oz::rt::OwnedCPtr db_s{};
        if (!create_tcb(g_harness.ap_tcbs[c]) ||
            !create_sched_node(g_harness.ap_bases[c]) ||
            !create_notif_pair(g_harness.ap_db_r[c], db_s)) {
            start_all_ok = false;
            break;
        }
        db_s.reset();
        if (!oz::sched::client::start_ap_full(
                 admin_ep,
                 c,
                 g_harness.ap_tcbs[c].cptr(),
                 g_harness.ap_bases[c].cptr(),
                 g_harness.ap_db_r[c].cptr())
                 .is_ok()) {
            start_all_ok = false;
            break;
        }
        expected_mask |= (1ULL << c);
    }

    const auto dup_ap = oz::sched::client::start_ap(admin_ep, 1, g_harness.dummy_notif_r.cptr());
    const bool online_ok = start_all_ok && wait_until([&]() noexcept {
        const auto q = oz::sched::client::query_cpu_count(admin_ep);
        return q.is_ok() && q.value().online_ap_mask == expected_mask;
    });
    report("StartAp brings all APs online and rejects duplicate StartAp",
           start_all_ok && online_ok &&
               !dup_ap.is_ok() && dup_ap.error() == oz::OzError::AlreadyExists);

    g_barrier_ctx.arrived.store(0, std::impl::memory_order_relaxed);
    g_barrier_ctx.go.store(0, std::impl::memory_order_relaxed);
    g_barrier_ctx.done.store(0, std::impl::memory_order_relaxed);
    const std::uint32_t ap_count = test_cpu_count - 1;
    bool par_bind_ok = online_ok;
    for (std::uint32_t c = 1; par_bind_ok && c < test_cpu_count; ++c) {
        g_barrier_ctx.counters[c].store(0, std::impl::memory_order_relaxed);
        g_ap_barrier_args[c] = ApBarrierArg{
            .shared = &g_barrier_ctx,
            .cpu_id = c,
            .pad = 0,
        };
        if (!init_test_worker(
                 g_ap_workers[c], g_stack_ap_barrier[c], ap_barrier_worker, &g_ap_barrier_args[c]) ||
            !oz::sched::client::bind_role_node(
                 admin_ep, c, oz::sched::Role::Workload, g_ap_workers[c].sched.cptr(), 5000)
                 .is_ok()) {
            par_bind_ok = false;
        }
    }
    const bool all_arrived = par_bind_ok && wait_until([&]() noexcept {
        return g_barrier_ctx.arrived.load(std::impl::memory_order_acquire) == ap_count;
    });
    if (all_arrived) {
        g_barrier_ctx.go.store(1, std::impl::memory_order_release);
    }
    const bool all_done = all_arrived && wait_until([&]() noexcept {
        return g_barrier_ctx.done.load(std::impl::memory_order_acquire) == ap_count;
    });
    bool counts_ok = all_done;
    for (std::uint32_t c = 1; counts_ok && c < test_cpu_count; ++c) {
        if (g_barrier_ctx.counters[c].load(std::impl::memory_order_acquire) != 20000ULL) {
            counts_ok = false;
        }
    }
    for (std::uint32_t c = 1; c < test_cpu_count; ++c) {
        (void)oz::sched::client::unbind_role_node(admin_ep, c, oz::sched::Role::Workload);
        g_ap_workers[c].cleanup();
    }
    report("True parallel SMP execution across all APs", counts_ok);

    TestWorker ap1_runaway{}, ap1_probe{};
    oz::rt::OwnedCPtr probe_r{}, probe_s{};
    g_ap1_runaway_ctx.ticks.store(0, std::impl::memory_order_relaxed);
    g_ap1_probe_ctx.ticks.store(0, std::impl::memory_order_relaxed);
    const bool cut_setup =
        online_ok &&
        create_notif_pair(probe_r, probe_s) &&
        init_test_worker(ap1_runaway, g_stack_ap1_runaway, runaway_worker, &g_ap1_runaway_ctx) &&
        init_test_worker(ap1_probe, g_stack_ap1_probe, finite_signal_worker, &g_ap1_probe_ctx);
    bool remote_cut_ok = false;
    if (cut_setup) {
        g_ap1_probe_ctx.done_notif = probe_s.cptr();
        g_ap1_probe_ctx.target_iters = 1000ULL;

        const bool b_run = oz::sched::client::bind_role_node(
                               admin_ep,
                               1,
                               oz::sched::Role::Workload,
                               ap1_runaway.sched.cptr(),
                               500000)
                               .is_ok();
        const bool running = b_run && wait_until([&]() noexcept {
            return g_ap1_runaway_ctx.ticks.load(std::impl::memory_order_acquire) > 0;
        });
        const auto u_res =
            oz::sched::client::unbind_role_node(admin_ep, 1, oz::sched::Role::Workload);
        const auto u_st =
            oz::sched::client::query_role_state(admin_ep, 1, oz::sched::Role::Workload);
        const std::uint64_t snap1 =
            g_ap1_runaway_ctx.ticks.load(std::impl::memory_order_acquire);
        spin_pause(SHORT_PAUSE_SPINS);
        const std::uint64_t snap2 =
            g_ap1_runaway_ctx.ticks.load(std::impl::memory_order_acquire);

        const bool probe_ok =
            oz::sched::client::bind_role_node(
                admin_ep,
                1,
                oz::sched::Role::HostCore,
                ap1_probe.sched.cptr(),
                5000)
                .is_ok() &&
            oz::kproto::notif::wait(probe_r.cptr()).is_ok();
        (void)oz::sched::client::unbind_role_node(admin_ep, 1, oz::sched::Role::HostCore);

        remote_cut_ok = running && u_res.is_ok() && u_st.is_ok() && u_st.value().bound == 0 &&
                        snap1 == snap2 && probe_ok;
    }
    ap1_runaway.cleanup();
    ap1_probe.cleanup();
    report("Remote-CPU emergency cutoff halts 500ms AP 1 runaway immediately", remote_cut_ok);

    TestWorker ap1_ux{}, ap1_wl{};
    oz::rt::OwnedCPtr ap1_wl_done_r{}, ap1_wl_done_s{};
    g_ap1_ux_ctx.ticks.store(0, std::impl::memory_order_relaxed);
    g_ap1_wl_ctx.ticks.store(0, std::impl::memory_order_relaxed);
    const bool ap1_as_setup =
        online_ok &&
        create_notif_pair(ap1_wl_done_r, ap1_wl_done_s) &&
        init_test_worker(ap1_ux, g_stack_ap1_ux, runaway_worker, &g_ap1_ux_ctx) &&
        init_test_worker(ap1_wl, g_stack_ap1_wl, finite_signal_worker, &g_ap1_wl_ctx);
    bool ap1_as_ok = false;
    if (ap1_as_setup) {
        g_ap1_wl_ctx.done_notif = ap1_wl_done_s.cptr();
        g_ap1_wl_ctx.target_iters = FINITE_WORK_ITERS;

        const bool b_both =
            oz::sched::client::bind_role_node(
                admin_ep, 1, oz::sched::Role::UxSeat, ap1_ux.sched.cptr(), 2000)
                .is_ok() &&
            oz::sched::client::bind_role_node(
                admin_ep, 1, oz::sched::Role::Workload, ap1_wl.sched.cptr(), 2000)
                .is_ok();
        const bool wl_done = b_both && oz::kproto::notif::wait(ap1_wl_done_r.cptr()).is_ok();
        const auto ux_st =
            oz::sched::client::query_role_state(admin_ep, 1, oz::sched::Role::UxSeat);
        const auto wl_st =
            oz::sched::client::query_role_state(admin_ep, 1, oz::sched::Role::Workload);

        (void)oz::sched::client::unbind_role_node(admin_ep, 1, oz::sched::Role::UxSeat);
        (void)oz::sched::client::unbind_role_node(admin_ep, 1, oz::sched::Role::Workload);

        ap1_as_ok = wl_done &&
                    g_ap1_ux_ctx.ticks.load(std::impl::memory_order_acquire) > 0 &&
                    g_ap1_wl_ctx.ticks.load(std::impl::memory_order_acquire) >= FINITE_WORK_ITERS &&
                    ux_st.is_ok() && ux_st.value().timeout_count >= 1 &&
                    wl_st.is_ok() && wl_st.value().dispatch_count >= 1;
    }
    ap1_ux.cleanup();
    ap1_wl.cleanup();
    report("AP 1 anti-starvation (Workload finishes despite runaway UxSeat)", ap1_as_ok);
}

} // namespace

extern "C" int oz_boot_main(const oz::BootInfo* boot_info) {
    log_str("\n\r========================================================\n\r");
    log_str(" [OZ_OS] Tier-1 sched & Notification Test Runner (stest)\n\r");
    log_str("========================================================\n\r");

    if (!boot_info || boot_info->initrd_size == 0) {
        report("BootInfo has valid initrd", false);
        exit_qemu();
    }

    run_radix128_notification_tests();

    const std::size_t initrd_pages = static_cast<std::size_t>(
        (boot_info->initrd_size + boot_info->initrd_offset + 4095ULL) / 4096ULL);
    const bool initrd_ok = oz::boot_env::map_frame(
                               INITRD_VADDR,
                               oz::boot_env::initrd_cap(),
                               initrd_pages,
                               oz::MapFrameFlags::NONE)
                               .is_ok();
    report("Map InitRD read-only via oz_boot_env", initrd_ok);
    if (!initrd_ok) {
        exit_qemu();
    }

    const auto* initrd_ptr =
        reinterpret_cast<const std::uint8_t*>(INITRD_VADDR + boot_info->initrd_offset);
    const auto initrd_size = static_cast<std::size_t>(boot_info->initrd_size);
    const oz::loader::TarFile sched_elf = oz::loader::tar_find_file(initrd_ptr, initrd_size, "sched");
    report("Find sched binary in initrd", sched_elf.data != nullptr);
    if (!sched_elf.data) {
        exit_qemu();
    }

    if (run_group2_handoff(sched_elf)) {
        run_group3_control_and_badges();
        run_group4_bsp_dispatch();
        run_group5_smp();
    }

    log_str("\n\r========================================================\n\r");
    log_str(" [STEST SUMMARY]\n\r");
    log_str(" Passes:   ");
    log_dec(static_cast<std::uint64_t>(g_passes));
    log_str("\n\r Failures: ");
    log_dec(static_cast<std::uint64_t>(g_failures));
    log_str("\n\r");
    log_str(g_failures == 0 ? "\n\r >>> ALL TESTS PASSED! <<<\n\r"
                            : "\n\r >>> SOME TESTS FAILED! <<<\n\r");
    log_str("========================================================\n\r");

    exit_qemu();
}
