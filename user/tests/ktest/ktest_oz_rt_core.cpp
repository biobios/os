#include "ktest_helpers.hpp"
#include "smp_worker.hpp"
#include <oz/kproto/kproto.hpp>
#include <oz/rt/rt.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

extern "C" {
int __cxa_guard_acquire(long long* guard_object) noexcept;
void __cxa_guard_release(long long* guard_object) noexcept;
void __cxa_guard_abort(long long* guard_object) noexcept;
}

namespace oz::ktest::rt_core {
namespace {

constexpr std::uint32_t ARENA_SLOTS = 64;
constexpr std::uint32_t MAX_TEST_CPUS = 8;
constexpr std::uint64_t BLOCKING_WORKER_STACK_VA = 0x704000000000ULL;
constexpr std::uint64_t SMP_STACK_BASE_VA = 0x704100000000ULL;
constexpr std::uint64_t SMP_STACK_STRIDE = 0x10000ULL;
constexpr std::uint64_t MAX_WAIT_SPINS = 50000000ULL;

constexpr std::uint64_t smp_stack_va_for(std::uint32_t core_id) noexcept {
    return SMP_STACK_BASE_VA + static_cast<std::uint64_t>(core_id) * SMP_STACK_STRIDE;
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

void init_isolated_root_cspace(std::uint32_t arena_base, std::uint32_t arena_count) noexcept {
    (void)rt::RootCSpace::init(12);
    if (arena_base > 0) {
        rt::RootCSpace::reserve_range(0, arena_base);
    }
    const std::uint32_t end = arena_base + arena_count;
    if (end < 4096) {
        rt::RootCSpace::reserve_range(end, 4096 - end);
    }
}

bool arena_all_free(std::uint32_t arena_base, std::uint32_t arena_count) noexcept {
    for (std::uint32_t i = 0; i < arena_count; ++i) {
        if (rt::RootCSpace::is_used(arena_base + i)) {
            return false;
        }
    }
    return true;
}

struct LegacyArenaGuard {
    std::uint32_t base{CSpaceSlotAllocator::INVALID_SLOT};
    std::uint32_t count{0};

    explicit LegacyArenaGuard(std::uint32_t slots)
        : base(g_slot_allocator.allocate_contiguous(slots)),
          count(base != CSpaceSlotAllocator::INVALID_SLOT ? slots : 0) {}

    ~LegacyArenaGuard() {
        if (base != CSpaceSlotAllocator::INVALID_SLOT && count > 0) {
            g_slot_allocator.free(base, count);
        }
    }

    LegacyArenaGuard(const LegacyArenaGuard&) = delete;
    LegacyArenaGuard& operator=(const LegacyArenaGuard&) = delete;

    [[nodiscard]] bool is_valid() const noexcept {
        return base != CSpaceSlotAllocator::INVALID_SLOT && count > 0;
    }
};

bool query_online_cpus(std::uint32_t& out_count, std::uint32_t& out_bsp_id) noexcept {
    const sys::CPtr cpu_ctrl{encode_root_slot(CAP_CPU_CONTROL, 12)};
    auto res = kproto::cpu::get_cpu_count(cpu_ctrl);
    if (!res.is_ok()) {
        out_count = 0;
        out_bsp_id = 0;
        return false;
    }
    out_count = res.value().online_count;
    out_bsp_id = res.value().bsp_cpu_id;
    return out_count >= 1;
}

// ============================================================================
// 1. .init_array and oz::rt::run_init_array()
// ============================================================================

std::uint32_t g_ctor_101_calls = 0;
std::uint32_t g_ctor_102_calls = 0;
std::uint32_t g_ctor_order_count = 0;
std::uint32_t g_ctor_order[2]{};
std::uint32_t g_global_obj_calls = 0;
std::uint64_t g_global_obj_magic = 0;

[[gnu::constructor(101)]] void init_array_ctor_101() {
    ++g_ctor_101_calls;
    if (g_ctor_order_count < 2) {
        g_ctor_order[g_ctor_order_count++] = 101;
    }
}

[[gnu::constructor(102)]] void init_array_ctor_102() {
    ++g_ctor_102_calls;
    if (g_ctor_order_count < 2) {
        g_ctor_order[g_ctor_order_count++] = 102;
    }
}

struct GlobalInitObject {
    GlobalInitObject() noexcept {
        ++g_global_obj_calls;
        g_global_obj_magic = 0x4F5A494E49543031ULL;
    }
};

// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
GlobalInitObject g_global_init_obj;

void test_init_array() {
    rt::run_init_array();
    rt::run_init_array(); // Must be idempotent.

    const bool ok = (g_ctor_101_calls == 1 &&
                     g_ctor_102_calls == 1 &&
                     g_ctor_order_count == 2 &&
                     g_ctor_order[0] == 101 &&
                     g_ctor_order[1] == 102 &&
                     g_global_obj_calls == 1 &&
                     g_global_obj_magic == 0x4F5A494E49543031ULL);
    TEST_REPORT("OZ_RT_CORE", "run_init_array executes priority constructors and global C++ ctor once", ok);
}

// ============================================================================
// 2. Heap Allocator Unit Tests
// ============================================================================

struct alignas(64) OverAlignedObj {
    std::uint64_t a;
    std::uint64_t b;
    OverAlignedObj(std::uint64_t a_val, std::uint64_t b_val) noexcept : a(a_val), b(b_val) {}
};

void test_heap_unit() {
    const bool zero_ok = (malloc(0) == nullptr) &&
                         (calloc(0, 16) == nullptr) &&
                         (calloc(16, 0) == nullptr) &&
                         (calloc(~std::size_t{0}, 2) == nullptr);

    // calloc zero-initialization
    bool calloc_ok = false;
    auto* zbuf = static_cast<std::uint8_t*>(calloc(32, 4));
    if (zbuf != nullptr) {
        calloc_ok = true;
        for (std::size_t i = 0; i < 128; ++i) {
            if (zbuf[i] != 0) {
                calloc_ok = false;
                break;
            }
        }
        free(zbuf);
    }

    // realloc(nullptr, N), shrink, in-place grow, relocating grow, realloc(p, 0)
    bool realloc_ok = false;
    auto* r0 = static_cast<std::uint8_t*>(realloc(nullptr, 64));
    if (r0 != nullptr) {
        for (std::size_t i = 0; i < 64; ++i) {
            r0[i] = static_cast<std::uint8_t>(i ^ 0xA5U);
        }
        // Shrink in-place (remainder becomes adjacent free block).
        auto* r1 = static_cast<std::uint8_t*>(realloc(r0, 16));
        const bool shrink_ok = (r1 == r0);
        // Grow back in-place into the adjacent free remainder.
        auto* r2 = static_cast<std::uint8_t*>(realloc(r1, 48));
        const bool grow_inplace_ok = (r2 == r0);
        // Force relocating grow by placing a blocker after r2.
        void* blocker = malloc(64);
        auto* r3 = static_cast<std::uint8_t*>(realloc(r2, 2048));
        bool data_ok = (r3 != nullptr && blocker != nullptr);
        if (data_ok) {
            for (std::size_t i = 0; i < 16; ++i) {
                if (r3[i] != static_cast<std::uint8_t>(i ^ 0xA5U)) {
                    data_ok = false;
                    break;
                }
            }
        }
        void* r4 = realloc(r3, 0);
        free(blocker);
        realloc_ok = shrink_ok && grow_inplace_ok && data_ok && (r4 == nullptr);
    }

    // aligned_alloc invalid & valid alignments
    const bool align_invalid_ok = (aligned_alloc(0, 64) == nullptr) &&
                                  (aligned_alloc(3, 64) == nullptr) &&
                                  (aligned_alloc(48, 64) == nullptr) &&
                                  (aligned_alloc(64, 0) == nullptr);

    constexpr std::size_t ALIGNS[] = {16, 32, 64, 256, 4096};
    bool align_valid_ok = true;
    for (std::size_t al : ALIGNS) {
        void* p = aligned_alloc(al, 100);
        if (!p || (reinterpret_cast<std::uintptr_t>(p) % al) != 0) {
            align_valid_ok = false;
            if (p) {
                free(p);
            }
            break;
        }
        std::memset(p, 0x5A, 100);
        free(p);
    }

    // Global operator new / delete including over-aligned type
    bool new_ok = false;
    auto* std_obj = new std::uint64_t(0x123456789ABCDEF0ULL);
    auto* aligned_obj = new OverAlignedObj{0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL};
    if (std_obj && aligned_obj) {
        new_ok = (*std_obj == 0x123456789ABCDEF0ULL) &&
                 (reinterpret_cast<std::uintptr_t>(aligned_obj) % 64 == 0) &&
                 (aligned_obj->a == 0x1122334455667788ULL) &&
                 (aligned_obj->b == 0x99AABBCCDDEEFF00ULL);
    }
    delete std_obj;
    delete aligned_obj;

    TEST_REPORT("OZ_RT_CORE", "malloc/free/calloc/realloc/aligned_alloc/new/delete unit checks",
                zero_ok && calloc_ok && realloc_ok && align_invalid_ok && align_valid_ok && new_ok);
}

// ============================================================================
// 3. __cxa_guard_* Direct ABI State-Transition Test
// ============================================================================

void test_cxa_guard_abi() {
    long long guard = 0;
    const int acq1 = __cxa_guard_acquire(&guard);
    const bool in_prog_ok = (acq1 == 1) && ((guard & 0xFFLL) == 0) && (guard != 0);

    __cxa_guard_abort(&guard);
    const bool abort_ok = (guard == 0);

    const int acq2 = __cxa_guard_acquire(&guard);
    __cxa_guard_release(&guard);
    const bool rel_ok = (acq2 == 1) && ((guard & 0xFFLL) == 1);

    const int acq3 = __cxa_guard_acquire(&guard);
    const bool done_ok = (acq3 == 0);

    TEST_REPORT("OZ_RT_CORE", "__cxa_guard_* state transitions (byte 0 stays 0 while initializing)",
                in_prog_ok && abort_ok && rel_ok && done_ok);
}

// ============================================================================
// 4. Spinlock, ScopedLock, Once & NotifMutex (Fast Path + Deterministic Block)
// ============================================================================

struct BlockTestCtx {
    rt::NotifMutex* mutex{nullptr};
    std::atomic<std::uint32_t> entered{0};
    std::atomic<std::uint32_t> done{0};
};

BlockTestCtx g_block_ctx{};

void notif_mutex_block_worker() {
    {
        rt::ScopedLock<rt::NotifMutex> guard(*g_block_ctx.mutex);
        g_block_ctx.entered.fetch_add(1, std::impl::memory_order_release);
        g_block_ctx.done.fetch_add(1, std::impl::memory_order_release);
    }
    worker_exit();
}

void test_sync_primitives_single(std::uint32_t arena_base) {
    // Basic Spinlock / ScopedLock / Once
    rt::Spinlock spin{};
    bool spin_ok = spin.try_lock() && spin.is_locked() && !spin.try_lock();
    spin.unlock();
    spin_ok = spin_ok && !spin.is_locked();
    {
        rt::ScopedLock<rt::Spinlock> g(spin);
        spin_ok = spin_ok && spin.is_locked();
    }
    spin_ok = spin_ok && !spin.is_locked();

    rt::Once once{};
    std::uint32_t once_count = 0;
    once.call_once([&] { ++once_count; });
    once.call_once([&] { ++once_count; });
    const bool once_ok = once.is_done() && (once_count == 1);

    // NotifMutex fast path & deterministic single-core blocking
    bool fast_path_ok = false;
    bool blocking_ok = false;
    {
        const sys::CPtr root_ram = rt::RootCSpace::encode_root_slot(CAP_RAM);
        auto sub_ram_res = rt::RootCSpace::alloc();
        auto notif_r_res = rt::RootCSpace::alloc();
        auto notif_s_res = rt::RootCSpace::alloc();

        if (sub_ram_res.is_ok() && notif_r_res.is_ok() && notif_s_res.is_ok()) {
            rt::OwnedCPtr sub_ram = std::move(sub_ram_res.value());
            rt::OwnedCPtr notif_r = std::move(notif_r_res.value());
            rt::OwnedCPtr notif_s = std::move(notif_s_res.value());

            const bool setup_ok =
                kproto::ram::slice(root_ram, sub_ram.cptr(), 16).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
                kproto::notif::create_send_notification(notif_r.cptr(), notif_s.cptr()).is_ok();

            if (setup_ok) {
                rt::NotifMutex mutex(notif_r.cptr(), notif_s.cptr());

                // Uncontended lock/unlock must not signal the kernel Notification.
                mutex.lock();
                const bool locked_ok = mutex.is_locked() && !mutex.try_lock();
                mutex.unlock();
                auto poll_res = kproto::notif::poll(notif_r.cptr());
                fast_path_ok = locked_ok && !mutex.is_locked() &&
                               !poll_res.is_ok() &&
                               poll_res.error() == OzError::WouldBlock;

                // Deterministic blocking test via ktest_switch.
                g_block_ctx.mutex = &mutex;
                g_block_ctx.entered.store(0, std::impl::memory_order_relaxed);
                g_block_ctx.done.store(0, std::impl::memory_order_relaxed);

                mutex.lock();
                std::uint32_t wt = ktest_make_worker(notif_mutex_block_worker, BLOCKING_WORKER_STACK_VA);
                std::uint32_t wb = sys_sched_node_create(CAP_RAM);
                sys_tcb_bind_sched_node(wt, wb);

                SchedResult r_blk = ktest_switch(CAP_ROOT_SCHED_NODE, wb, 50000);
                const bool stayed_out = (g_block_ctx.entered.load(std::impl::memory_order_acquire) == 0);

                mutex.unlock();
                SchedResult r_woke = ktest_switch(CAP_ROOT_SCHED_NODE, wb, 50000);

                sys_cap_revoke(wb);
                sys_cap_delete(wb);
                sys_cap_delete(wt);

                blocking_ok = (r_blk.reason == SchedReason::BLOCKED) &&
                              stayed_out &&
                              (r_woke.reason == SchedReason::ORPHANED) &&
                              (g_block_ctx.entered.load(std::impl::memory_order_acquire) == 1) &&
                              (g_block_ctx.done.load(std::impl::memory_order_acquire) == 1) &&
                              !mutex.is_locked();
            }

            notif_s.reset();
            notif_r.reset();
            const bool reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();
            sub_ram.reset();
            fast_path_ok = fast_path_ok && reset_ok;
            blocking_ok = blocking_ok && reset_ok;
        }
    }

    const bool clean_ok = arena_all_free(arena_base, ARENA_SLOTS);
    const char* fail_detail = !spin_ok ? "spin_ok"
                            : !once_ok ? "once_ok"
                            : !fast_path_ok ? "fast_path_ok"
                            : !blocking_ok ? "blocking_ok"
                            : !clean_ok ? "clean_ok"
                            : "";
    TEST_REPORT_DETAIL("OZ_RT_CORE", "Spinlock, ScopedLock, Once & NotifMutex fast-path/blocking",
                       spin_ok && once_ok && fast_path_ok && blocking_ok && clean_ok, fail_detail);
}

// ============================================================================
// 5. SMP Multi-Core Stress Tests
// ============================================================================

struct CoreWorkerArg {
    void* ctx{nullptr};
    std::uint32_t core_idx{0};
};

// 5a. Spinlock stress
struct SpinStressCtx {
    rt::Spinlock lock{};
    std::uint64_t a{0};
    std::uint64_t b{0};
    std::atomic<std::uint32_t> ready{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done{0};
    std::atomic<std::uint32_t> errors{0};
    std::uint32_t iters{2000};
    std::uint32_t reserved{0};
};

void spin_stress_loop(SpinStressCtx* ctx) noexcept {
    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }

    for (std::uint32_t i = 0; i < ctx->iters; ++i) {
        rt::ScopedLock<rt::Spinlock> guard(ctx->lock);
        const std::uint64_t next_a = ctx->a + 1;
        ctx->a = next_a;
        const std::uint64_t next_b = ctx->b + 2;
        ctx->b = next_b;
        if (next_b != 2 * next_a) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
    }

    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

void spin_stress_worker(void* arg) {
    auto* wa = static_cast<CoreWorkerArg*>(arg);
    spin_stress_loop(static_cast<SpinStressCtx*>(wa->ctx));
}

// 5b. NotifMutex stress
struct NotifMutexStressCtx {
    rt::NotifMutex mutex{};
    std::uint64_t a{0};
    std::uint64_t b{0};
    std::atomic<std::uint32_t> ready{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done{0};
    std::atomic<std::uint32_t> errors{0};
    std::uint32_t iters{300};
    std::uint32_t reserved{0};
};

void notif_mutex_stress_loop(NotifMutexStressCtx* ctx) noexcept {
    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }

    for (std::uint32_t i = 0; i < ctx->iters; ++i) {
        rt::ScopedLock<rt::NotifMutex> guard(ctx->mutex);
        const std::uint64_t next_a = ctx->a + 1;
        ctx->a = next_a;
        // Hold briefly so competing cores enter the slow path and wait on Notification.
        for (int p = 0; p < 200; ++p) {
            __asm__ volatile("pause" ::: "memory");
        }
        const std::uint64_t next_b = ctx->b + 3;
        ctx->b = next_b;
        if (next_b != 3 * next_a) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
    }

    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

void notif_mutex_stress_worker(void* arg) {
    auto* wa = static_cast<CoreWorkerArg*>(arg);
    notif_mutex_stress_loop(static_cast<NotifMutexStressCtx*>(wa->ctx));
}

// 5c. Parallel malloc / free / calloc / realloc / aligned_alloc stress
struct HeapStressCtx {
    std::atomic<std::uint32_t> ready{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done{0};
    std::atomic<std::uint32_t> errors{0};
    std::uint32_t iters{250};
    std::uint32_t reserved{0};
};

void heap_stress_loop(HeapStressCtx* ctx, std::uint32_t core_idx) noexcept {
    constexpr std::size_t LIVE_SLOTS = 8;
    void* ptrs[LIVE_SLOTS]{};
    std::size_t sizes[LIVE_SLOTS]{};
    std::uint8_t patterns[LIVE_SLOTS]{};

    auto verify_slot = [&](std::size_t idx) -> bool {
        if (!ptrs[idx]) {
            return true;
        }
        const auto* bytes = static_cast<const std::uint8_t*>(ptrs[idx]);
        for (std::size_t k = 0; k < sizes[idx]; ++k) {
            if (bytes[k] != patterns[idx]) {
                return false;
            }
        }
        return true;
    };

    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }

    for (std::uint32_t i = 0; i < ctx->iters; ++i) {
        const std::size_t slot = i % LIVE_SLOTS;
        if (ptrs[slot]) {
            if (!verify_slot(slot)) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            }
            if ((i & 3U) == 0) {
                const std::size_t new_size = 24 + ((i * 17 + core_idx * 13) % 256);
                void* next = realloc(ptrs[slot], new_size);
                if (!next) {
                    ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
                    free(ptrs[slot]);
                    ptrs[slot] = nullptr;
                    sizes[slot] = 0;
                    continue;
                }
                const std::size_t check_len = (sizes[slot] < new_size) ? sizes[slot] : new_size;
                const auto* bytes = static_cast<const std::uint8_t*>(next);
                for (std::size_t k = 0; k < check_len; ++k) {
                    if (bytes[k] != patterns[slot]) {
                        ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
                        break;
                    }
                }
                const auto new_pat = static_cast<std::uint8_t>((core_idx * 31 + i + 1) & 0xFFU);
                std::memset(next, new_pat, new_size);
                ptrs[slot] = next;
                sizes[slot] = new_size;
                patterns[slot] = new_pat;
                continue;
            }
            free(ptrs[slot]);
            ptrs[slot] = nullptr;
            sizes[slot] = 0;
            continue;
        }

        const std::size_t req_size = 16 + ((i * 29 + core_idx * 19) % 512);
        const auto pat = static_cast<std::uint8_t>((core_idx * 53 + i * 7 + 3) & 0xFFU);
        void* p = nullptr;
        switch (i % 4) {
        case 0:
            p = malloc(req_size);
            break;
        case 1:
            p = calloc(1, req_size);
            if (p) {
                const auto* bytes = static_cast<const std::uint8_t*>(p);
                for (std::size_t k = 0; k < req_size; ++k) {
                    if (bytes[k] != 0) {
                        ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
                        break;
                    }
                }
            }
            break;
        case 2:
            p = aligned_alloc(32, req_size);
            if (p && (reinterpret_cast<std::uintptr_t>(p) % 32) != 0) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            }
            break;
        default:
            p = aligned_alloc(64, req_size);
            if (p && (reinterpret_cast<std::uintptr_t>(p) % 64) != 0) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            }
            break;
        }

        if (!p) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            continue;
        }
        std::memset(p, pat, req_size);
        ptrs[slot] = p;
        sizes[slot] = req_size;
        patterns[slot] = pat;
    }

