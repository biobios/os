#include "ktest_helpers.hpp"
#include "smp_worker.hpp"
#include <oz/kproto/kproto.hpp>
#include <oz/rt/rt.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace oz::ktest::rt_cspace {
namespace {

static_assert(sizeof(rt::OwnedCPtr) == 8);
static_assert(!__is_constructible(rt::OwnedCPtr, const rt::OwnedCPtr&));
static_assert(!__is_assignable(rt::OwnedCPtr&, const rt::OwnedCPtr&));
static_assert(__is_constructible(rt::OwnedCPtr, rt::OwnedCPtr&&));
static_assert(__is_assignable(rt::OwnedCPtr&, rt::OwnedCPtr&&));
static_assert(rt::detail::cnode_bitmap_words(1) == 1);
static_assert(rt::detail::cnode_bitmap_words(4) == 1);
static_assert(rt::detail::cnode_bitmap_words(6) == 1);
static_assert(rt::detail::cnode_bitmap_words(7) == 2);
static_assert(rt::detail::cnode_bitmap_words(12) == 64);
static_assert(rt::detail::cnode_bitmap_words(14) == 256);

constexpr std::uint32_t ARENA_SLOTS = 512;
constexpr std::uint32_t MAX_TEST_CPUS = 8;
constexpr std::uint64_t RT_SMP_STACK_BASE_VA = 0x703000000000ULL;
constexpr std::uint64_t RT_SMP_STACK_STRIDE = 0x10000ULL;
constexpr std::uint64_t MAX_WAIT_SPINS = 50000000ULL;

constexpr std::uint64_t rt_stack_va_for(std::uint32_t core_id) noexcept {
    return RT_SMP_STACK_BASE_VA + static_cast<std::uint64_t>(core_id) * RT_SMP_STACK_STRIDE;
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
// 1. Weak Default, RootCSpace Init/Alloc/Contiguous, and OwnedCPtr Lifecycle
// ============================================================================

void test_root_cspace_and_owned_cptr(std::uint32_t arena_base) {
    const auto& cfg = rt::RootCSpace::default_config();
    const bool default_ok = (cfg.bitmap != nullptr &&
                             cfg.word_count == 64 &&
                             cfg.static_size_bits == 12);

    // Raw init(12) must reserve ONLY slot 0 (no hardcoded 0..249).
    const bool init_ok = rt::RootCSpace::init(12);
    const bool only_slot0_ok = init_ok &&
                               rt::RootCSpace::root_size_bits() == 12 &&
                               rt::RootCSpace::static_size_bits() == 12 &&
                               rt::RootCSpace::capacity() == 4096 &&
                               rt::RootCSpace::is_used(0) &&
                               !rt::RootCSpace::is_used(1) &&
                               !rt::RootCSpace::is_used(249) &&
                               !rt::RootCSpace::is_used(250);

    // Switch back onto isolated arena before touching kernel slots.
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);

    // Multi-word contiguous allocation (70 slots spans >= 2 words).
    const std::uint32_t contig = rt::RootCSpace::allocate_contiguous(70);
    bool contig_ok = (contig != rt::RootCSpace::INVALID_SLOT &&
                      contig >= arena_base &&
                      contig + 70 <= arena_base + ARENA_SLOTS);
    for (std::uint32_t i = 0; contig_ok && i < 70; ++i) {
        contig_ok = rt::RootCSpace::is_used(contig + i);
    }
    if (contig != rt::RootCSpace::INVALID_SLOT) {
        contig_ok = contig_ok && rt::RootCSpace::delete_range(contig, 70).is_ok();
        for (std::uint32_t i = 0; contig_ok && i < 70; ++i) {
            contig_ok = !rt::RootCSpace::is_used(contig + i);
        }
    }

    // OwnedCPtr lifecycle, move semantics, release/adopt, empty-slot & revoke safety valves.
    bool owned_ok = false;
    {
        const sys::CPtr root_ram = rt::RootCSpace::encode_root_slot(CAP_RAM);
        auto sub_ram_res = rt::RootCSpace::alloc();
        auto notif_r_res = rt::RootCSpace::alloc();
        auto notif_s_res = rt::RootCSpace::alloc();
        auto empty_res = rt::RootCSpace::alloc();
        auto revoked_res = rt::RootCSpace::alloc();

        if (sub_ram_res.is_ok() && notif_r_res.is_ok() && notif_s_res.is_ok() &&
            empty_res.is_ok() && revoked_res.is_ok()) {
            rt::OwnedCPtr sub_ram = std::move(sub_ram_res.value());
            rt::OwnedCPtr notif_r = std::move(notif_r_res.value());
            rt::OwnedCPtr notif_s = std::move(notif_s_res.value());
            rt::OwnedCPtr empty_owned = std::move(empty_res.value());
            rt::OwnedCPtr revoked_owned = std::move(revoked_res.value());

            const std::uint32_t empty_slot = rt::RootCSpace::decode_root_cptr(empty_owned.cptr());
            const std::uint32_t revoked_slot = rt::RootCSpace::decode_root_cptr(revoked_owned.cptr());
            const std::uint32_t notif_s_slot = rt::RootCSpace::decode_root_cptr(notif_s.cptr());

            // Move construct + release + adopt roundtrip.
            rt::OwnedCPtr moved_s(std::move(notif_s));
            const bool move_empty = !notif_s.is_valid() && moved_s.is_valid();
            const sys::CPtr raw_released = moved_s.release();
            const bool released_still_used = rt::RootCSpace::is_used(notif_s_slot);
            rt::OwnedCPtr adopted = rt::OwnedCPtr::adopt(raw_released);
            const bool adopt_ok = move_empty && !moved_s.is_valid() &&
                                  released_still_used && adopted.is_valid() &&
                                  adopted.cptr() == raw_released;

            // Populate kernel caps.
            const bool k_ok =
                kproto::ram::slice(root_ram, sub_ram.cptr(), 16).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
                kproto::notif::create_send_notification(notif_r.cptr(), adopted.cptr()).is_ok() &&
                kproto::cnode::copy(sys::CPTR_ROOT, revoked_owned.cptr(), adopted.cptr(),
                                    CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL)).is_ok();

            // Externally revoke the parent so revoked_owned becomes empty before reset().
            const bool rev_ok = kproto::cnode::revoke(sys::CPTR_ROOT, adopted.cptr()).is_ok();
            const bool rev_emptied = !kproto::cnode::identify(sys::CPTR_ROOT, revoked_owned.cptr()).is_ok();

            // Both empty_owned and revoked_owned must reclaim their bitmap bits cleanly.
            empty_owned.reset();
            revoked_owned.reset();
            const bool safety_valve_ok = !rt::RootCSpace::is_used(empty_slot) &&
                                         !rt::RootCSpace::is_used(revoked_slot);

            // Deleting populated cap must clear both kernel slot and bitmap bit.
            const sys::CPtr saved_s = adopted.cptr();
            adopted.reset();
            const bool del_ok = !rt::RootCSpace::is_used(notif_s_slot) &&
                                !kproto::cnode::identify(sys::CPTR_ROOT, saved_s).is_ok();

            notif_r.reset();
            const bool reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();
            sub_ram.reset();

            owned_ok = adopt_ok && k_ok && rev_ok && rev_emptied &&
                       safety_valve_ok && del_ok && reset_ok;
        }
    }

