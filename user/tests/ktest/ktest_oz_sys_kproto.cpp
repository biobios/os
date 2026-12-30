#include "ktest_helpers.hpp"
#include <oz/kproto/kproto.hpp>
#include <oz/sys/sys.hpp>
#include <atomic>
#include <cstdint>

namespace oz::ktest {
namespace {

template <typename T>
concept ImplicitlyConvertibleToCPtr = requires(T v) {
    [](sys::CPtr) {}(v);
};

static_assert(sizeof(sys::CPtr) == 8);
static_assert(__is_trivially_copyable(sys::CPtr));
static_assert(__is_standard_layout(sys::CPtr));
static_assert(!ImplicitlyConvertibleToCPtr<std::uint64_t>);
static_assert(!ImplicitlyConvertibleToCPtr<std::uint32_t>);
static_assert(!ImplicitlyConvertibleToCPtr<int>);
static_assert(sys::CPTR_NULL.is_null() && !sys::CPTR_NULL.is_valid() && !sys::CPTR_NULL);
static_assert(sys::CPTR_ROOT.is_valid() && !sys::CPTR_ROOT.is_null() && static_cast<bool>(sys::CPTR_ROOT));
static_assert(sys::CPTR_NULL != sys::CPTR_ROOT);
static_assert(sys::CPTR_NULL < sys::CPTR_ROOT);
static_assert(sizeof(sys::Message) == 64);

constexpr sys::CPtr root_cptr(std::uint32_t slot) noexcept {
    return sys::CPtr{encode_root_slot(slot, 12)};
}

struct ScopedRootSlot {
    std::uint32_t slot{INVALID_CAP_ID};

    ScopedRootSlot() : slot(g_slot_allocator.allocate_one()) {}
    ~ScopedRootSlot() { release_and_free(); }

    ScopedRootSlot(const ScopedRootSlot&) = delete;
    ScopedRootSlot& operator=(const ScopedRootSlot&) = delete;
    ScopedRootSlot(ScopedRootSlot&&) = delete;
    ScopedRootSlot& operator=(ScopedRootSlot&&) = delete;

    [[nodiscard]] bool is_valid() const noexcept { return slot != INVALID_CAP_ID; }
    [[nodiscard]] sys::CPtr cptr() const noexcept {
        return is_valid() ? root_cptr(slot) : sys::CPTR_NULL;
    }

