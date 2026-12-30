#include "ktest_helpers.hpp"
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/kproto.hpp>
#include <oz/rt/rt.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

namespace oz::ktest::oz_ipc_test {
namespace {

constexpr std::uint32_t ARENA_SLOTS = 128;

// Compile-time checks for payload constraints and struct layouts.
struct Payload48 {
    std::uint64_t w[6]{};
};
struct Payload40 {
    std::uint64_t w[5]{};
};
struct Payload41 {
    std::uint8_t b[41]{};
};
struct Payload49 {
    std::uint8_t b[49]{};
};
struct Payload13 {
    std::uint8_t b[13]{};
};
struct NonTrivial {
    std::uint64_t v{0};
    NonTrivial() = default;
    ~NonTrivial() {} // NOLINT(modernize-use-equals-default)
};

static_assert(ipc::InlinePayload<std::uint8_t>);
static_assert(ipc::InlinePayload<Payload13>);
static_assert(ipc::InlinePayload<Payload40>);
static_assert(ipc::InlinePayload<Payload48>);
static_assert(!ipc::InlinePayload<Payload49>);
static_assert(!ipc::InlinePayload<void>);
static_assert(!ipc::InlinePayload<NonTrivial>);

static_assert(ipc::CapInlinePayload<std::uint8_t>);
static_assert(ipc::CapInlinePayload<Payload13>);
static_assert(ipc::CapInlinePayload<Payload40>);
static_assert(!ipc::CapInlinePayload<Payload41>);
static_assert(!ipc::CapInlinePayload<Payload48>);
static_assert(!ipc::CapInlinePayload<void>);
static_assert(!ipc::CapInlinePayload<NonTrivial>);

static_assert(sizeof(ipc::CallReply) == 56);
static_assert(sizeof(ipc::IncomingMessage) == 64);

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
    LegacyArenaGuard(LegacyArenaGuard&&) = delete;
    LegacyArenaGuard& operator=(LegacyArenaGuard&&) = delete;