    const bool clean_ok = arena_all_free(arena_base, ARENA_SLOTS);
    TEST_REPORT("OZ_RT", "RootCSpace weak default, slot-0-only reserve, contiguous & OwnedCPtr",
                default_ok && only_slot0_ok && contig_ok && owned_ok && clean_ok);
}

// ============================================================================
// 2. Small-Size (size_bits = 6 / 4) and Bidirectional Clamping
// ============================================================================

void test_small_size_and_clamping(std::uint32_t arena_base) {
    alignas(64) std::atomic<std::uint64_t> small_bmp[1]{};
    alignas(64) std::atomic<std::uint64_t> large_bmp[64]{};

    auto check_exhaustion = [](std::uint8_t expected_root_bits, std::size_t expected_cap) -> bool {
        if (rt::RootCSpace::root_size_bits() != expected_root_bits ||
            rt::RootCSpace::capacity() != expected_cap ||
            !rt::RootCSpace::is_used(0)) {
            return false;
        }
        const sys::CPtr enc1 = rt::RootCSpace::encode_root_slot(1);
        const DecodedCptr dec1 = decode_cptr(enc1.raw);
        if (!dec1.is_valid || dec1.depth != expected_root_bits || dec1.address != 1) {
            return false;
        }
        if (rt::RootCSpace::decode_root_cptr(enc1) != 1) {
            return false;
        }
        // NOTE: Do NOT call delete_slot() on slots 1..63 here; they belong to ktest's real root CNode.
        for (std::size_t i = 1; i < expected_cap; ++i) {
            const std::uint32_t s = rt::RootCSpace::allocate_one();
            if (s != i) {
                return false;
            }
        }
        return rt::RootCSpace::allocate_one() == rt::RootCSpace::INVALID_SLOT &&
               rt::RootCSpace::allocate_contiguous(2) == rt::RootCSpace::INVALID_SLOT;
    };

    // Case A: actual = 12, static = 6 -> cap = 64, depth = 12.
    const rt::RootCNodeConfig cfg6{small_bmp, 1, 6};
    const bool case_a = rt::RootCSpace::init(12, cfg6) && check_exhaustion(12, 64);

    // Case B: actual = 6, static = 12 -> cap = 64, depth = 6.
    const rt::RootCNodeConfig cfg12{large_bmp, 64, 12};
    const bool case_b = rt::RootCSpace::init(6, cfg12) && check_exhaustion(6, 64);

    // Case C: actual = 4, static = 4 -> cap = 16, trailing bits 16..63 pre-masked.
    const rt::RootCNodeConfig cfg4{small_bmp, 1, 4};
    const bool case_c = rt::RootCSpace::init(4, cfg4) &&
                        check_exhaustion(4, 16) &&
                        (small_bmp[0].load(std::impl::memory_order_acquire) == ~std::uint64_t{0});

    // Restore RootCSpace onto the safe isolated arena window.
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);
    TEST_REPORT("OZ_RT", "RootCSpace small-size (bits 6/4) and bidirectional clamping",
                case_a && case_b && case_c);
}