    void release_and_free() noexcept {
        if (slot != INVALID_CAP_ID) {
            (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, root_cptr(slot));
            g_slot_allocator.free(slot);
            slot = INVALID_CAP_ID;
        }
    }
};

struct IpcRoundtripCtx {
    sys::CPtr              recv_ep{sys::CPTR_NULL};
    sys::CPtr              worker_recv_slot{sys::CPTR_NULL};
    sys::CPtr              worker_send_cap{sys::CPTR_NULL};
    sys::CPtr              worker_tcb{sys::CPTR_NULL};
    std::uint64_t          expected_badge{0};
    std::uint64_t          r1_data[6]{};
    std::uint64_t          r2_data[6]{};
    std::atomic<bool>      r1_ok{false};
    std::atomic<bool>      r2_ok{false};
    std::atomic<bool>      worker_done{false};
};

alignas(16) std::uint8_t g_ipc_worker_stack[16384];
IpcRoundtripCtx g_ipc_ctx{};

void ipc_roundtrip_worker() {
    auto& ctx = g_ipc_ctx;

    // Round 1: recv 6-word payload without cap
    auto inc1 = sys::recv(ctx.recv_ep);
    if (inc1.is_ok()) {
        const auto& m = inc1.value();
        bool match = (m.badge == ctx.expected_badge && !m.has_cap);
        for (int i = 0; i < 6; ++i) {
            match = match && (m.data[i] == ctx.r1_data[i]);
        }
        ctx.r1_ok.store(match, std::impl::memory_order_release);

        // Reply 6 words (no cap) and receive Round 2 (with cap)
        sys::Message rep1{
            .data     = {0x1111ULL, 0x2222ULL, 0x3333ULL, 0x4444ULL, 0x5555ULL, 0x6666ULL},
            .send_cap = sys::CPTR_NULL,
            .cap_mode = IpcSendCapMode::NONE,
        };
        auto inc2 = sys::reply_recv(ctx.recv_ep, rep1, ctx.worker_recv_slot);
        if (inc2.is_ok()) {
            const auto& m2 = inc2.value();
            bool match2 = (m2.badge == ctx.expected_badge && m2.has_cap && m2.data[5] == 0);
            for (int i = 0; i < 5; ++i) {
                match2 = match2 && (m2.data[i] == ctx.r2_data[i]);
            }
            auto info = kproto::cnode::identify(sys::CPTR_ROOT, ctx.worker_recv_slot);
            match2 = match2 && info.is_ok() &&
                     info.value().type == static_cast<std::uint8_t>(CapType::SendNotification);
            ctx.r2_ok.store(match2, std::impl::memory_order_release);

            // Reply 5 words + attached cap (COPY_DELETE)
            sys::Message rep2{
                .data     = {0xAAA1ULL, 0xAAA2ULL, 0xAAA3ULL, 0xAAA4ULL, 0xAAA5ULL, 0xDEADBEEFULL},
                .send_cap = ctx.worker_send_cap,
                .cap_mode = IpcSendCapMode::COPY_DELETE,
            };
            (void)sys::reply(rep2);
        }
    }

    ctx.worker_done.store(true, std::impl::memory_order_release);
    (void)kproto::tcb::unbind_sched_node(ctx.worker_tcb);
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}

void test_no_implicit_cptr_conversion() {
    const sys::CPtr raw_ram{CAP_RAM};
    const sys::CPtr enc_ram = root_cptr(CAP_RAM);

    // Raw unencoded slot index must NOT be implicitly converted to depth=12
    auto raw_info = kproto::ram::get_info(raw_ram);
    bool raw_rejected = (!raw_info.is_ok() && raw_info.error() == OzError::InvalidCptr);

    sys::Message raw_msg{
        .data     = {static_cast<std::uint64_t>(RamOp::GetInfo), 0, 0, 0, 0, 0},
        .send_cap = sys::CPTR_NULL,
        .cap_mode = IpcSendCapMode::NONE,
    };
    auto raw_call = sys::call(raw_ram, raw_msg);
    bool raw_call_rejected = (!raw_call.is_ok() && raw_call.error() == OzError::InvalidCptr);

    // Properly encoded root CPtr succeeds
    auto enc_info = kproto::ram::get_info(enc_ram);
    bool enc_ok = enc_info.is_ok() && enc_info.value().total_bytes > 0;

    // CPTR_NULL target fails with InvalidCptr
    auto null_call = sys::call(sys::CPTR_NULL, raw_msg);
    bool null_rejected = (!null_call.is_ok() && null_call.error() == OzError::InvalidCptr);

    // COPY mode with CPTR_NULL send_cap fails with InvalidCptr
    sys::Message bad_cap_msg{
        .data     = {static_cast<std::uint64_t>(TCBOp::SetVSpace), 0, 0, 0, 0, 0},
        .send_cap = sys::CPTR_NULL,
        .cap_mode = IpcSendCapMode::COPY,
    };
    auto bad_cap_call = sys::call(root_cptr(CAP_SELF_TCB), bad_cap_msg);
    bool bad_cap_rejected = (!bad_cap_call.is_ok() && bad_cap_call.error() == OzError::InvalidCptr);

    TEST_REPORT("OZ_SYS", "Strong CPtr rejects raw/null and accepts encoded root CPtr",
                raw_rejected && raw_call_rejected && enc_ok && null_rejected && bad_cap_rejected);
}

void test_cnode_and_ram_kproto() {
    const sys::CPtr root_ram = root_cptr(CAP_RAM);

    ScopedRootSlot sub_ram;
    ScopedRootSlot sub_cnode;
    ScopedRootSlot copy_slot;
    ScopedRootSlot derive_slot;
    ScopedRootSlot gen_derive_slot;
    ScopedRootSlot frame_slot;
    ScopedRootSlot subframe_slot;

    bool alloc_ok = sub_ram.is_valid() && sub_cnode.is_valid() && copy_slot.is_valid() &&
                    derive_slot.is_valid() && gen_derive_slot.is_valid() &&
                    frame_slot.is_valid() && subframe_slot.is_valid();
    TEST_ASSERT("OZ_KPROTO", "Allocate root slots for cnode/ram/frame tests", alloc_ok);

    // Slice 32 pages of RAM
    auto slice_res = kproto::ram::slice(root_ram, sub_ram.cptr(), 32);
    auto ram_info = kproto::ram::get_info(sub_ram.cptr());
    bool slice_ok = slice_res.is_ok() && ram_info.is_ok() &&
                    ram_info.value().total_bytes == 32ULL * 4096ULL &&
                    ram_info.value().remaining_pages == 32ULL;

    // Retype a 4-page Frame and inspect via frame::get_phys / get_size / derive_subframe
    auto f_res = kproto::ram::retype(sub_ram.cptr(), CapType::Frame, 4, frame_slot.cptr());
    auto f_phys = kproto::frame::get_phys(frame_slot.cptr());
    auto f_size = kproto::frame::get_size(frame_slot.cptr());
    auto sub_res = kproto::frame::derive_subframe(
        frame_slot.cptr(), subframe_slot.cptr(), 1, 2,
        CapRights::for_frame(SlotRights::ALL, CommRights::ALL,
                             ObjectRights::Memory::READ | ObjectRights::Memory::WRITE));
    auto sub_phys = kproto::frame::get_phys(subframe_slot.cptr());
    auto sub_size = kproto::frame::get_size(subframe_slot.cptr());
    bool frame_ok = f_res.is_ok() && f_phys.is_ok() && f_size.is_ok() &&
                    f_size.value() == 4ULL * 4096ULL &&
                    sub_res.is_ok() && sub_phys.is_ok() && sub_size.is_ok() &&
                    sub_phys.value() == f_phys.value() + 4096ULL &&
                    sub_size.value() == 2ULL * 4096ULL;

    // Retype small CNode, set_guard, copy, derive, generic derive, identify, revoke, delete
    auto cn_res = kproto::ram::retype(sub_ram.cptr(), CapType::CNode, 4, sub_cnode.cptr());
    auto guard_res = kproto::cnode::set_guard(sys::CPTR_ROOT, sub_cnode.cptr(), 0x5ULL, 4);
    auto cn_id = kproto::cnode::identify(sys::CPTR_ROOT, sub_cnode.cptr());
    auto copy_res = kproto::cnode::copy(sys::CPTR_ROOT, copy_slot.cptr(), frame_slot.cptr(),
                                        CapRights::for_frame(SlotRights::ALL, CommRights::ALL, ObjectRights::Memory::READ));
    auto drv_res = kproto::cnode::derive(sys::CPTR_ROOT, frame_slot.cptr(), derive_slot.cptr(),
                                         CapRights::for_frame(SlotRights::ALL, CommRights::ALL, ObjectRights::Memory::READ));
    auto gdrv_res = kproto::derive(frame_slot.cptr(), gen_derive_slot.cptr(),
                                   CapRights::for_frame(SlotRights::ALL, CommRights::ALL, ObjectRights::Memory::READ));
    auto rev_res = kproto::cnode::revoke(sys::CPTR_ROOT, frame_slot.cptr());
    auto rev_check = kproto::cnode::identify(sys::CPTR_ROOT, copy_slot.cptr());

    bool cnode_ok = cn_res.is_ok() && guard_res.is_ok() && cn_id.is_ok() &&
                    cn_id.value().type == static_cast<std::uint8_t>(CapType::CNode) &&
                    copy_res.is_ok() && drv_res.is_ok() && gdrv_res.is_ok() &&
                    rev_res.is_ok() && !rev_check.is_ok();

    // Multi-chunk (>32 bytes) cnode::write
    const char* msg = "[OZ_KPROTO] multi-chunk debug write verification line (>32B)\n\r";
    auto w_res = kproto::cnode::write_str(sys::CPTR_ROOT, msg);

    subframe_slot.release_and_free();
    gen_derive_slot.release_and_free();
    derive_slot.release_and_free();
    copy_slot.release_and_free();
    frame_slot.release_and_free();
    sub_cnode.release_and_free();

    auto reset_res = kproto::ram::reset(sub_ram.cptr());
    auto post_info = kproto::ram::get_info(sub_ram.cptr());
    bool reset_ok = reset_res.is_ok() && post_info.is_ok() && post_info.value().remaining_pages == 32ULL;

    TEST_REPORT("OZ_KPROTO", "ram/frame/cnode protocols and multi-chunk write",
                slice_ok && frame_ok && cnode_ok && w_res.is_ok() && reset_ok);
}

void test_vspace_and_iopt_kproto() {
    ScopedRootSlot sub_ram;
    ScopedRootSlot l4, l3, l2, l1, frame;
    TEST_ASSERT("OZ_KPROTO", "Allocate root slots for vspace/iopt tests",
                sub_ram.is_valid() && l4.is_valid() && l3.is_valid() &&
                l2.is_valid() && l1.is_valid() && frame.is_valid());

    TEST_ASSERT("OZ_KPROTO", "Slice RAM for vspace/iopt tests",
                kproto::ram::slice(root_cptr(CAP_RAM), sub_ram.cptr(), 128).is_ok());

    bool pt_ok =
        kproto::ram::retype(sub_ram.cptr(), CapType::VSpace, 4, l4.cptr()).is_ok() &&
        kproto::ram::retype(sub_ram.cptr(), CapType::PageTable, 3, l3.cptr()).is_ok() &&
        kproto::ram::retype(sub_ram.cptr(), CapType::PageTable, 2, l2.cptr()).is_ok() &&
        kproto::ram::retype(sub_ram.cptr(), CapType::PageTable, 1, l1.cptr()).is_ok() &&
        kproto::ram::retype(sub_ram.cptr(), CapType::Frame, 1, frame.cptr()).is_ok() &&
        kproto::vspace::map_table(l4.cptr(), 0, l3.cptr()).is_ok() &&
        kproto::vspace::map_table(l3.cptr(), 0, l2.cptr()).is_ok() &&
        kproto::vspace::map_table(l2.cptr(), 0, l1.cptr()).is_ok() &&
        kproto::vspace::map_frame(l1.cptr(), 0, frame.cptr(), MapFrameFlags::WRITABLE).is_ok() &&
        kproto::vspace::unmap(l1.cptr(), 0).is_ok() &&
        kproto::vspace::unmap(l2.cptr(), 0).is_ok() &&
        kproto::vspace::unmap(l3.cptr(), 0).is_ok() &&
        kproto::vspace::unmap(l4.cptr(), 0).is_ok();

    frame.release_and_free();
    l1.release_and_free();
    l2.release_and_free();
    l3.release_and_free();
    l4.release_and_free();
    bool pt_reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();

    bool iopt_ok = true;
    auto grp_info = kproto::device::control_get_group_count(root_cptr(CAP_DEVICE_CONTROL));
    if (grp_info.is_ok() && grp_info.value().iommu_pt_levels >= 3) {
        const std::uint8_t levels = grp_info.value().iommu_pt_levels;
        ScopedRootSlot io_top, io_mid, io_l1, io_frame;
        if (io_top.is_valid() && io_mid.is_valid() && io_l1.is_valid() && io_frame.is_valid()) {
            iopt_ok =
                kproto::ram::retype(sub_ram.cptr(), CapType::IOPageTable, levels, io_top.cptr()).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::IOPageTable, 2, io_mid.cptr()).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::IOPageTable, 1, io_l1.cptr()).is_ok() &&
                kproto::ram::retype(sub_ram.cptr(), CapType::Frame, 1, io_frame.cptr()).is_ok() &&
                kproto::iopt::map_table(io_mid.cptr(), 0, io_l1.cptr()).is_ok() &&
                kproto::iopt::map_frame(io_l1.cptr(), 0, io_frame.cptr(), IoMapFrameFlags::READ | IoMapFrameFlags::WRITE).is_ok() &&
                kproto::iopt::unmap(io_l1.cptr(), 0).is_ok() &&
                kproto::iopt::unmap(io_mid.cptr(), 0).is_ok();
        } else {
            iopt_ok = false;
        }
    }