    [[nodiscard]] bool is_valid() const noexcept {
        return base != CSpaceSlotAllocator::INVALID_SLOT && count > 0;
    }
};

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

std::size_t count_used_in_arena(std::uint32_t arena_base,
                                 std::uint32_t arena_count) noexcept {
    std::size_t count = 0;
    for (std::uint32_t i = 0; i < arena_count; ++i) {
        if (rt::RootCSpace::is_used(arena_base + i)) {
            ++count;
        }
    }
    return count;
}

std::uint32_t find_first_free_in_arena(std::uint32_t arena_base,
                                       std::uint32_t arena_count) noexcept {
    for (std::uint32_t i = 0; i < arena_count; ++i) {
        if (!rt::RootCSpace::is_used(arena_base + i)) {
            return arena_base + i;
        }
    }
    return rt::RootCSpace::INVALID_SLOT;
}

bool make_worker(sys::CPtr sub_ram,
                 void (*entry)(),
                 std::uint8_t* stack_buf,
                 std::size_t stack_size,
                 rt::OwnedCPtr& out_tcb,
                 rt::OwnedCPtr& out_sched) noexcept {
    auto tcb_res = rt::RootCSpace::alloc();
    auto sched_res = rt::RootCSpace::alloc();
    if (!tcb_res.is_ok() || !sched_res.is_ok()) {
        return false;
    }
    rt::OwnedCPtr tcb = std::move(tcb_res.value());
    rt::OwnedCPtr sched = std::move(sched_res.value());
    const sys::CPtr self_cspace{encode_root_slot(CAP_SELF_CSPACE, 12)};
    const sys::CPtr self_vspace{encode_root_slot(CAP_SELF_VSPACE, 12)};
    const bool ok =
        kproto::ram::retype(sub_ram, CapType::TCB, 0, tcb.cptr()).is_ok() &&
        kproto::ram::retype(sub_ram, CapType::SchedNode, 0, sched.cptr()).is_ok() &&
        kproto::tcb::set_cspace(tcb.cptr(), self_cspace).is_ok() &&
        kproto::tcb::set_vspace(tcb.cptr(), self_vspace).is_ok() &&
        kproto::tcb::set_context(
            tcb.cptr(),
            reinterpret_cast<std::uint64_t>(entry),
            reinterpret_cast<std::uint64_t>(stack_buf) + stack_size)
            .is_ok() &&
        kproto::tcb::bind_sched_node(tcb.cptr(), sched.cptr()).is_ok();
    if (!ok) {
        return false;
    }
    out_tcb = std::move(tcb);
    out_sched = std::move(sched);
    return true;
}

void park_worker(sys::CPtr self_tcb) noexcept {
    (void)kproto::tcb::unbind_sched_node(self_tcb);
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}

sys::CPtr root_ram_cptr() noexcept {
    return sys::CPtr{encode_root_slot(CAP_RAM, 12)};
}

sys::CPtr root_sched_cptr() noexcept {
    return sys::CPtr{encode_root_slot(CAP_ROOT_SCHED_NODE, 12)};
}

alignas(16) std::uint8_t g_srv_stack[16384];
alignas(16) std::uint8_t g_cli_stack[16384];

// ============================================================================
// Group 1: Compile-time concepts & pack / unpack codec
// ============================================================================

void test_concepts_and_codec() {
    Payload48 p48{{
        0x1111222233334444ULL,
        0x5555666677778888ULL,
        0x9999AAAABBBBCCCCULL,
        0xDDDDEEEEFFFF0001ULL,
        0x0123456789ABCDEFULL,
        0xFEDCBA9876543210ULL,
    }};
    const sys::Message m48 = ipc::pack(p48);
    const auto u48 = ipc::unpack<Payload48>(m48);
    bool p48_ok = (m48.cap_mode == IpcSendCapMode::NONE && m48.send_cap.is_null());
    for (int i = 0; i < 6; ++i) {
        p48_ok = p48_ok && (u48.w[i] == p48.w[i]);
    }

    // 13-byte payload must strictly zero unused tail bytes in data[1..5].
    Payload13 p13{};
    for (std::uint8_t i = 0; i < 13; ++i) {
        p13.b[i] = static_cast<std::uint8_t>(0xA0U + i);
    }
    const sys::Message m13 = ipc::pack(p13);
    const auto u13 = ipc::unpack<Payload13>(m13);
    bool p13_ok = (std::memcmp(u13.b, p13.b, sizeof(p13.b)) == 0);
    p13_ok = p13_ok && ((m13.data[1] >> 40) == 0);
    for (int i = 2; i < 6; ++i) {
        p13_ok = p13_ok && (m13.data[i] == 0);
    }

    // 40-byte payload with cap & cap-only.
    Payload40 p40{{10, 20, 30, 40, 50}};
    const sys::CPtr fake_cap{encode_root_slot(123, 12)};
    const sys::Message m40 = ipc::pack_with_cap(p40, fake_cap, IpcSendCapMode::COPY_REVOKE);
    const auto u40 = ipc::try_unpack<Payload40>(m40);
    const sys::Message mcap = ipc::pack_cap_only(fake_cap, IpcSendCapMode::COPY);
    bool cap_pack_ok = m40.cap_mode == IpcSendCapMode::COPY_REVOKE &&
                       m40.send_cap == fake_cap &&
                       m40.data[5] == 0 &&
                       u40.is_ok() &&
                       std::memcmp(u40.value().w, p40.w, sizeof(p40.w)) == 0 &&
                       mcap.cap_mode == IpcSendCapMode::COPY &&
                       mcap.send_cap == fake_cap &&
                       mcap.data[0] == 0 && mcap.data[5] == 0;

    // try_unpack must reject 48-byte payload whenever a cap is attached.
    sys::Reply rep_cap{};
    rep_cap.has_cap = true;
    sys::Incoming inc_cap{};
    inc_cap.has_cap = true;
    ipc::CallReply crep_no_cap{};
    ipc::IncomingMessage imsg_no_cap{};
    const bool reject_ok =
        ipc::try_unpack<Payload48>(m40).error() == OzError::BufferTooSmall &&
        ipc::try_unpack<Payload48>(rep_cap).error() == OzError::BufferTooSmall &&
        ipc::try_unpack<Payload48>(inc_cap).error() == OzError::BufferTooSmall &&
        ipc::try_unpack<Payload48>(m48).is_ok() &&
        crep_no_cap.try_unpack<Payload48>().is_ok() &&
        imsg_no_cap.try_unpack<Payload48>().is_ok();

    TEST_REPORT("OZ_IPC", "Concepts, 48B/13B/40B+cap pack/unpack & try_unpack cap guard",
                p48_ok && p13_ok && cap_pack_ok && reject_ok);
}

// ============================================================================
// Group 2: oz::sys::reply_recv Phase 1 vs Phase 2 out_reply_completed flag
// ============================================================================

struct PhaseFlagCtx {
    sys::CPtr         ep_r{sys::CPTR_NULL};
    sys::CPtr         send_cap{sys::CPTR_NULL};
    sys::CPtr         srv_tcb{sys::CPTR_NULL};
    bool              p1_err_ok{false};
    bool              p1_flag_false{false};
    bool              p2_err_ok{false};
    bool              p2_flag_true{false};
};

PhaseFlagCtx g_phase_ctx{};

void phase_flag_server() {
    auto& ctx = g_phase_ctx;
    auto inc = sys::recv(ctx.ep_r);
    if (inc.is_ok()) {
        // Attempt cap-bearing reply to client without GRANT/GRANT_REPLY -> Phase 1 error.
        const sys::Message bad_rep = ipc::pack_cap_only(ctx.send_cap, IpcSendCapMode::COPY);
        bool done1 = true;
        auto r1 = sys::reply_recv(ctx.ep_r, bad_rep, sys::CPTR_NULL, true, &done1);
        ctx.p1_err_ok = (!r1.is_ok() && r1.error() == OzError::PermissionDenied);
        ctx.p1_flag_false = !done1;

        // Recover with cap-less nonblock reply_recv -> Phase 2 WouldBlock with reply_done=true.
        const Payload48 ok_payload{{0xC0DEC0DEULL, 1, 2, 3, 4, 5}};
        bool done2 = false;
        auto r2 = sys::reply_recv(ctx.ep_r, ipc::pack(ok_payload), sys::CPTR_NULL, true, &done2);
        ctx.p2_err_ok = (!r2.is_ok() && r2.error() == OzError::WouldBlock);
        ctx.p2_flag_true = done2;
    }
    park_worker(ctx.srv_tcb);
}

void test_reply_recv_phase_flag(std::uint32_t arena_base) {
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);
    bool ok = false;
    {
        rt::OwnedCPtr sub_ram = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_s_nogrant = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_s = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr srv_tcb{};
        rt::OwnedCPtr srv_sched{};

        const bool setup =
            kproto::ram::slice(root_ram_cptr(), sub_ram.cptr(), 32).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvEndpoint, 0, ep_r.cptr()).is_ok() &&
            kproto::ipc::create_send_endpoint(
                ep_r.cptr(), ep_s_nogrant.cptr(),
                CapRights::for_endpoint(SlotRights::ALL, CommRights::NONE))
                .is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
            kproto::notif::create_send_notification(notif_r.cptr(), notif_s.cptr()).is_ok() &&
            make_worker(sub_ram.cptr(), phase_flag_server, g_srv_stack, sizeof(g_srv_stack),
                        srv_tcb, srv_sched);
        if (setup) {
            g_phase_ctx = PhaseFlagCtx{
                .ep_r     = ep_r.cptr(),
                .send_cap = notif_s.cptr(),
                .srv_tcb  = srv_tcb.cptr(),
            };
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            auto rep = ipc::call<Payload48>(ep_s_nogrant.cptr(), ipc::pack(std::uint64_t{7}));
            // Yield back so the server stores r2's result after reply_recv returns to client.
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            ok = g_phase_ctx.p1_err_ok && g_phase_ctx.p1_flag_false &&
                 g_phase_ctx.p2_err_ok && g_phase_ctx.p2_flag_true &&
                 rep.is_ok() && rep.value().w[0] == 0xC0DEC0DEULL && rep.value().w[5] == 5;
        }
        (void)kproto::tcb::unbind_sched_node(srv_tcb.cptr());
        srv_sched.reset();
        srv_tcb.reset();
        notif_s.reset();
        notif_r.reset();
        ep_s_nogrant.reset();
        ep_r.reset();
        ok = ok && kproto::ram::reset(sub_ram.cptr()).is_ok();
        sub_ram.reset();
    }
    const bool clean = arena_all_free(arena_base, ARENA_SLOTS);
    TEST_REPORT("OZ_IPC", "oz::sys::reply_recv out_reply_completed distinguishes Phase 1 vs Phase 2",
                ok && clean);
}