    for (std::size_t s = 0; s < LIVE_SLOTS; ++s) {
        if (ptrs[s]) {
            if (!verify_slot(s)) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            }
            free(ptrs[s]);
        }
    }

    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

void heap_stress_worker(void* arg) {
    auto* wa = static_cast<CoreWorkerArg*>(arg);
    heap_stress_loop(static_cast<HeapStressCtx*>(wa->ctx), wa->core_idx);
}

// 5d. Parallel __cxa_guard_* & Once stress
constexpr std::size_t GUARD_ROUNDS = 4;

struct GuardedPayload {
    std::uint64_t magic1;
    std::uint64_t magic2;
};

std::atomic<std::uint32_t> g_guard_ctor_calls[GUARD_ROUNDS]{};
std::atomic<std::uint32_t> g_once_calls[GUARD_ROUNDS]{};
GuardedPayload g_once_payload[GUARD_ROUNDS]{};
rt::Once g_once_flags[GUARD_ROUNDS]{};

template <std::size_t Round>
const GuardedPayload& get_guarded_static() {
    static const GuardedPayload value = []() -> GuardedPayload {
        g_guard_ctor_calls[Round].fetch_add(1, std::impl::memory_order_relaxed);
        for (int p = 0; p < 20000; ++p) {
            __asm__ volatile("pause" ::: "memory");
        }
        return GuardedPayload{
            0xC0A6A0D000000000ULL | Round,
            0xA55A123400000000ULL ^ (Round * 0x111111ULL),
        };
    }();
    return value;
}

struct GuardStressCtx {
    std::atomic<std::uint32_t> ready{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done{0};
    std::atomic<std::uint32_t> errors{0};
};

template <std::size_t Round>
void check_guard_and_once(GuardStressCtx* ctx) noexcept {
    const GuardedPayload& v = get_guarded_static<Round>();
    if (v.magic1 != (0xC0A6A0D000000000ULL | Round) ||
        v.magic2 != (0xA55A123400000000ULL ^ (Round * 0x111111ULL))) {
        ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
    }

    g_once_flags[Round].call_once([] {
        g_once_calls[Round].fetch_add(1, std::impl::memory_order_relaxed);
        for (int p = 0; p < 20000; ++p) {
            __asm__ volatile("pause" ::: "memory");
        }
        g_once_payload[Round].magic1 = 0x09CE000000000000ULL | Round;
        g_once_payload[Round].magic2 = 0x5A5A000000000000ULL ^ Round;
    });

    if (g_once_payload[Round].magic1 != (0x09CE000000000000ULL | Round) ||
        g_once_payload[Round].magic2 != (0x5A5A000000000000ULL ^ Round)) {
        ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
    }
}

void guard_stress_loop(GuardStressCtx* ctx) noexcept {
    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }

    check_guard_and_once<0>(ctx);
    check_guard_and_once<1>(ctx);
    check_guard_and_once<2>(ctx);
    check_guard_and_once<3>(ctx);

    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

void guard_stress_worker(void* arg) {
    auto* wa = static_cast<CoreWorkerArg*>(arg);
    guard_stress_loop(static_cast<GuardStressCtx*>(wa->ctx));
}

template <typename Ctx, typename WorkerFn, typename BspFn>
bool run_parallel(CpuCoreHandle (&ap_cores)[MAX_TEST_CPUS],
                  std::uint32_t cnt,
                  Ctx& ctx,
                  WorkerFn worker_fn,
                  BspFn bsp_fn) {
    CoreWorkerArg args[MAX_TEST_CPUS]{};
    SmpWorker workers[MAX_TEST_CPUS]{};

    bool started = true;
    for (std::uint32_t c = 1; c < cnt && started; ++c) {
        args[c] = {&ctx, c};
        started = (workers[c].prepare(smp_stack_va_for(c)) == 0 &&
                   workers[c].start(ap_cores[c], worker_fn, &args[c]) == 0);
    }

    bool ok = false;
    if (started) {
        const bool ready_ok = wait_until([&] {
            return ctx.ready.load(std::impl::memory_order_acquire) == cnt - 1;
        });
        if (ready_ok) {
            ctx.go.store(1, std::impl::memory_order_release);
            bsp_fn(&ctx);
        }
        const bool done_ok = wait_until([&] {
            return ctx.done.load(std::impl::memory_order_acquire) == cnt;
        });
        ok = ready_ok && done_ok &&
             ctx.errors.load(std::impl::memory_order_acquire) == 0;
    }

    for (std::uint32_t c = 1; c < cnt; ++c) {
        workers[c].destroy();
    }
    return ok;
}

void test_smp_stress(std::uint32_t arena_base) {
    std::uint32_t cnt = 0;
    std::uint32_t bsp_id = 0;
    if (!query_online_cpus(cnt, bsp_id)) {
        TEST_REPORT("OZ_RT_CORE", "SMP stress CPU count query", false);
        return;
    }
    if (cnt > MAX_TEST_CPUS) {
        cnt = MAX_TEST_CPUS;
    }

    CpuCoreHandle ap_cores[MAX_TEST_CPUS]{};
    bool cores_ok = true;
    auto cc = CpuControlHandle::root();
    for (std::uint32_t c = 1; c < cnt; ++c) {
        auto cr = cc.create_core(c);
        if (!cr.is_ok()) {
            cores_ok = false;
            break;
        }
        ap_cores[c] = std::move(cr.value());
    }

    // 5a. Spinlock stress
    SpinStressCtx spin_ctx{};
    spin_ctx.iters = (cnt >= 2) ? 2000 : 500;
    const bool spin_smp_ok =
        cores_ok &&
        run_parallel(ap_cores, cnt, spin_ctx, spin_stress_worker, spin_stress_loop) &&
        spin_ctx.a == static_cast<std::uint64_t>(cnt) * spin_ctx.iters &&
        spin_ctx.b == 2 * spin_ctx.a;
    TEST_REPORT("OZ_RT_CORE", "SMP Spinlock/ScopedLock parallel critical section", spin_smp_ok);

    // 5b. NotifMutex stress
    bool notif_smp_ok = false;
    {
        const sys::CPtr root_ram = rt::RootCSpace::encode_root_slot(CAP_RAM);
        auto sub_ram_res = rt::RootCSpace::alloc();
        auto notif_r_res = rt::RootCSpace::alloc();
        auto notif_s_res = rt::RootCSpace::alloc();

        if (cores_ok && sub_ram_res.is_ok() && notif_r_res.is_ok() && notif_s_res.is_ok()) {
            rt::OwnedCPtr sub_ram = std::move(sub_ram_res.value());
            rt::OwnedCPtr notif_r = std::move(notif_r_res.value());
            rt::OwnedCPtr notif_s = std::move(notif_s_res.value());

            const bool setup_ok =
                kproto::ram::slice(root_ram, sub_ram.cptr(), 16).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
                kproto::notif::create_send_notification(notif_r.cptr(), notif_s.cptr()).is_ok();

            if (setup_ok) {
                NotifMutexStressCtx nctx{};
                nctx.mutex.init(notif_r.cptr(), notif_s.cptr());
                nctx.iters = (cnt >= 2) ? 300 : 100;
                notif_smp_ok =
                    run_parallel(ap_cores, cnt, nctx, notif_mutex_stress_worker, notif_mutex_stress_loop) &&
                    nctx.a == static_cast<std::uint64_t>(cnt) * nctx.iters &&
                    nctx.b == 3 * nctx.a &&
                    !nctx.mutex.is_locked();
            }

            notif_s.reset();
            notif_r.reset();
            const bool reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();
            sub_ram.reset();
            notif_smp_ok = notif_smp_ok && reset_ok;
        }
    }
    const bool arena_clean = arena_all_free(arena_base, ARENA_SLOTS);
    TEST_REPORT("OZ_RT_CORE", "SMP NotifMutex heavy contention stress", notif_smp_ok && arena_clean);

    // 5d. Parallel __cxa_guard_* & Once stress
    GuardStressCtx gctx{};
    bool guard_smp_ok =
        cores_ok &&
        run_parallel(ap_cores, cnt, gctx, guard_stress_worker, guard_stress_loop);
    for (std::size_t r = 0; guard_smp_ok && r < GUARD_ROUNDS; ++r) {
        if (g_guard_ctor_calls[r].load(std::impl::memory_order_acquire) != 1 ||
            g_once_calls[r].load(std::impl::memory_order_acquire) != 1) {
            guard_smp_ok = false;
        }
    }
    TEST_REPORT("OZ_RT_CORE", "SMP parallel __cxa_guard_* static init & Once stress", guard_smp_ok);
}

void test_smp_heap_stress() {
    std::uint32_t cnt = 0;
    std::uint32_t bsp_id = 0;
    if (!query_online_cpus(cnt, bsp_id)) {
        TEST_REPORT("OZ_RT_CORE", "SMP heap stress CPU count query", false);
        return;
    }
    if (cnt > MAX_TEST_CPUS) {
        cnt = MAX_TEST_CPUS;
    }

    CpuCoreHandle ap_cores[MAX_TEST_CPUS]{};
    bool cores_ok = true;
    auto cc = CpuControlHandle::root();
    for (std::uint32_t c = 1; c < cnt; ++c) {
        auto cr = cc.create_core(c);
        if (!cr.is_ok()) {
            cores_ok = false;
            break;
        }
        ap_cores[c] = std::move(cr.value());
    }

    // 5c. Parallel malloc / free / calloc / realloc / aligned_alloc stress.
    // Run on the restored ktest RootCSpace so any new PT slots allocated by heap_acquire_pages
    // come from slots 1..199 rather than a temporary LegacyArenaGuard window.
    HeapStressCtx hctx{};
    hctx.iters = (cnt >= 2) ? 250 : 120;
    const bool heap_smp_ok =
        cores_ok &&
        run_parallel(ap_cores, cnt, hctx, heap_stress_worker, [](HeapStressCtx* c) {
            heap_stress_loop(c, 0);
        });
    TEST_REPORT("OZ_RT_CORE", "SMP parallel malloc/free/calloc/realloc/aligned_alloc stress", heap_smp_ok);
}

} // namespace

void run_oz_rt_core_tests() {
    oz::sys_debug_print("\n\r--- oz_rt Core (heap, sync, __cxa_guard, init_array) Tests ---\n\r");
    test_init_array();
    test_heap_unit();
    test_cxa_guard_abi();

    {
        LegacyArenaGuard arena(ARENA_SLOTS);
        TEST_ASSERT("OZ_RT_CORE", "Allocate isolated 64-slot arena from legacy allocator", arena.is_valid());
        init_isolated_root_cspace(arena.base, arena.count);

        test_sync_primitives_single(arena.base);
        test_smp_stress(arena.base);
    }

    oz::ktest::restore_ktest_root_cspace();
    test_smp_heap_stress();
}

REGISTER_TEST_SUITE("oz_rt_core", run_oz_rt_core_tests);

} // namespace oz::ktest::rt_core