    bool reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();
    TEST_REPORT("OZ_KPROTO", "vspace map_table/map_frame/unmap", pt_ok && pt_reset_ok);
    TEST_REPORT("OZ_KPROTO", "iopt map_table/map_frame/unmap and ram reset", iopt_ok && reset_ok);
}

void test_notif_kproto() {
    ScopedRootSlot sub_ram;
    ScopedRootSlot parent_recv, parent_send;
    ScopedRootSlot child_recv, child_send, child_derived_send, child_minted_send;
    TEST_ASSERT("OZ_KPROTO", "Allocate root slots for notif tests",
                sub_ram.is_valid() && parent_recv.is_valid() && parent_send.is_valid() &&
                child_recv.is_valid() && child_send.is_valid() &&
                child_derived_send.is_valid() && child_minted_send.is_valid());
    TEST_ASSERT("OZ_KPROTO", "Slice RAM for notif tests",
                kproto::ram::slice(root_cptr(CAP_RAM), sub_ram.cptr(), 16).is_ok());

    constexpr std::uint64_t MASK_LO = 0x0000000000000005ULL;
    constexpr std::uint64_t MASK_HI = 0x00000000000000A0ULL;

    bool create_ok =
        kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, parent_recv.cptr()).is_ok() &&
        kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, child_recv.cptr()).is_ok() &&
        kproto::notif::create_send_notification(parent_recv.cptr(), parent_send.cptr()).is_ok() &&
        kproto::notif::create_send_notification(child_recv.cptr(), child_send.cptr()).is_ok() &&
        kproto::notif::derive_send_notification(
            child_recv.cptr(), child_send.cptr(), child_derived_send.cptr(),
            CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL), MASK_LO, MASK_HI).is_ok();

    // Mint 128-bit mask onto an unmasked SendNotification
    bool mint_ok = kproto::cnode::mint(
        sys::CPTR_ROOT, child_minted_send.cptr(), child_send.cptr(),
        CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
        0x10ULL, 0x20ULL).is_ok();

    auto empty_poll = kproto::notif::poll(child_recv.cptr());
    bool empty_ok = (!empty_poll.is_ok() && empty_poll.error() == OzError::WouldBlock);

    bool sig_ok = kproto::notif::signal(child_derived_send.cptr(), 0, 0).is_ok() &&
                  kproto::notif::signal(child_minted_send.cptr(), 0, 0).is_ok();
    auto wait_res = kproto::notif::wait(child_recv.cptr());
    bool wait_ok = wait_res.is_ok() &&
                   wait_res.value().lo == (MASK_LO | 0x10ULL) &&
                   wait_res.value().hi == (MASK_HI | 0x20ULL);

    // bind_parent / unbind_parent propagation
    bool parent_ok =
        kproto::notif::bind_parent(child_recv.cptr(), parent_send.cptr(), 0x8ULL, 0x4ULL).is_ok() &&
        kproto::notif::signal(child_send.cptr(), 0x1ULL, 0).is_ok();
    auto p_poll = kproto::notif::poll(parent_recv.cptr());
    parent_ok = parent_ok && p_poll.is_ok() && p_poll.value().lo == 0x8ULL && p_poll.value().hi == 0x4ULL;
    parent_ok = parent_ok && kproto::notif::unbind_parent(child_recv.cptr()).is_ok();

    // drain child
    (void)kproto::notif::poll(child_recv.cptr());

    child_minted_send.release_and_free();
    child_derived_send.release_and_free();
    child_send.release_and_free();
    child_recv.release_and_free();
    parent_send.release_and_free();
    parent_recv.release_and_free();
    bool reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();

    TEST_REPORT("OZ_KPROTO", "notif 128-bit create/derive/mint/signal/poll/wait/bind_parent",
                create_ok && mint_ok && empty_ok && sig_ok && wait_ok && parent_ok && reset_ok);
}