// ============================================================================
// Group 3: End-to-end call / call_recv_cap + ServerLoop
// ============================================================================

constexpr std::uint64_t BADGE_A = 0xFEDCBA9876543210ULL;
constexpr std::uint64_t BADGE_B = 0x42ULL;

struct E2ECtx {
    sys::CPtr     ep_r{sys::CPTR_NULL};
    sys::CPtr     srv_tcb{sys::CPTR_NULL};
    sys::CPtr     notif_r{sys::CPTR_NULL};
    std::uint32_t arena_base{0};
    std::uint32_t step{0};
    std::size_t   step1_used{0};
    std::size_t   step2_used{0};
    OzError       loop_err{OzError::SystemError};
    std::uint32_t owned_reply_slot{rt::RootCSpace::INVALID_SLOT};
    std::uint32_t held_revoke_slot{rt::RootCSpace::INVALID_SLOT};
    rt::OwnedCPtr held_revoke_cap{};
    bool          steps_ok{true};
    bool          dropped_cap_ok{false};
    bool          revoke_cap_moved_ok{false};
    bool          srv_bitmap_reclaimed{false};
};

E2ECtx g_e2e_ctx{};

void e2e_server() {
    auto& ctx = g_e2e_ctx;
    ipc::ServerLoop loop(ctx.ep_r, /*accept_cap=*/true);
    ctx.loop_err = loop.run([&](ipc::IncomingMessage& req) -> ipc::ReplyMessage {
        ++ctx.step;
        if (ctx.step == 1 || ctx.step == 2) {
            // 48B roundtrip with two distinct arbitrary badges; no cap attached.
            const std::size_t used = count_used_in_arena(ctx.arena_base, ARENA_SLOTS);
            if (ctx.step == 1) {
                ctx.step1_used = used;
            } else {
                ctx.step2_used = used;
            }
            auto p = req.try_unpack<Payload48>();
            const std::uint64_t expected_badge = (ctx.step == 1) ? BADGE_A : BADGE_B;
            if (req.badge != expected_badge || req.has_cap() || !p.is_ok()) {
                ctx.steps_ok = false;
                return ipc::ReplyMessage::empty(true);
            }
            Payload48 out = p.value();
            for (int i = 0; i < 6; ++i) {
                out.w[i] ^= req.badge;
            }
            return ipc::ReplyMessage::from_payload(out);
        }
        if (ctx.step == 3) {
            // 40B + COPY cap intentionally dropped by handler (RAII cleanup check).
            auto p = req.try_unpack<Payload40>();
            auto id = kproto::cnode::identify(sys::CPTR_ROOT, req.received_cap.cptr());
            ctx.dropped_cap_ok = (req.badge == BADGE_A && req.has_cap() && p.is_ok() &&
                                  p.value().w[0] == 0x3333ULL && p.value().w[4] == 0x7777ULL &&
                                  id.is_ok() &&
                                  id.value().type == static_cast<std::uint8_t>(CapType::SendNotification));
            return ipc::ReplyMessage::from_payload(std::uint64_t{0x3030ULL});
        }
        if (ctx.step == 4) {
            // 40B + COPY_REVOKE cap moved into owned cap reply with COPY_DELETE.
            auto p = req.try_unpack<Payload40>();
            auto child_res = rt::RootCSpace::alloc();
            if (!req.has_cap() || !p.is_ok() || req.badge != BADGE_B || !child_res.is_ok()) {
                ctx.steps_ok = false;
                return ipc::ReplyMessage::empty(true);
            }
            rt::OwnedCPtr reply_cap = std::move(child_res.value());
            ctx.owned_reply_slot = rt::RootCSpace::decode_root_cptr(reply_cap.cptr());
            const bool created =
                kproto::notif::create_send_notification(ctx.notif_r, reply_cap.cptr()).is_ok();
            ctx.revoke_cap_moved_ok = created && p.value().w[0] == 0x4444ULL;
            // Hold received COPY_REVOKE cap until reply triggers kernel auto-revoke.
            ctx.held_revoke_slot = rt::RootCSpace::decode_root_cptr(req.received_cap.cptr());
            ctx.held_revoke_cap = std::move(req.received_cap);
            Payload40 out{{0x4040ULL, 0, 0, 0, 0x4044ULL}};
            return ipc::ReplyMessage::with_owned_cap(out, std::move(reply_cap),
                                                     IpcSendCapMode::COPY_DELETE);
        }
        if (ctx.step == 5) {
            // Step 4's reply_recv has now returned in ServerLoop and reset owned_cap.
            ctx.srv_bitmap_reclaimed = (ctx.owned_reply_slot != rt::RootCSpace::INVALID_SLOT &&
                                        !rt::RootCSpace::is_used(ctx.owned_reply_slot));
            // call_recv_cap where server sends NO cap, then stop_loop=true exits cleanly.
            auto p = req.try_unpack<std::uint64_t>();
            if (req.badge != BADGE_A || req.has_cap() || !p.is_ok() || p.value() != 0x5555ULL) {
                ctx.steps_ok = false;
            }
            return ipc::ReplyMessage::from_payload(std::uint64_t{0x5050ULL}, /*stop=*/true);
        }
        ctx.steps_ok = false;
        return ipc::ReplyMessage::empty(true);
    });
    park_worker(ctx.srv_tcb);
}