// ============================================================================
// 3. SubCSpace: Guard Bits, Arena/Bitmap Strategies, and Revoke Reclamation
// ============================================================================

void test_sub_cspace_guard_and_revoke(std::uint32_t arena_base) {
    bool ok = false;
    {
        const sys::CPtr root_ram = rt::RootCSpace::encode_root_slot(CAP_RAM);
        auto sub_ram_res = rt::RootCSpace::alloc();
        auto src_r_res = rt::RootCSpace::alloc();
        auto src_s_res = rt::RootCSpace::alloc();
        auto proxy_res = rt::RootCSpace::alloc();
        auto arena_cn_res = rt::RootCSpace::alloc();
        auto bmp_cn_res = rt::RootCSpace::alloc();

        if (sub_ram_res.is_ok() && src_r_res.is_ok() && src_s_res.is_ok() &&
            proxy_res.is_ok() && arena_cn_res.is_ok() && bmp_cn_res.is_ok()) {
            rt::OwnedCPtr sub_ram = std::move(sub_ram_res.value());
            rt::OwnedCPtr src_r = std::move(src_r_res.value());
            rt::OwnedCPtr src_s = std::move(src_s_res.value());
            rt::OwnedCPtr proxy = std::move(proxy_res.value());
            rt::OwnedCPtr arena_cn = std::move(arena_cn_res.value());
            rt::OwnedCPtr bmp_cn = std::move(bmp_cn_res.value());

            const auto notif_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL);
            const std::uint32_t arena_cn_slot = rt::RootCSpace::decode_root_cptr(arena_cn.cptr());
            const std::uint32_t bmp_cn_slot = rt::RootCSpace::decode_root_cptr(bmp_cn.cptr());

            bool setup_ok =
                kproto::ram::slice(root_ram, sub_ram.cptr(), 32).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, src_r.cptr()).is_ok() &&
                kproto::notif::create_send_notification(src_r.cptr(), src_s.cptr()).is_ok() &&
                kproto::cnode::copy(sys::CPTR_ROOT, proxy.cptr(), src_s.cptr(), notif_rights).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::CNode, 6, arena_cn.cptr()).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::CNode, 6, bmp_cn.cptr()).is_ok();

            // 3a. SubCSpace<ArenaSlotStrategy> with guard (0x5, 4): depth = 12 + 4 + 6 = 22.
            bool arena_ok = false;
            if (setup_ok) {
                rt::SubCSpace<rt::ArenaSlotStrategy> sub(
                    std::move(arena_cn), 6, rt::ArenaSlotStrategy(8));
                bool guard_ok = sub.set_guard(0x5ULL, 4).is_ok() &&
                                sub.total_depth() == 22 &&
                                sub.guard_val() == 0x5ULL &&
                                sub.guard_size() == 4;

                auto c0 = sub.allocate_cptr();
                auto c1 = sub.allocate_cptr();
                bool copy_ok = c0.is_ok() && c1.is_ok() &&
                               decode_cptr(c0.value().raw).depth == 22 &&
                               kproto::cnode::copy(sys::CPTR_ROOT, c0.value(), proxy.cptr(), notif_rights).is_ok() &&
                               kproto::cnode::copy(sys::CPTR_ROOT, c1.value(), proxy.cptr(), notif_rights).is_ok();
                auto id0 = c0.is_ok() ? kproto::cnode::identify(sys::CPTR_ROOT, c0.value())
                                      : Result<CapInfo>(OzError::InvalidCptr);
                bool id_ok = id0.is_ok() &&
                             id0.value().type == static_cast<std::uint8_t>(CapType::SendNotification);

                // Revoke proxy empties all children in the Arena sub-CNode, then reset() reuses it.
                bool rev_ok = kproto::cnode::revoke(sys::CPTR_ROOT, proxy.cptr()).is_ok() &&
                              !kproto::cnode::identify(sys::CPTR_ROOT, c0.value()).is_ok() &&
                              !kproto::cnode::identify(sys::CPTR_ROOT, c1.value()).is_ok() &&
                              kproto::cnode::identify(sys::CPTR_ROOT, src_s.cptr()).is_ok();
                sub.strategy().reset();
                auto reused = sub.allocate_cptr();
                bool reuse_ok = reused.is_ok() && reused.value() == c0.value();
                arena_ok = guard_ok && copy_ok && id_ok && rev_ok && reuse_ok;
            }
            const bool arena_reclaimed = !rt::RootCSpace::is_used(arena_cn_slot);

            // 3b. SubCSpace<BitmapSlotStrategy<64>> with guard (0xB, 4) + foreign CPtr reject + revoke reclaim.
            bool bmp_ok = false;
            if (setup_ok) {
                rt::SubCSpace<rt::BitmapSlotStrategy<64>> sub(
                    std::move(bmp_cn), 6, rt::BitmapSlotStrategy<64>{});
                bool guard_ok = sub.set_guard(0xBULL, 4).is_ok() && sub.total_depth() == 22;

                auto c0 = sub.allocate_cptr();
                auto c1 = sub.allocate_cptr();
                bool copy_ok = c0.is_ok() && c1.is_ok() &&
                               kproto::cnode::copy(sys::CPTR_ROOT, c0.value(), proxy.cptr(), notif_rights).is_ok() &&
                               kproto::cnode::copy(sys::CPTR_ROOT, c1.value(), proxy.cptr(), notif_rights).is_ok();
                // Foreign root CPtr must be rejected.
                const bool reject_foreign = !sub.free_cptr(src_s.cptr());

                // Delete through guard via free_cptr() and verify immediate slot reuse.
                const bool free_ok = sub.free_cptr(c0.value()) &&
                                     !kproto::cnode::identify(sys::CPTR_ROOT, c0.value()).is_ok();
                auto c0_reuse = sub.allocate_cptr();
                const bool reuse_ok = c0_reuse.is_ok() && c0_reuse.value() == c0.value();

                // Revoke proxy leaves c1 empty in kernel; free_cptr() must still reclaim bitmap bit.
                const bool rev_ok = kproto::cnode::revoke(sys::CPTR_ROOT, proxy.cptr()).is_ok() &&
                                    sub.free_cptr(c1.value()) &&
                                    sub.free_cptr(c0_reuse.value()) &&
                                    !sub.strategy().is_used(0) &&
                                    !sub.strategy().is_used(1);
                bmp_ok = guard_ok && copy_ok && reject_foreign && free_ok && reuse_ok && rev_ok;
            }
            const bool bmp_reclaimed = !rt::RootCSpace::is_used(bmp_cn_slot);

            // 3c. Non-64-multiple BitmapSlotStrategy<16> exhaustion & reuse.
            rt::BitmapSlotStrategy<16> tiny_bmp;
            bool tiny_ok = true;
            for (std::uint32_t i = 0; i < 16; ++i) {
                if (tiny_bmp.allocate_slot() != i) {
                    tiny_ok = false;
                    break;
                }
            }
            tiny_ok = tiny_ok && tiny_bmp.is_full() &&
                      tiny_bmp.allocate_slot() == rt::RootCSpace::INVALID_SLOT;
            tiny_bmp.free_slot(sys::CPTR_NULL, 5, sys::CPTR_NULL);
            tiny_ok = tiny_ok && !tiny_bmp.is_full() && tiny_bmp.allocate_slot() == 5;

            proxy.reset();
            src_s.reset();
            src_r.reset();
            const bool reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();
            sub_ram.reset();

            ok = setup_ok && arena_ok && arena_reclaimed && bmp_ok && bmp_reclaimed &&
                 tiny_ok && reset_ok;
        }
    }

    const bool clean_ok = arena_all_free(arena_base, ARENA_SLOTS);
    TEST_REPORT("OZ_RT", "SubCSpace guard bits, Arena/Bitmap strategies, and Revoke reclamation",
                ok && clean_ok);
}