void test_ipc_tcb_sched_roundtrip() {
    ScopedRootSlot sub_ram;
    ScopedRootSlot recv_ep, send_ep, minted_ep, derived_ep;
    ScopedRootSlot notif_r, notif_s, caller_recv_slot, worker_recv_slot, worker_send_cap;
    ScopedRootSlot worker_tcb, worker_sched;

    TEST_ASSERT("OZ_SYS", "Allocate root slots for IPC/TCB/Sched roundtrip",
                sub_ram.is_valid() && recv_ep.is_valid() && send_ep.is_valid() &&
                minted_ep.is_valid() && derived_ep.is_valid() && notif_r.is_valid() &&
                notif_s.is_valid() && caller_recv_slot.is_valid() &&
                worker_recv_slot.is_valid() && worker_send_cap.is_valid() &&
                worker_tcb.is_valid() && worker_sched.is_valid());
    TEST_ASSERT("OZ_SYS", "Slice RAM for IPC/TCB/Sched roundtrip",
                kproto::ram::slice(root_cptr(CAP_RAM), sub_ram.cptr(), 32).is_ok());

    constexpr std::uint64_t TEST_BADGE = 0xCAFEBABE12345678ULL;
    const auto ep_rights = CapRights::for_endpoint(SlotRights::ALL, CommRights::ALL);

    bool ep_ok =
        kproto::ram::retype(sub_ram.cptr(), CapType::RecvEndpoint, 0, recv_ep.cptr()).is_ok() &&
        kproto::ipc::create_send_endpoint(recv_ep.cptr(), send_ep.cptr(), ep_rights, 0, ChannelMode::BLOCKING).is_ok() &&
        kproto::cnode::mint(sys::CPTR_ROOT, minted_ep.cptr(), send_ep.cptr(), ep_rights, TEST_BADGE).is_ok() &&
        kproto::ipc::derive_send_endpoint(recv_ep.cptr(), send_ep.cptr(), derived_ep.cptr(), ep_rights, TEST_BADGE).is_ok() &&
        kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
        kproto::notif::create_send_notification(notif_r.cptr(), notif_s.cptr()).is_ok() &&
        kproto::notif::create_send_notification(notif_r.cptr(), worker_send_cap.cptr()).is_ok() &&
        kproto::ipc::bind_notification(recv_ep.cptr(), notif_s.cptr(), 0x1ULL, 0).is_ok() &&
        kproto::ipc::unbind_notification(recv_ep.cptr()).is_ok();

    // Nonblock recv / call return WouldBlock when no peer is waiting
    auto nb_recv = sys::recv(recv_ep.cptr(), sys::CPTR_NULL, true);
    auto nb_call = sys::call(minted_ep.cptr(), sys::Message{}, sys::CPTR_NULL, true);
    bool nb_ok = (!nb_recv.is_ok() && nb_recv.error() == OzError::WouldBlock) &&
                 (!nb_call.is_ok() && nb_call.error() == OzError::WouldBlock);

    // Prepare worker TCB and SchedNode
    bool tcb_ok =
        kproto::ram::retype(sub_ram.cptr(), CapType::TCB, 0, worker_tcb.cptr()).is_ok() &&
        kproto::ram::retype(sub_ram.cptr(), CapType::SchedNode, 0, worker_sched.cptr()).is_ok() &&
        kproto::tcb::set_cspace(worker_tcb.cptr(), root_cptr(CAP_SELF_CSPACE)).is_ok() &&
        kproto::tcb::set_vspace(worker_tcb.cptr(), root_cptr(CAP_SELF_VSPACE)).is_ok() &&
        kproto::tcb::set_context(
            worker_tcb.cptr(),
            reinterpret_cast<std::uint64_t>(&ipc_roundtrip_worker),
            reinterpret_cast<std::uint64_t>(g_ipc_worker_stack) + sizeof(g_ipc_worker_stack)).is_ok() &&
        kproto::tcb::bind_sched_node(worker_tcb.cptr(), worker_sched.cptr()).is_ok();

    auto w_id = kproto::tcb::get_id(worker_tcb.cptr());
    auto w_tsc = kproto::tcb::get_cpu_time(worker_tcb.cptr());
    auto s_state = kproto::sched::get_state(worker_sched.cptr());
    tcb_ok = tcb_ok && w_id.is_ok() && w_id.value() != 0 &&
             w_tsc.is_ok() && s_state.is_ok() && s_state.value().has_tcb;

    g_ipc_ctx.recv_ep          = recv_ep.cptr();
    g_ipc_ctx.worker_recv_slot = worker_recv_slot.cptr();
    g_ipc_ctx.worker_send_cap  = worker_send_cap.cptr();
    g_ipc_ctx.worker_tcb       = worker_tcb.cptr();
    g_ipc_ctx.expected_badge   = TEST_BADGE;
    for (int i = 0; i < 6; ++i) {
        g_ipc_ctx.r1_data[i] = 0x10000000ULL + static_cast<std::uint64_t>(i);
        g_ipc_ctx.r2_data[i] = 0x20000000ULL + static_cast<std::uint64_t>(i);
    }
    g_ipc_ctx.r1_ok.store(false, std::impl::memory_order_release);
    g_ipc_ctx.r2_ok.store(false, std::impl::memory_order_release);
    g_ipc_ctx.worker_done.store(false, std::impl::memory_order_release);

    // Run worker so it blocks on sys::recv
    bool sw_ok = kproto::sched::switch_to(root_cptr(CAP_ROOT_SCHED_NODE), worker_sched.cptr(), 50000).is_ok();

    // Round 1: 6-word call (no cap)
    sys::Message req1{
        .data = {g_ipc_ctx.r1_data[0], g_ipc_ctx.r1_data[1], g_ipc_ctx.r1_data[2],
                 g_ipc_ctx.r1_data[3], g_ipc_ctx.r1_data[4], g_ipc_ctx.r1_data[5]},
        .send_cap = sys::CPTR_NULL,
        .cap_mode = IpcSendCapMode::NONE,
    };
    auto rep1 = sys::call(derived_ep.cptr(), req1);
    bool r1_call_ok = rep1.is_ok() && !rep1.value().has_cap &&
                      rep1.value().data[0] == 0x1111ULL && rep1.value().data[1] == 0x2222ULL &&
                      rep1.value().data[2] == 0x3333ULL && rep1.value().data[3] == 0x4444ULL &&
                      rep1.value().data[4] == 0x5555ULL && rep1.value().data[5] == 0x6666ULL;

    // Round 2: 5-word + cap (COPY) -> reply with cap (COPY_DELETE)
    sys::Message req2{
        .data = {g_ipc_ctx.r2_data[0], g_ipc_ctx.r2_data[1], g_ipc_ctx.r2_data[2],
                 g_ipc_ctx.r2_data[3], g_ipc_ctx.r2_data[4], 0x99999999ULL},
        .send_cap = notif_s.cptr(),
        .cap_mode = IpcSendCapMode::COPY,
    };
    auto rep2 = sys::call(minted_ep.cptr(), req2, caller_recv_slot.cptr());
    auto recv_cap_info = kproto::cnode::identify(sys::CPTR_ROOT, caller_recv_slot.cptr());
    auto worker_src_check = kproto::cnode::identify(sys::CPTR_ROOT, worker_send_cap.cptr());
    bool r2_call_ok = rep2.is_ok() && rep2.value().has_cap && rep2.value().data[5] == 0 &&
                      rep2.value().data[0] == 0xAAA1ULL && rep2.value().data[1] == 0xAAA2ULL &&
                      rep2.value().data[2] == 0xAAA3ULL && rep2.value().data[3] == 0xAAA4ULL &&
                      rep2.value().data[4] == 0xAAA5ULL &&
                      recv_cap_info.is_ok() &&
                      recv_cap_info.value().type == static_cast<std::uint8_t>(CapType::SendNotification) &&
                      !worker_src_check.is_ok(); // deleted by COPY_DELETE

    // Clean up worker & slots before resetting RAM
    (void)kproto::tcb::unbind_sched_node(worker_tcb.cptr());
    worker_sched.release_and_free();
    worker_tcb.release_and_free();
    worker_send_cap.release_and_free();
    worker_recv_slot.release_and_free();
    caller_recv_slot.release_and_free();
    derived_ep.release_and_free();
    minted_ep.release_and_free();
    send_ep.release_and_free();
    recv_ep.release_and_free();
    notif_s.release_and_free();
    notif_r.release_and_free();

    bool reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();

    TEST_REPORT("OZ_SYS", "4-primitive IPC (6-word & 5-word+Cap/COPY_DELETE) with kproto tcb/sched",
                ep_ok && nb_ok && tcb_ok && sw_ok &&
                g_ipc_ctx.r1_ok.load(std::impl::memory_order_acquire) &&
                g_ipc_ctx.r2_ok.load(std::impl::memory_order_acquire) &&
                r1_call_ok && r2_call_ok && reset_ok);
}