void test_e2e_call_and_server_loop(std::uint32_t arena_base) {
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);
    bool ok = false;
    {
        rt::OwnedCPtr sub_ram = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_base = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_a = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_b = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_s = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_copy_revoke_src = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr srv_tcb{};
        rt::OwnedCPtr srv_sched{};

        const auto ep_rights = CapRights::for_endpoint(SlotRights::ALL, CommRights::ALL);
        const bool setup =
            kproto::ram::slice(root_ram_cptr(), sub_ram.cptr(), 32).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvEndpoint, 0, ep_r.cptr()).is_ok() &&
            kproto::ipc::create_send_endpoint(ep_r.cptr(), ep_base.cptr(), ep_rights).is_ok() &&
            kproto::cnode::mint(sys::CPTR_ROOT, ep_a.cptr(), ep_base.cptr(), ep_rights, BADGE_A).is_ok() &&
            kproto::cnode::mint(sys::CPTR_ROOT, ep_b.cptr(), ep_base.cptr(), ep_rights, BADGE_B).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
            kproto::notif::create_send_notification(notif_r.cptr(), notif_s.cptr()).is_ok() &&
            kproto::notif::create_send_notification(notif_r.cptr(), notif_copy_revoke_src.cptr()).is_ok() &&
            make_worker(sub_ram.cptr(), e2e_server, g_srv_stack, sizeof(g_srv_stack),
                        srv_tcb, srv_sched);

        if (setup) {
            g_e2e_ctx = E2ECtx{
                .ep_r       = ep_r.cptr(),
                .srv_tcb    = srv_tcb.cptr(),
                .notif_r    = notif_r.cptr(),
                .arena_base = arena_base,
            };
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);

            // Step 1 & 2: 48B roundtrips with arbitrary badges A & B.
            Payload48 req1{{1, 2, 3, 4, 5, 6}};
            auto rep1 = ipc::call<Payload48>(ep_a.cptr(), ipc::pack(req1));
            Payload48 req2{{10, 20, 30, 40, 50, 60}};
            auto rep2 = ipc::call<Payload48>(ep_b.cptr(), ipc::pack(req2));
            bool r12_ok = rep1.is_ok() && rep2.is_ok();
            for (int i = 0; r12_ok && i < 6; ++i) {
                r12_ok = (rep1.value().w[i] == (req1.w[i] ^ BADGE_A)) &&
                         (rep2.value().w[i] == (req2.w[i] ^ BADGE_B));
            }

            // Step 3: 40B + COPY cap dropped by handler.
            Payload40 req3{{0x3333ULL, 0, 0, 0, 0x7777ULL}};
            auto rep3 = ipc::call<std::uint64_t>(
                ep_a.cptr(), ipc::pack_with_cap(req3, notif_s.cptr(), IpcSendCapMode::COPY));
            const bool r3_ok = rep3.is_ok() && rep3.value() == 0x3030ULL && g_e2e_ctx.dropped_cap_ok;

            // Step 4: 40B + COPY_REVOKE cap + COPY_DELETE owned reply cap.
            Payload40 req4{{0x4444ULL, 1, 2, 3, 4}};
            auto rep4 = ipc::call_recv_cap<Payload40>(
                ep_b.cptr(),
                ipc::pack_with_cap(req4, notif_copy_revoke_src.cptr(), IpcSendCapMode::COPY_REVOKE));
            bool r4_ok = false;
            if (rep4.is_ok() && rep4.value().has_cap()) {
                auto recv_id = kproto::cnode::identify(sys::CPTR_ROOT, rep4.value().received_cap.cptr());
                const std::uint32_t srv_slot = g_e2e_ctx.owned_reply_slot;
                // Kernel clears COPY_DELETE source slot immediately during reply_recv Phase 1.
                // ServerLoop clears the RootCSpace bitmap bit when Step 5 wakes reply_recv Phase 2.
                const bool srv_kernel_deleted =
                    (srv_slot != rt::RootCSpace::INVALID_SLOT &&
                     !kproto::cnode::identify(sys::CPTR_ROOT, rt::RootCSpace::encode_root_slot(srv_slot)).is_ok());
                const std::uint32_t rev_slot = g_e2e_ctx.held_revoke_slot;
                const bool revoke_auto_cleared =
                    (rev_slot != rt::RootCSpace::INVALID_SLOT &&
                     !kproto::cnode::identify(sys::CPTR_ROOT, rt::RootCSpace::encode_root_slot(rev_slot)).is_ok());
                g_e2e_ctx.held_revoke_cap.reset();
                r4_ok = g_e2e_ctx.revoke_cap_moved_ok &&
                        rep4.value().payload.w[0] == 0x4040ULL &&
                        rep4.value().payload.w[4] == 0x4044ULL &&
                        recv_id.is_ok() &&
                        recv_id.value().type == static_cast<std::uint8_t>(CapType::SendNotification) &&
                        srv_kernel_deleted &&
                        revoke_auto_cleared;
            }

            // Step 5: call_recv_cap where server sends no cap + stop_loop=true.
            auto rep5 = ipc::call_recv_cap<std::uint64_t>(ep_a.cptr(), ipc::pack(std::uint64_t{0x5555ULL}));
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            const bool r5_ok = rep5.is_ok() && !rep5.value().has_cap() &&
                               rep5.value().payload == 0x5050ULL &&
                               g_e2e_ctx.step == 5 &&
                               g_e2e_ctx.step1_used > 0 &&
                               g_e2e_ctx.step1_used == g_e2e_ctx.step2_used &&
                               g_e2e_ctx.srv_bitmap_reclaimed &&
                               g_e2e_ctx.steps_ok &&
                               g_e2e_ctx.loop_err == OzError::Success;

            ok = r12_ok && r3_ok && r4_ok && r5_ok;
        }

        g_e2e_ctx.held_revoke_cap.reset();
        (void)kproto::tcb::unbind_sched_node(srv_tcb.cptr());
        srv_sched.reset();
        srv_tcb.reset();
        notif_copy_revoke_src.reset();
        notif_s.reset();
        notif_r.reset();
        ep_b.reset();
        ep_a.reset();
        ep_base.reset();
        ep_r.reset();
        ok = ok && kproto::ram::reset(sub_ram.cptr()).is_ok();
        sub_ram.reset();
    }
    const bool clean = arena_all_free(arena_base, ARENA_SLOTS);
    TEST_REPORT("OZ_IPC", "E2E call/call_recv_cap + ServerLoop (badges, 48B, COPY/COPY_REVOKE/COPY_DELETE, stop)",
                ok && clean);
}