// ============================================================================
// 4. SMP Multi-Core Concurrency Stress (RootCSpace / OwnedCPtr / SubCSpace)
// ============================================================================

struct CoreWorkerArg {
    void*         ctx{nullptr};
    std::uint32_t core_idx{0};
};

struct RootStressCtx {
    sys::CPtr                  static_src{sys::CPTR_NULL};
    sys::CPtr                  revoke_proxy{sys::CPTR_NULL};
    std::atomic<std::uint32_t> ready{0};
    std::atomic<std::uint32_t> go{0};
    std::atomic<std::uint32_t> done{0};
    std::atomic<std::uint32_t> errors{0};
    std::uint32_t              iters{120};
    std::uint32_t              reserved{0};
};

void root_stress_loop(RootStressCtx* ctx, std::uint32_t core_idx) noexcept {
    const auto notif_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL);
    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }

    for (std::uint32_t i = 0; i < ctx->iters; ++i) {
        // 1. OwnedCPtr alloc + copy + identify + destroy (ABA safety check).
        {
            auto owned_res = rt::RootCSpace::alloc();
            if (!owned_res.is_ok()) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
                continue;
            }
            rt::OwnedCPtr owned = std::move(owned_res.value());
            if (!kproto::cnode::copy(sys::CPTR_ROOT, owned.cptr(), ctx->static_src, notif_rights).is_ok()) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            } else {
                auto id = kproto::cnode::identify(sys::CPTR_ROOT, owned.cptr());
                if (!id.is_ok() ||
                    id.value().type != static_cast<std::uint8_t>(CapType::SendNotification)) {
                    ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
                }
            }
        }

        // 2. Contiguous 4-slot allocate + delete_range.
        if ((i & 3U) == 0) {
            const std::uint32_t start = rt::RootCSpace::allocate_contiguous(4);
            if (start == rt::RootCSpace::INVALID_SLOT ||
                !rt::RootCSpace::delete_range(start, 4).is_ok()) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            }
        }

        // 3. Concurrent parent Revoke vs OwnedCPtr destruction.
        if (core_idx == 0 && (i & 7U) == 0) {
            if (!kproto::cnode::revoke(sys::CPTR_ROOT, ctx->revoke_proxy).is_ok()) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            }
        } else {
            auto rev_owned_res = rt::RootCSpace::alloc();
            if (!rev_owned_res.is_ok()) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            } else {
                rt::OwnedCPtr rev_owned = std::move(rev_owned_res.value());
                if (!kproto::cnode::copy(sys::CPTR_ROOT, rev_owned.cptr(), ctx->revoke_proxy, notif_rights).is_ok()) {
                    ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
                }
                // Destructor must succeed even if core 0 revoked the slot concurrently.
            }
        }
    }

    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