void test_cpu_irq_device_ioport_kproto() {
    ScopedRootSlot sub_ram, core0, irq_slot, notif_r, notif_s, port_slot;
    TEST_ASSERT("OZ_KPROTO", "Allocate root slots for cpu/irq/device/ioport tests",
                sub_ram.is_valid() && core0.is_valid() && irq_slot.is_valid() &&
                notif_r.is_valid() && notif_s.is_valid() && port_slot.is_valid());
    TEST_ASSERT("OZ_KPROTO", "Slice RAM for cpu/irq tests",
                kproto::ram::slice(root_cptr(CAP_RAM), sub_ram.cptr(), 16).is_ok());

    auto cpu_cnt = kproto::cpu::get_cpu_count(root_cptr(CAP_CPU_CONTROL));
    bool cpu_ok = cpu_cnt.is_ok() && cpu_cnt.value().online_count >= 1 &&
                  kproto::cpu::create_core(root_cptr(CAP_CPU_CONTROL), 0, core0.cptr()).is_ok();
    auto cinfo = kproto::cpu::get_core_info(core0.cptr());
    cpu_ok = cpu_ok && cinfo.is_ok() && cinfo.value().cpu_id == 0 && cinfo.value().is_bsp();

    bool irq_ok =
        kproto::ram::retype(sub_ram.cptr(), CapType::RecvNotification, 0, notif_r.cptr()).is_ok() &&
        kproto::notif::create_send_notification(notif_r.cptr(), notif_s.cptr()).is_ok() &&
        kproto::cpu::create_irq_handler(core0.cptr(), 0xB0, irq_slot.cptr()).is_ok() &&
        kproto::irq::set_notification(irq_slot.cptr(), notif_s.cptr(), 0x40ULL, 0).is_ok() &&
        kproto::irq::configure_budget(irq_slot.cptr(), 10000, 1000).is_ok() &&
        kproto::irq::ack(irq_slot.cptr()).is_ok() &&
        kproto::irq::trigger(irq_slot.cptr()).is_ok();

    bool irq_delivered = false;
    for (int i = 0; i < 100000; ++i) {
        auto p = kproto::notif::poll(notif_r.cptr());
        if (p.is_ok() && (p.value().lo & 0x40ULL) != 0) {
            irq_delivered = true;
            break;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    irq_ok = irq_ok && irq_delivered &&
             kproto::irq::ack(irq_slot.cptr()).is_ok() &&
             kproto::irq::configure_budget(irq_slot.cptr(), 0, 0).is_ok() &&
             kproto::irq::set_notification(irq_slot.cptr(), sys::CPTR_NULL).is_ok();

    irq_slot.release_and_free();
    core0.release_and_free();
    notif_s.release_and_free();
    notif_r.release_and_free();
    bool reset_ok = kproto::ram::reset(sub_ram.cptr()).is_ok();

    // DeviceControl queries & DeviceInfoFlags consistency with DeviceOp::Reset(phase=1)
    const sys::CPtr dev_ctrl = root_cptr(CAP_DEVICE_CONTROL);
    auto grp_cnt = kproto::device::control_get_group_count(dev_ctrl);
    auto leg_info = kproto::device::control_get_legacy_irq_info(dev_ctrl);
    bool dev_ok = grp_cnt.is_ok() && leg_info.is_ok() && leg_info.value().max_gsi_exclusive > 0;
    bool flr_flags_ok = true;
    std::uint32_t checked_devices = 0;
    if (dev_ok) {
        for (std::uint32_t g = 0; g < grp_cnt.value().group_count && dev_ok; ++g) {
            auto d_cnt = kproto::device::control_get_group_device_count(dev_ctrl, g);
            if (!d_cnt.is_ok()) {
                dev_ok = false;
                break;
            }
            for (std::uint32_t i = 0; i < d_cnt.value(); ++i) {
                auto d_info = kproto::device::control_get_group_device_info(dev_ctrl, g, i);
                if (!d_info.is_ok()) {
                    dev_ok = false;
                    break;
                }
                ScopedRootSlot grp_slot, dev_slot;
                if (!grp_slot.is_valid() || !dev_slot.is_valid() ||
                    !kproto::device::control_create_group(dev_ctrl, g, grp_slot.cptr()).is_ok() ||
                    !kproto::device::group_create_device(
                         grp_slot.cptr(), d_info.value().segment_bdf, dev_slot.cptr())
                         .is_ok()) {
                    flr_flags_ok = false;
                } else {
                    auto rst = kproto::device::reset(dev_slot.cptr(), 1);
                    const OzError expected =
                        d_info.value().flr_capable() ? OzError::InvalidArgument
                                                     : OzError::NotSupported;
                    if (rst.is_ok() || rst.error() != expected) {
                        flr_flags_ok = false;
                    }
                    ++checked_devices;
                }
                dev_slot.release_and_free();
                grp_slot.release_and_free();
            }
        }
    }
    dev_ok = dev_ok && flr_flags_ok && checked_devices > 0;

    // IOPort subrange create + read
    auto io_create = kproto::ioport::create(root_cptr(CAP_ROOT_IOPORT), 0x80, 1, port_slot.cptr());
    auto io_val = kproto::ioport::in(port_slot.cptr(), 0x80, 1);
    bool io_ok = io_create.is_ok() && io_val.is_ok();

    // Check individual results so any failure pinpoints the exact protocol
    TEST_REPORT("OZ_KPROTO", "cpu control and core protocols", cpu_ok);
    TEST_REPORT("OZ_KPROTO", "irq budget/notif/trigger/ack protocol", irq_ok && reset_ok);
    TEST_REPORT("OZ_KPROTO", "device control enumeration protocol", dev_ok);
    TEST_REPORT("OZ_KPROTO", "ioport subrange create/in protocol", io_ok);
}

} // namespace

void run_oz_sys_kproto_tests() {
    oz::sys_debug_print("\n\r--- oz_sys & oz_kproto Layer 1/2 Unit Tests ---\n\r");
    test_no_implicit_cptr_conversion();
    test_cnode_and_ram_kproto();
    test_vspace_and_iopt_kproto();
    test_notif_kproto();
    test_ipc_tcb_sched_roundtrip();
    test_cpu_irq_device_ioport_kproto();
}

REGISTER_TEST_SUITE("oz_sys_kproto", run_oz_sys_kproto_tests);

} // namespace oz::ktest