// ============================================================================
// Group 4: ServerLoop error recovery & resilience
// ============================================================================

struct RecoveryCtx {
    sys::CPtr     ep_r{sys::CPTR_NULL};
    sys::CPtr     notif_r{sys::CPTR_NULL};
    sys::CPtr     srv_tcb{sys::CPTR_NULL};
    std::uint32_t step{0};
    std::uint32_t unsent_cap_slot{rt::RootCSpace::INVALID_SLOT};
    bool          saw_cap{false};
    bool          on_err_called{false};
    OzError       on_err_code{OzError::Success};
    OzError       loop_err{OzError::SystemError};
    std::uint32_t arena_base{0};
    std::uint32_t arena_count{0};
    std::uint32_t exhausted_slots[ARENA_SLOTS]{};
    std::size_t   exhausted_count{0};
    rt::OwnedCPtr saved_cap{};
};

RecoveryCtx g_rec_ctx{};

void occ_server() {
    auto& ctx = g_rec_ctx;
    ipc::ServerLoop loop(ctx.ep_r, /*accept_cap=*/true);
    ctx.loop_err = loop.run([&](ipc::IncomingMessage& req) -> ipc::ReplyMessage {
        ctx.saw_cap = req.has_cap();
        return ipc::ReplyMessage::from_payload(std::uint64_t{0xACEDULL}, /*stop=*/true);
    });
    park_worker(ctx.srv_tcb);
}

void p1_recovery_server() {
    auto& ctx = g_rec_ctx;
    ipc::ServerLoop loop(ctx.ep_r, /*accept_cap=*/false);
    ctx.loop_err = loop.run(
        [&](ipc::IncomingMessage& req) -> ipc::ReplyMessage {
            ++ctx.step;
            if (ctx.step == 1) {
                auto slot_res = rt::RootCSpace::alloc();
                if (!slot_res.is_ok()) {
                    return ipc::ReplyMessage::empty(true);
                }
                rt::OwnedCPtr tmp = std::move(slot_res.value());
                ctx.unsent_cap_slot = rt::RootCSpace::decode_root_cptr(tmp.cptr());
                (void)kproto::notif::create_send_notification(ctx.notif_r, tmp.cptr());
                return ipc::ReplyMessage::with_owned_cap(
                    std::uint64_t{0xBAD0ULL}, std::move(tmp), IpcSendCapMode::COPY_DELETE);
            }
            if (req.badge == 0x22ULL) {
                return ipc::ReplyMessage::from_payload(std::uint64_t{0x9999888877776666ULL}, true);
            }
            return ipc::ReplyMessage::empty(true);
        },
        [&](OzError err, const sys::Message&) noexcept -> sys::Message {
            ctx.on_err_called = true;
            ctx.on_err_code = err;
            return ipc::pack(std::uint64_t{0xEEEEEEEE11112222ULL});
        });
    park_worker(ctx.srv_tcb);
}

void revoke_server() {
    auto& ctx = g_rec_ctx;
    ipc::ServerLoop loop(ctx.ep_r, /*accept_cap=*/true);
    ctx.loop_err = loop.run([](ipc::IncomingMessage&) -> ipc::ReplyMessage {
        return ipc::ReplyMessage::empty(true);
    });
    park_worker(ctx.srv_tcb);
}