void root_stress_worker(void* arg) {
    auto* wa = static_cast<CoreWorkerArg*>(arg);
    root_stress_loop(static_cast<RootStressCtx*>(wa->ctx), wa->core_idx);
}

struct SubStressCtx {
    rt::SubCSpace<rt::BitmapSlotStrategy<128>>* sub{nullptr};
    sys::CPtr                                   static_src{sys::CPTR_NULL};
    std::atomic<std::uint32_t>                  ready{0};
    std::atomic<std::uint32_t>                  go{0};
    std::atomic<std::uint32_t>                  done{0};
    std::atomic<std::uint32_t>                  errors{0};
    std::uint32_t                               iters{120};
    std::uint32_t                               reserved{0};
};

void sub_stress_loop(SubStressCtx* ctx) noexcept {
    const auto notif_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL);
    ctx->ready.fetch_add(1, std::impl::memory_order_release);
    while (ctx->go.load(std::impl::memory_order_acquire) == 0) {
        __asm__ volatile("pause" ::: "memory");
    }

    for (std::uint32_t i = 0; i < ctx->iters; ++i) {
        auto cptr_res = ctx->sub->allocate_cptr();
        if (!cptr_res.is_ok()) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            continue;
        }
        const sys::CPtr cptr = cptr_res.value();
        if (!kproto::cnode::copy(sys::CPTR_ROOT, cptr, ctx->static_src, notif_rights).is_ok()) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        } else {
            auto id = kproto::cnode::identify(sys::CPTR_ROOT, cptr);
            if (!id.is_ok() ||
                id.value().type != static_cast<std::uint8_t>(CapType::SendNotification)) {
                ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
            }
        }
        if (!ctx->sub->free_cptr(cptr)) {
            ctx->errors.fetch_add(1, std::impl::memory_order_relaxed);
        }
    }

    ctx->done.fetch_add(1, std::impl::memory_order_release);
}