void oos_server() {
    auto& ctx = g_rec_ctx;
    ipc::ServerLoop loop(ctx.ep_r, /*accept_cap=*/true);
    ctx.loop_err = loop.run([&](ipc::IncomingMessage& req) -> ipc::ReplyMessage {
        ctx.saw_cap = req.has_cap();
        // Keep received_cap alive so the current slot stays occupied after req leaves scope.
        ctx.saved_cap = std::move(req.received_cap);
        ctx.exhausted_count = 0;
        while (ctx.exhausted_count < ARENA_SLOTS) {
            const std::uint32_t s = rt::RootCSpace::allocate_one();
            if (s == rt::RootCSpace::INVALID_SLOT) {
                break;
            }
            ctx.exhausted_slots[ctx.exhausted_count++] = s;
        }
        return ipc::ReplyMessage::from_payload(std::uint64_t{0x7777CAFEULL});
    });
    park_worker(ctx.srv_tcb);
}

void test_server_loop_error_recovery(std::uint32_t arena_base) {
    // 4a. CPTR_NULL, malformed CPtr, & empty root slot -> immediate error, 0 slot leak.
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);
    const OzError null_err = ipc::ServerLoop(sys::CPTR_NULL, true).run(
        [](ipc::IncomingMessage&) { return ipc::ReplyMessage::empty(); });
    const OzError raw_err = ipc::ServerLoop(sys::CPtr{0xDEAD}, true).run(
        [](ipc::IncomingMessage&) { return ipc::ReplyMessage::empty(); });
    const OzError empty_slot_err = ipc::ServerLoop(rt::RootCSpace::encode_root_slot(arena_base + 1), true).run(
        [](ipc::IncomingMessage&) { return ipc::ReplyMessage::empty(); });
    const bool bad_ep_ok = (null_err == OzError::InvalidCptr &&
                            raw_err == OzError::InvalidCptr &&
                            empty_slot_err == OzError::InvalidArgument &&
                            arena_all_free(arena_base, ARENA_SLOTS));

    // 4b. Unexpectedly occupied slot (AlreadyExists) is abandoned without deleting foreign cap.
    bool occ_ok = false;
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);
    {
        rt::OwnedCPtr sub_ram = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_s = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_s = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr srv_tcb{};
        rt::OwnedCPtr srv_sched{};

        const bool setup =
            kproto::ram::slice(root_ram_cptr(), sub_ram.cptr(), 32).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvEndpoint, 0, ep_r.cptr()).is_ok() &&
            kproto::ipc::create_send_endpoint(ep_r.cptr(), ep_s.cptr()).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
            kproto::notif::create_send_notification(notif_r.cptr(), notif_s.cptr()).is_ok() &&
            make_worker(sub_ram.cptr(), occ_server, g_srv_stack, sizeof(g_srv_stack),
                        srv_tcb, srv_sched);

        const std::uint32_t sneaky_slot = find_first_free_in_arena(arena_base, ARENA_SLOTS);
        if (setup && sneaky_slot != rt::RootCSpace::INVALID_SLOT) {
            const sys::CPtr sneaky_cptr = rt::RootCSpace::encode_root_slot(sneaky_slot);
            const bool planted = kproto::notif::create_send_notification(notif_r.cptr(), sneaky_cptr).is_ok();
            g_rec_ctx = RecoveryCtx{.ep_r = ep_r.cptr(), .srv_tcb = srv_tcb.cptr()};
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            auto rep = ipc::call<std::uint64_t>(ep_s.cptr(), ipc::pack_cap_only(notif_s.cptr()));
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            auto foreign_id = kproto::cnode::identify(sys::CPTR_ROOT, sneaky_cptr);
            occ_ok = planted && rep.is_ok() && rep.value() == 0xACEDULL &&
                     g_rec_ctx.saw_cap && g_rec_ctx.loop_err == OzError::Success &&
                     rt::RootCSpace::is_used(sneaky_slot) &&
                     foreign_id.is_ok() &&
                     foreign_id.value().type == static_cast<std::uint8_t>(CapType::SendNotification);
            (void)rt::RootCSpace::delete_slot(sneaky_slot);
        }
        (void)kproto::tcb::unbind_sched_node(srv_tcb.cptr());
        srv_sched.reset();
        srv_tcb.reset();
        notif_s.reset();
        notif_r.reset();
        ep_s.reset();
        ep_r.reset();
        occ_ok = occ_ok && kproto::ram::reset(sub_ram.cptr()).is_ok();
        sub_ram.reset();
    }
    occ_ok = occ_ok && arena_all_free(arena_base, ARENA_SLOTS);

    // 4c. Phase 1 reply failure runs on_reply_error, deletes unsent cap, unblocks client & stays alive.
    bool p1_ok = false;
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);
    {
        rt::OwnedCPtr sub_ram = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_nogrant = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_grant = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr srv_tcb{};
        rt::OwnedCPtr srv_sched{};

        const auto no_grant = CapRights::for_endpoint(SlotRights::ALL, CommRights::NONE);
        const auto all_grant = CapRights::for_endpoint(SlotRights::ALL, CommRights::ALL);
        const bool setup =
            kproto::ram::slice(root_ram_cptr(), sub_ram.cptr(), 32).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvEndpoint, 0, ep_r.cptr()).is_ok() &&
            kproto::ipc::create_send_endpoint(ep_r.cptr(), ep_nogrant.cptr(), no_grant, 0x11ULL).is_ok() &&
            kproto::ipc::create_send_endpoint(ep_r.cptr(), ep_grant.cptr(), all_grant, 0x22ULL).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
            make_worker(sub_ram.cptr(), p1_recovery_server, g_srv_stack, sizeof(g_srv_stack),
                        srv_tcb, srv_sched);

        if (setup) {
            g_rec_ctx = RecoveryCtx{
                .ep_r    = ep_r.cptr(),
                .notif_r = notif_r.cptr(),
                .srv_tcb = srv_tcb.cptr(),
            };
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            auto rep1 = ipc::call<std::uint64_t>(ep_nogrant.cptr(), ipc::pack(std::uint64_t{1}));
            const std::uint32_t unsent_slot = g_rec_ctx.unsent_cap_slot;
            const bool unsent_cleaned =
                (unsent_slot != rt::RootCSpace::INVALID_SLOT &&
                 !rt::RootCSpace::is_used(unsent_slot) &&
                 !kproto::cnode::identify(sys::CPTR_ROOT, rt::RootCSpace::encode_root_slot(unsent_slot)).is_ok());
            auto rep2 = ipc::call<std::uint64_t>(ep_grant.cptr(), ipc::pack(std::uint64_t{2}));
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            p1_ok = g_rec_ctx.on_err_called &&
                    g_rec_ctx.on_err_code == OzError::PermissionDenied &&
                    rep1.is_ok() && rep1.value() == 0xEEEEEEEE11112222ULL &&
                    unsent_cleaned &&
                    rep2.is_ok() && rep2.value() == 0x9999888877776666ULL &&
                    g_rec_ctx.loop_err == OzError::Success;
        }
        (void)kproto::tcb::unbind_sched_node(srv_tcb.cptr());
        srv_sched.reset();
        srv_tcb.reset();
        notif_r.reset();
        ep_grant.reset();
        ep_nogrant.reset();
        ep_r.reset();
        p1_ok = p1_ok && kproto::ram::reset(sub_ram.cptr()).is_ok();
        sub_ram.reset();
    }
    p1_ok = p1_ok && arena_all_free(arena_base, ARENA_SLOTS);

    // 4d. Endpoint revocation while blocked exits cleanly with ChannelClosed & reclaims recv slot.
    bool rev_ok = false;
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);
    {
        rt::OwnedCPtr sub_ram = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr srv_tcb{};
        rt::OwnedCPtr srv_sched{};

        const bool setup =
            kproto::ram::slice(root_ram_cptr(), sub_ram.cptr(), 32).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvEndpoint, 0, ep_r.cptr()).is_ok() &&
            make_worker(sub_ram.cptr(), revoke_server, g_srv_stack, sizeof(g_srv_stack),
                        srv_tcb, srv_sched);
        if (setup) {
            g_rec_ctx = RecoveryCtx{.ep_r = ep_r.cptr(), .srv_tcb = srv_tcb.cptr()};
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            (void)kproto::cnode::revoke(sys::CPTR_ROOT, ep_r.cptr());
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            rev_ok = (g_rec_ctx.loop_err == OzError::ChannelClosed);
        }
        (void)kproto::tcb::unbind_sched_node(srv_tcb.cptr());
        srv_sched.reset();
        srv_tcb.reset();
        ep_r.reset();
        rev_ok = rev_ok && kproto::ram::reset(sub_ram.cptr()).is_ok();
        sub_ram.reset();
    }
    rev_ok = rev_ok && arena_all_free(arena_base, ARENA_SLOTS);

    // 4e. OutOfSlots right before Phase 2 still replies to current client before exiting.
    bool oos_ok = false;
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);
    {
        rt::OwnedCPtr sub_ram = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_s = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr notif_s = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr srv_tcb{};
        rt::OwnedCPtr srv_sched{};

        const bool setup =
            kproto::ram::slice(root_ram_cptr(), sub_ram.cptr(), 32).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvEndpoint, 0, ep_r.cptr()).is_ok() &&
            kproto::ipc::create_send_endpoint(ep_r.cptr(), ep_s.cptr()).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
            kproto::notif::create_send_notification(notif_r.cptr(), notif_s.cptr()).is_ok() &&
            make_worker(sub_ram.cptr(), oos_server, g_srv_stack, sizeof(g_srv_stack),
                        srv_tcb, srv_sched);
        if (setup) {
            g_rec_ctx = RecoveryCtx{
                .ep_r        = ep_r.cptr(),
                .srv_tcb     = srv_tcb.cptr(),
                .arena_base  = arena_base,
                .arena_count = ARENA_SLOTS,
            };
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            auto rep = ipc::call<std::uint64_t>(ep_s.cptr(), ipc::pack_cap_only(notif_s.cptr()));
            (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
            for (std::size_t i = 0; i < g_rec_ctx.exhausted_count; ++i) {
                (void)rt::RootCSpace::delete_slot(g_rec_ctx.exhausted_slots[i]);
            }
            g_rec_ctx.saved_cap.reset();
            oos_ok = g_rec_ctx.saw_cap &&
                     rep.is_ok() && rep.value() == 0x7777CAFEULL &&
                     g_rec_ctx.loop_err == OzError::OutOfSlots;
        }
        g_rec_ctx.saved_cap.reset();
        (void)kproto::tcb::unbind_sched_node(srv_tcb.cptr());
        srv_sched.reset();
        srv_tcb.reset();
        notif_s.reset();
        notif_r.reset();
        ep_s.reset();
        ep_r.reset();
        oos_ok = oos_ok && kproto::ram::reset(sub_ram.cptr()).is_ok();
        sub_ram.reset();
    }
    oos_ok = oos_ok && arena_all_free(arena_base, ARENA_SLOTS);

    TEST_REPORT("OZ_IPC", "ServerLoop recovery (bad EP, AlreadyExists, Phase 1, revoke, OutOfSlots)",
                bad_ep_ok && occ_ok && p1_ok && rev_ok && oos_ok);
}

// ============================================================================
// Group 5: Standalone recv/reply & plain sys::Message handler shorthand
// ============================================================================

struct ShorthandCtx {
    sys::CPtr     ep_r{sys::CPTR_NULL};
    sys::CPtr     srv_tcb{sys::CPTR_NULL};
    std::uint32_t seen{0};
    OzError       loop_err{OzError::SystemError};
};

ShorthandCtx g_short_ctx{};

void standalone_server() {
    auto& ctx = g_short_ctx;
    auto req = ipc::recv(ctx.ep_r, /*accept_cap=*/false, /*nonblock=*/false);
    if (req.is_ok()) {
        ++ctx.seen;
        auto rep = ipc::ReplyMessage::from_payload(req.value().unpack<std::uint64_t>() + 1ULL);
        (void)ipc::reply(std::move(rep));
    }
    park_worker(ctx.srv_tcb);
}

void msg_handler_server() {
    auto& ctx = g_short_ctx;
    ipc::ServerLoop loop(ctx.ep_r, false);
    ctx.loop_err = loop.run([](const ipc::IncomingMessage& req) -> sys::Message {
        return ipc::pack(req.unpack<std::uint64_t>() * 3ULL);
    });
    park_worker(ctx.srv_tcb);
}

void test_standalone_and_message_handler(std::uint32_t arena_base) {
    init_isolated_root_cspace(arena_base, ARENA_SLOTS);
    bool ok = false;
    {
        rt::OwnedCPtr sub_ram = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_r = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr ep_s = rt::RootCSpace::alloc().value();
        rt::OwnedCPtr srv_tcb{};
        rt::OwnedCPtr srv_sched{};

        const bool setup =
            kproto::ram::slice(root_ram_cptr(), sub_ram.cptr(), 32).is_ok() &&
            kproto::ram::retype(sub_ram.cptr(), CapType::RecvEndpoint, 0, ep_r.cptr()).is_ok() &&
            kproto::ipc::create_send_endpoint(ep_r.cptr(), ep_s.cptr()).is_ok();

        bool nb_ok = false;
        bool sa_ok = false;
        bool mh_ok = false;

        if (setup) {
            // Nonblock standalone recv with accept_cap=true returns WouldBlock & leaks no slot.
            auto nb = ipc::recv(ep_r.cptr(), /*accept_cap=*/true, /*nonblock=*/true);
            nb_ok = (!nb.is_ok() && nb.error() == OzError::WouldBlock);

            // Standalone blocking recv + reply(ReplyMessage&&).
            if (make_worker(sub_ram.cptr(), standalone_server, g_cli_stack, sizeof(g_cli_stack),
                            srv_tcb, srv_sched)) {
                g_short_ctx = ShorthandCtx{.ep_r = ep_r.cptr(), .srv_tcb = srv_tcb.cptr()};
                (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
                auto rep = ipc::call<std::uint64_t>(ep_s.cptr(), ipc::pack(std::uint64_t{41}));
                sa_ok = (g_short_ctx.seen == 1 && rep.is_ok() && rep.value() == 42ULL);
        (void)kproto::tcb::unbind_sched_node(srv_tcb.cptr());
                srv_sched.reset();
                srv_tcb.reset();
            }

            // ServerLoop handler returning plain sys::Message.
            if (make_worker(sub_ram.cptr(), msg_handler_server, g_srv_stack, sizeof(g_srv_stack),
                            srv_tcb, srv_sched)) {
                g_short_ctx = ShorthandCtx{.ep_r = ep_r.cptr(), .srv_tcb = srv_tcb.cptr()};
                (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
                auto rep = ipc::call<std::uint64_t>(ep_s.cptr(), ipc::pack(std::uint64_t{14}));
                (void)kproto::cnode::revoke(sys::CPTR_ROOT, ep_r.cptr());
                (void)kproto::sched::switch_to(root_sched_cptr(), srv_sched.cptr(), 50000);
                mh_ok = (rep.is_ok() && rep.value() == 42ULL &&
                         g_short_ctx.loop_err == OzError::ChannelClosed);
        (void)kproto::tcb::unbind_sched_node(srv_tcb.cptr());
                srv_sched.reset();
                srv_tcb.reset();
            }
        }
        ep_s.reset();
        ep_r.reset();
        ok = nb_ok && sa_ok && mh_ok && kproto::ram::reset(sub_ram.cptr()).is_ok();
        sub_ram.reset();
    }
    const bool clean = arena_all_free(arena_base, ARENA_SLOTS);
    TEST_REPORT("OZ_IPC", "Standalone recv/reply & plain sys::Message ServerLoop handler",
                ok && clean);
}

} // namespace

void run_oz_ipc_tests() {
    oz::sys_debug_print("\n\r--- oz_ipc Minimal Tier-0 Library Unit Tests ---\n\r");
    test_concepts_and_codec();

    LegacyArenaGuard arena(ARENA_SLOTS);
    if (!arena.is_valid()) {
        TEST_REPORT("OZ_IPC", "Allocate isolated RootCSpace arena", false);
        return;
    }

    test_reply_recv_phase_flag(arena.base);
    test_e2e_call_and_server_loop(arena.base);
    test_server_loop_error_recovery(arena.base);
    test_standalone_and_message_handler(arena.base);

    restore_ktest_root_cspace();
}

REGISTER_TEST_SUITE("oz_ipc", run_oz_ipc_tests);

} // namespace oz::ktest::oz_ipc_test