void sub_stress_worker(void* arg) {
    auto* wa = static_cast<CoreWorkerArg*>(arg);
    sub_stress_loop(static_cast<SubStressCtx*>(wa->ctx));
}

void test_smp_concurrency(std::uint32_t arena_base) {
    std::uint32_t cnt = 0;
    std::uint32_t bsp_id = 0;
    const bool cpu_query_ok = query_online_cpus(cnt, bsp_id);
    if (!cpu_query_ok) {
        TEST_REPORT("OZ_RT", "SMP concurrency stress CPU count query", false);
        return;
    }
    if (cnt > MAX_TEST_CPUS) {
        cnt = MAX_TEST_CPUS;
    }

    const sys::CPtr root_ram = rt::RootCSpace::encode_root_slot(CAP_RAM);
    const auto notif_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL);

    bool root_smp_ok = false;
    bool sub_smp_ok = false;
    {
        auto sub_ram_res = rt::RootCSpace::alloc();
        auto src_r_res = rt::RootCSpace::alloc();
        auto src_s_res = rt::RootCSpace::alloc();
        auto proxy_res = rt::RootCSpace::alloc();
        auto sub_cn_res = rt::RootCSpace::alloc();

        if (sub_ram_res.is_ok() && src_r_res.is_ok() && src_s_res.is_ok() &&
            proxy_res.is_ok() && sub_cn_res.is_ok()) {
            rt::OwnedCPtr sub_ram = std::move(sub_ram_res.value());
            rt::OwnedCPtr src_r = std::move(src_r_res.value());
            rt::OwnedCPtr src_s = std::move(src_s_res.value());
            rt::OwnedCPtr proxy = std::move(proxy_res.value());
            rt::OwnedCPtr sub_cn = std::move(sub_cn_res.value());

            const bool setup_ok =
                kproto::ram::slice(root_ram, sub_ram.cptr(), 32).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, src_r.cptr()).is_ok() &&
                kproto::notif::create_send_notification(src_r.cptr(), src_s.cptr()).is_ok() &&
                kproto::cnode::copy(sys::CPTR_ROOT, proxy.cptr(), src_s.cptr(), notif_rights).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::CNode, 7, sub_cn.cptr()).is_ok();

            if (setup_ok) {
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

                // 4a. RootCSpace + OwnedCPtr + contiguous + concurrent Revoke stress.
                if (cores_ok) {
                    RootStressCtx rctx{};
                    rctx.static_src = src_s.cptr();
                    rctx.revoke_proxy = proxy.cptr();
                    rctx.iters = (cnt >= 2) ? 120 : 64;
                    CoreWorkerArg rargs[MAX_TEST_CPUS]{};
                    SmpWorker rworkers[MAX_TEST_CPUS]{};

                    bool started = true;
                    for (std::uint32_t c = 1; c < cnt && started; ++c) {
                        rargs[c] = {&rctx, c};
                        started = (rworkers[c].prepare(rt_stack_va_for(c)) == 0 &&
                                   rworkers[c].start(ap_cores[c], root_stress_worker, &rargs[c]) == 0);
                    }
                    if (started) {
                        const bool ready_ok = wait_until([&] {
                            return rctx.ready.load(std::impl::memory_order_acquire) == cnt - 1;
                        });
                        if (ready_ok) {
                            rctx.go.store(1, std::impl::memory_order_release);
                            root_stress_loop(&rctx, 0);
                        }
                        const bool done_ok = wait_until([&] {
                            return rctx.done.load(std::impl::memory_order_acquire) == cnt;
                        });
                        root_smp_ok = ready_ok && done_ok &&
                                      rctx.errors.load(std::impl::memory_order_acquire) == 0;
                    }
                    for (std::uint32_t c = 1; c < cnt; ++c) {
                        rworkers[c].destroy();
                    }
                }

                // 4b. Guarded SubCSpace<BitmapSlotStrategy<128>> concurrent alloc/copy/identify/free.
                if (cores_ok) {
                    rt::SubCSpace<rt::BitmapSlotStrategy<128>> sub(
                        std::move(sub_cn), 7, rt::BitmapSlotStrategy<128>{});
                    const bool guard_ok = sub.set_guard(0x3ULL, 4).is_ok();
                    if (guard_ok) {
                        SubStressCtx sctx{};
                        sctx.sub = &sub;
                        sctx.static_src = src_s.cptr();
                        sctx.iters = (cnt >= 2) ? 120 : 64;
                        CoreWorkerArg sargs[MAX_TEST_CPUS]{};
                        SmpWorker sworkers[MAX_TEST_CPUS]{};

                        bool started = true;
                        for (std::uint32_t c = 1; c < cnt && started; ++c) {
                            sargs[c] = {&sctx, c};
                            started = (sworkers[c].prepare(rt_stack_va_for(c)) == 0 &&
                                       sworkers[c].start(ap_cores[c], sub_stress_worker, &sargs[c]) == 0);
                        }
                        if (started) {
                            const bool ready_ok = wait_until([&] {
                                return sctx.ready.load(std::impl::memory_order_acquire) == cnt - 1;
                            });
                            if (ready_ok) {
                                sctx.go.store(1, std::impl::memory_order_release);
                                sub_stress_loop(&sctx);
                            }
                            const bool done_ok = wait_until([&] {
                                return sctx.done.load(std::impl::memory_order_acquire) == cnt;
                            });
                            bool all_reclaimed = true;
                            for (std::uint32_t i = 0; i < 128; ++i) {
                                if (sub.strategy().is_used(i)) {
                                    all_reclaimed = false;
                                    break;
                                }
                            }
                            sub_smp_ok = ready_ok && done_ok && all_reclaimed &&
                                         sctx.errors.load(std::impl::memory_order_acquire) == 0;
                        }
                        for (std::uint32_t c = 1; c < cnt; ++c) {
                            sworkers[c].destroy();
                        }
                    }
                }
            }

            sub_cn.reset();
            proxy.reset();
            src_s.reset();
            src_r.reset();
            const bool reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();
            sub_ram.reset();
            root_smp_ok = root_smp_ok && reset_ok;
            sub_smp_ok = sub_smp_ok && reset_ok;
        }
    }

    const bool clean_ok = arena_all_free(arena_base, ARENA_SLOTS);
    TEST_REPORT("OZ_RT", "SMP RootCSpace/OwnedCPtr parallel alloc, contiguous & Revoke race",
                root_smp_ok && clean_ok);
    TEST_REPORT("OZ_RT", "SMP SubCSpace<BitmapSlotStrategy<128>> guarded parallel alloc/free",
                sub_smp_ok && clean_ok);
}

} // namespace

void run_oz_rt_cspace_tests() {
    oz::sys_debug_print("\n\r--- oz_rt RootCSpace / OwnedCPtr / SubCSpace Tests ---\n\r");
    LegacyArenaGuard arena(ARENA_SLOTS);
    TEST_ASSERT("OZ_RT", "Allocate isolated 512-slot arena from legacy allocator", arena.is_valid());

    init_isolated_root_cspace(arena.base, arena.count);
    test_root_cspace_and_owned_cptr(arena.base);
    test_small_size_and_clamping(arena.base);
    test_sub_cspace_guard_and_revoke(arena.base);
    test_smp_concurrency(arena.base);
    oz::ktest::restore_ktest_root_cspace();
}

REGISTER_TEST_SUITE("oz_rt_cspace", run_oz_rt_cspace_tests);

} // namespace oz::ktest::rt_cspace
