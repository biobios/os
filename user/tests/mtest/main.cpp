#include <oz/BootInfo.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/Result.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/boot_env/boot_env.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/ioport.hpp>
#include <oz/kproto/ipc.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/sched.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/kproto/vspace.hpp>
#include <oz/loader/loader.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/rt/rt.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace {

constexpr std::uint64_t INITRD_VADDR = 0x500000000000ULL;
constexpr std::uint64_t STAGING_VADDR = 0x550000000000ULL;
constexpr std::uint64_t SCRATCH_VADDR = 0x560000000000ULL;
constexpr std::uint64_t PAGE_SIZE = 4096ULL;
constexpr std::uint64_t MIB = 1024ULL * 1024ULL;
constexpr std::uint64_t CHUNK_2MIB = oz::memman::CHUNK_SIZE_BYTES;
constexpr std::uint64_t CHUNK_PAGES = oz::memman::CHUNK_PAGES;

// Root layout: 5 + 3 + 2 chunks = 20 MiB total across 3 roots (extra 16 pages each for headers).
constexpr std::uint64_t ROOT0_PAGES = (5ULL * CHUNK_PAGES) + 16ULL;
constexpr std::uint64_t ROOT1_PAGES = (3ULL * CHUNK_PAGES) + 16ULL;
constexpr std::uint64_t ROOT2_PAGES = (2ULL * CHUNK_PAGES) + 16ULL;
constexpr std::uint64_t EXPECTED_POOL_BYTES = 10ULL * CHUNK_2MIB;
constexpr std::uint64_t BOOTSTRAP_RAM_PAGES = 1024ULL; // 4 MiB for spawning memman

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
    log_str(ok ? "[MTEST][PASS] " : "[MTEST][FAIL] ");
    log_str(name);
    log_str("\n\r");
    if (ok) {
        ++g_passes;
    } else {
        ++g_failures;
    }
}

[[noreturn]] void exit_qemu() noexcept {
    log_str("\n\r[MTEST] Summary: passes=");
    log_dec(static_cast<std::uint64_t>(g_passes));
    log_str(" failures=");
    log_dec(static_cast<std::uint64_t>(g_failures));
    log_str("\n\r");
    const std::uint32_t exit_val = (g_failures == 0) ? 0x10U : 0x11U;
    (void)oz::kproto::ioport::out(oz::boot_env::root_ioport_cap(), 0xF4, 1, exit_val);
    oz::boot_env::halt();
}

// Temporary 4-page mapper using boot_env's own RAM for page tables so tested child RAM stays clean.
class ScratchMapper {
public:
    ScratchMapper(oz::sys::CPtr vspace, oz::sys::CPtr pt_ram, std::uint64_t vaddr) noexcept
        : vspace_(vspace),
          pt_ram_(pt_ram),
          vaddr_(vaddr),
          pml4_idx_((vaddr >> 39) & 0x1FFULL),
          pdpt_idx_((vaddr >> 30) & 0x1FFULL),
          pd_idx_((vaddr >> 21) & 0x1FFULL),
          pt_base_idx_((vaddr >> 12) & 0x1FFULL) {}

    ScratchMapper(const ScratchMapper&) = delete;
    ScratchMapper& operator=(const ScratchMapper&) = delete;

    ~ScratchMapper() noexcept {
        unmap_pages();
        if (mapped_l1_) {
            (void)oz::kproto::vspace::unmap(l2_.cptr(), pd_idx_);
        }
        if (mapped_l2_) {
            (void)oz::kproto::vspace::unmap(l3_.cptr(), pdpt_idx_);
        }
        if (mapped_l3_) {
            (void)oz::kproto::vspace::unmap(vspace_, pml4_idx_);
        }
    }

    [[nodiscard]] bool init() noexcept {
        auto r3 = oz::rt::RootCSpace::alloc();
        auto r2 = oz::rt::RootCSpace::alloc();
        auto r1 = oz::rt::RootCSpace::alloc();
        if (!r3.is_ok() || !r2.is_ok() || !r1.is_ok()) {
            return false;
        }
        l3_ = std::move(r3.value());
        l2_ = std::move(r2.value());
        l1_ = std::move(r1.value());
        if (!oz::kproto::ram::retype(pt_ram_, oz::CapType::PageTable, 3, l3_.cptr()).is_ok() ||
            !oz::kproto::ram::retype(pt_ram_, oz::CapType::PageTable, 2, l2_.cptr()).is_ok() ||
            !oz::kproto::ram::retype(pt_ram_, oz::CapType::PageTable, 1, l1_.cptr()).is_ok()) {
            return false;
        }
        if (!oz::kproto::vspace::map_table(vspace_, pml4_idx_, l3_.cptr()).is_ok()) {
            return false;
        }
        mapped_l3_ = true;
        if (!oz::kproto::vspace::map_table(l3_.cptr(), pdpt_idx_, l2_.cptr()).is_ok()) {
            return false;
        }
        mapped_l2_ = true;
        if (!oz::kproto::vspace::map_table(l2_.cptr(), pd_idx_, l1_.cptr()).is_ok()) {
            return false;
        }
        mapped_l1_ = true;
        return true;
    }

    [[nodiscard]] bool map_rw(oz::sys::CPtr frame, std::size_t pages) noexcept {
        unmap_pages();
        if (!mapped_l1_ || pt_base_idx_ + pages > 512) {
            return false;
        }
        for (std::size_t i = 0; i < pages; ++i) {
            if (!oz::kproto::vspace::map_frame(
                     l1_.cptr(),
                     pt_base_idx_ + i,
                     frame,
                     oz::MapFrameFlags::WRITABLE,
                     static_cast<std::uint64_t>(i))
                     .is_ok()) {
                mapped_pages_ = i;
                unmap_pages();
                return false;
            }
        }
        mapped_pages_ = pages;
        return true;
    }

    void unmap_pages() noexcept {
        for (std::size_t i = 0; i < mapped_pages_; ++i) {
            (void)oz::kproto::vspace::unmap(l1_.cptr(), pt_base_idx_ + i);
        }
        mapped_pages_ = 0;
    }

    [[nodiscard]] std::uint8_t* ptr() const noexcept {
        return reinterpret_cast<std::uint8_t*>(vaddr_);
    }

private:
    oz::sys::CPtr vspace_{oz::sys::CPTR_NULL};
    oz::sys::CPtr pt_ram_{oz::sys::CPTR_NULL};
    std::uint64_t vaddr_{0};
    std::uint64_t pml4_idx_{0};
    std::uint64_t pdpt_idx_{0};
    std::uint64_t pd_idx_{0};
    std::uint64_t pt_base_idx_{0};
    oz::rt::OwnedCPtr l3_{};
    oz::rt::OwnedCPtr l2_{};
    oz::rt::OwnedCPtr l1_{};
    std::size_t mapped_pages_{0};
    bool mapped_l3_{false};
    bool mapped_l2_{false};
    bool mapped_l1_{false};
    [[maybe_unused]] std::uint8_t pad_[5]{};
};

[[nodiscard]] bool slice_ram(std::uint64_t pages, oz::rt::OwnedCPtr& out) noexcept {
    auto slot = oz::rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr cap = std::move(slot.value());
    if (!oz::kproto::ram::slice(oz::boot_env::ram_cap(), cap.cptr(), pages).is_ok()) {
        return false;
    }
    out = std::move(cap);
    return true;
}

[[nodiscard]] bool retype_obj(oz::sys::CPtr ram,
                              oz::CapType type,
                              std::uint64_t arg,
                              oz::rt::OwnedCPtr& out) noexcept {
    auto slot = oz::rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr cap = std::move(slot.value());
    if (!oz::kproto::ram::retype(ram, type, arg, cap.cptr()).is_ok()) {
        return false;
    }
    out = std::move(cap);
    return true;
}

[[nodiscard]] bool mint_ep(oz::sys::CPtr src,
                           oz::CapRights rights,
                           std::uint64_t badge,
                           oz::rt::OwnedCPtr& out) noexcept {
    auto slot = oz::rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr cap = std::move(slot.value());
    if (!oz::kproto::cnode::mint(oz::sys::CPTR_ROOT, cap.cptr(), src, rights, badge, 0).is_ok()) {
        return false;
    }
    out = std::move(cap);
    return true;
}

[[nodiscard]] bool copy_cap(oz::sys::CPtr src,
                            oz::CapRights rights,
                            oz::rt::OwnedCPtr& out) noexcept {
    auto slot = oz::rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr cap = std::move(slot.value());
    if (!oz::kproto::cnode::copy(oz::sys::CPTR_ROOT, cap.cptr(), src, rights).is_ok()) {
        return false;
    }
    out = std::move(cap);
    return true;
}

[[nodiscard]] bool verify_frame_rw(ScratchMapper& mapper,
                                   oz::sys::CPtr frame,
                                   std::size_t pages,
                                   std::uint8_t pattern) noexcept {
    if (!mapper.map_rw(frame, pages)) {
        return false;
    }
    std::uint8_t* p = mapper.ptr();
    const std::size_t bytes = pages * static_cast<std::size_t>(PAGE_SIZE);
    for (std::size_t i = 0; i < bytes; i += 64) {
        p[i] = static_cast<std::uint8_t>(pattern ^ static_cast<std::uint8_t>(i >> 6));
    }
    bool ok = true;
    for (std::size_t i = 0; i < bytes; i += 64) {
        const auto expected = static_cast<std::uint8_t>(pattern ^ static_cast<std::uint8_t>(i >> 6));
        if (p[i] != expected) {
            ok = false;
            break;
        }
    }
    mapper.unmap_pages();
    return ok;
}

[[nodiscard]] bool expect_admin_op_status(oz::sys::CPtr ep,
                                          oz::memman::Op op,
                                          std::uint64_t arg1,
                                          std::uint64_t arg2,
                                          oz::OzError expected) noexcept {
    oz::sys::Message msg{};
    msg.data[0] = static_cast<std::uint64_t>(op);
    msg.data[1] = arg1;
    msg.data[2] = arg2;
    auto res = oz::ipc::call<oz::memman::StatusResp>(ep, msg);
    return res.is_ok() && static_cast<oz::OzError>(res.value().status) == expected;
}

struct TestEnv {
    oz::rt::OwnedCPtr admin_ep{};
    ScratchMapper* mapper{nullptr};
    oz::memman::client::CreatedDomain dom_a{};
    oz::memman::client::CreatedDomain dom_b{};
    oz::memman::client::AllocatedChunk a1{};
    oz::memman::client::AllocatedChunk a2{};
    oz::memman::client::AllocatedChunk a3{};
    oz::memman::client::AllocatedChunk a2_reuse{};
    oz::memman::client::AllocatedChunk b1{};
    oz::memman::client::AllocatedChunk b2{};
    oz::rt::OwnedCPtr a1_frame{};
    oz::rt::OwnedCPtr b2_frame{};
};

TestEnv g_env{};

void run_t1_initial_stats() noexcept {
    auto ps0 = oz::memman::client::query_pool_stats(g_env.admin_ep.cptr());
    const bool t1_ok = ps0.is_ok() &&
                       ps0.value().root_ram_count == 3 &&
                       ps0.value().active_domain_count == 0 &&
                       ps0.value().allocated_chunk_count == 0 &&
                       ps0.value().free_chunk_count == 0 &&
                       ps0.value().allocated_bytes == 0 &&
                       ps0.value().free_bytes == EXPECTED_POOL_BYTES &&
                       ps0.value().total_managed_bytes == EXPECTED_POOL_BYTES;
    report("T1b: Initial QueryPoolStats (3 roots, 20 MiB free/managed)", t1_ok);
}

void run_t2_create_domain() noexcept {
    auto dom_a_res = oz::memman::client::create_domain(g_env.admin_ep.cptr(), 3ULL * MIB);
    bool t2_ok = dom_a_res.is_ok() &&
                 dom_a_res.value().domain_id != oz::memman::INVALID_DOMAIN_ID &&
                 dom_a_res.value().effective_quota_bytes == 4ULL * MIB &&
                 dom_a_res.value().alloc_ep.is_valid();
    if (dom_a_res.is_ok()) {
        g_env.dom_a = std::move(dom_a_res.value());
    }
    if (t2_ok) {
        auto id_ep = oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.dom_a.alloc_ep.cptr());
        auto ds_a =
            oz::memman::client::query_domain_stats(g_env.admin_ep.cptr(), g_env.dom_a.domain_id);
        t2_ok = id_ep.is_ok() &&
                static_cast<oz::CapType>(id_ep.value().type) == oz::CapType::SendEndpoint &&
                !oz::CapRights::from_raw(id_ep.value().rights).has(oz::SlotRights::REVOKE) &&
                ds_a.is_ok() &&
                ds_a.value().state == static_cast<std::uint32_t>(oz::memman::DomainState::Active) &&
                ds_a.value().quota_bytes == 4ULL * MIB &&
                ds_a.value().used_bytes == 0 &&
                ds_a.value().chunk_count == 0;
    }
    report("T2: CreateDomain(3 MiB -> 4 MiB) & restricted alloc_ep rights", t2_ok);
}

void run_t3_privilege_separation() noexcept {
    oz::rt::OwnedCPtr query_only_ep{}, bad_badge_ep{};
    const oz::CapRights ep_basic =
        oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT);
    const bool t3_mint_ok =
        mint_ep(g_env.admin_ep.cptr(),
                ep_basic,
                oz::memman::badge::PERM_QUERY_STATS,
                query_only_ep) &&
        mint_ep(g_env.admin_ep.cptr(), ep_basic, 1ULL << 10, bad_badge_ep);
    bool t3_ok = t3_mint_ok && g_env.dom_a.alloc_ep.is_valid();
    if (t3_ok) {
        oz::memman::AllocFailureDetail det{};
        auto a_on_admin = oz::memman::client::alloc_chunk(g_env.admin_ep.cptr(), CHUNK_2MIB, &det);
        auto r_on_admin = oz::memman::client::release_chunk(g_env.admin_ep.cptr(), 1ULL);
        auto cd_on_alloc =
            oz::memman::client::create_domain(g_env.dom_a.alloc_ep.cptr(), CHUNK_2MIB);
        auto uq_on_alloc = oz::memman::client::update_quota(
            g_env.dom_a.alloc_ep.cptr(), g_env.dom_a.domain_id, CHUNK_2MIB);
        auto rc_on_alloc = oz::memman::client::reclaim_domain(
            g_env.dom_a.alloc_ep.cptr(), g_env.dom_a.domain_id);
        auto qp_on_alloc = oz::memman::client::query_pool_stats(g_env.dom_a.alloc_ep.cptr());
        auto qd_on_alloc = oz::memman::client::query_domain_stats(
            g_env.dom_a.alloc_ep.cptr(), g_env.dom_a.domain_id);

        auto q_on_ro = oz::memman::client::query_pool_stats(query_only_ep.cptr());
        auto cd_on_ro = oz::memman::client::create_domain(query_only_ep.cptr(), CHUNK_2MIB);
        auto uq_on_ro = oz::memman::client::update_quota(
            query_only_ep.cptr(), g_env.dom_a.domain_id, CHUNK_2MIB);
        auto rc_on_ro =
            oz::memman::client::reclaim_domain(query_only_ep.cptr(), g_env.dom_a.domain_id);

        auto q_on_bad = oz::memman::client::query_pool_stats(bad_badge_ep.cptr());
        const bool unk_ok = expect_admin_op_status(
            g_env.admin_ep.cptr(),
            static_cast<oz::memman::Op>(0xDEAD),
            0,
            0,
            oz::OzError::InvalidArgument);

        t3_ok = !a_on_admin.is_ok() && a_on_admin.error() == oz::OzError::PermissionDenied &&
                !r_on_admin.is_ok() && r_on_admin.error() == oz::OzError::PermissionDenied &&
                !cd_on_alloc.is_ok() && cd_on_alloc.error() == oz::OzError::PermissionDenied &&
                !uq_on_alloc.is_ok() && uq_on_alloc.error() == oz::OzError::PermissionDenied &&
                !rc_on_alloc.is_ok() && rc_on_alloc.error() == oz::OzError::PermissionDenied &&
                !qp_on_alloc.is_ok() && qp_on_alloc.error() == oz::OzError::PermissionDenied &&
                !qd_on_alloc.is_ok() && qd_on_alloc.error() == oz::OzError::PermissionDenied &&
                q_on_ro.is_ok() &&
                !cd_on_ro.is_ok() && cd_on_ro.error() == oz::OzError::PermissionDenied &&
                !uq_on_ro.is_ok() && uq_on_ro.error() == oz::OzError::PermissionDenied &&
                !rc_on_ro.is_ok() && rc_on_ro.error() == oz::OzError::PermissionDenied &&
                !q_on_bad.is_ok() && q_on_bad.error() == oz::OzError::PermissionDenied &&
                unk_ok;
    }
    report("T3: Badge privilege separation (admin/alloc/query-only/unknown)", t3_ok);
}

void run_t4_alloc_and_quota() noexcept {
    oz::memman::AllocFailureDetail det{};
    auto a_zero = oz::memman::client::alloc_chunk(g_env.dom_a.alloc_ep.cptr(), 0, &det);
    auto a1_res =
        oz::memman::client::alloc_chunk(g_env.dom_a.alloc_ep.cptr(), 100ULL * 1024ULL, &det);
    if (a1_res.is_ok()) {
        g_env.a1 = std::move(a1_res.value());
    }
    bool t4_a1_ok = !a_zero.is_ok() && a_zero.error() == oz::OzError::InvalidArgument &&
                    a1_res.is_ok() && g_env.a1.actual_size_bytes == CHUNK_2MIB &&
                    g_env.a1.ram_cap.is_valid();
    if (t4_a1_ok) {
        auto id_ram = oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.a1.ram_cap.cptr());
        const oz::CapRights r = id_ram.is_ok() ? oz::CapRights::from_raw(id_ram.value().rights)
                                               : oz::CapRights::NONE;
        auto client_reset = oz::kproto::ram::reset(g_env.a1.ram_cap.cptr());
        const bool frame_ok =
            retype_obj(g_env.a1.ram_cap.cptr(), oz::CapType::Frame, 4, g_env.a1_frame) &&
            verify_frame_rw(*g_env.mapper, g_env.a1_frame.cptr(), 4, 0x5AU);
        t4_a1_ok = id_ram.is_ok() &&
                   static_cast<oz::CapType>(id_ram.value().type) == oz::CapType::Ram &&
                   r.has_object(oz::ObjectRights::Ram::RETYPE | oz::ObjectRights::Ram::SLICE) &&
                   !r.has_object(oz::ObjectRights::Ram::RESET) &&
                   !r.has(oz::SlotRights::REVOKE) &&
                   !client_reset.is_ok() && client_reset.error() == oz::OzError::PermissionDenied &&
                   frame_ok;
    }

    auto a2_res = oz::memman::client::alloc_chunk(g_env.dom_a.alloc_ep.cptr(), CHUNK_2MIB, &det);
    if (a2_res.is_ok()) {
        g_env.a2 = std::move(a2_res.value());
    }
    oz::memman::AllocFailureDetail q_det = oz::memman::AllocFailureDetail::None;
    auto a3_over = oz::memman::client::alloc_chunk(g_env.dom_a.alloc_ep.cptr(), CHUNK_2MIB, &q_det);
    const bool t4_ok = t4_a1_ok && a2_res.is_ok() && g_env.a2.actual_size_bytes == CHUNK_2MIB &&
                       !a3_over.is_ok() && a3_over.error() == oz::OzError::OutOfMemory &&
                       q_det == oz::memman::AllocFailureDetail::QuotaExceeded;
    report("T4: AllocChunk rounding, stripped RESET/REVOKE, Frame R/W, QuotaExceeded", t4_ok);
}

void run_t5_multi_domain() noexcept {
    auto dom_b_res = oz::memman::client::create_domain(g_env.admin_ep.cptr(), 6ULL * MIB);
    bool t5_ok = dom_b_res.is_ok() && dom_b_res.value().effective_quota_bytes == 6ULL * MIB;
    if (dom_b_res.is_ok()) {
        g_env.dom_b = std::move(dom_b_res.value());
    }
    if (t5_ok) {
        oz::memman::AllocFailureDetail det{};
        auto b1_res = oz::memman::client::alloc_chunk(g_env.dom_b.alloc_ep.cptr(), CHUNK_2MIB, &det);
        auto b2_res = oz::memman::client::alloc_chunk(g_env.dom_b.alloc_ep.cptr(), 4ULL * MIB, &det);
        if (b1_res.is_ok()) {
            g_env.b1 = std::move(b1_res.value());
        }
        if (b2_res.is_ok()) {
            g_env.b2 = std::move(b2_res.value());
        }
        auto b2_info = g_env.b2.ram_cap.is_valid()
                           ? oz::kproto::ram::get_info(g_env.b2.ram_cap.cptr())
                           : oz::Result<oz::kproto::ram::RamInfo>(oz::OzError::InvalidCptr);
        auto xrel =
            oz::memman::client::release_chunk(g_env.dom_b.alloc_ep.cptr(), g_env.a1.chunk_token);
        auto bogus = oz::memman::client::release_chunk(g_env.dom_b.alloc_ep.cptr(), 0x12340000ULL);
        t5_ok = b1_res.is_ok() && b2_res.is_ok() &&
                g_env.b2.actual_size_bytes == 4ULL * MIB &&
                b2_info.is_ok() && b2_info.value().total_bytes == 4ULL * MIB &&
                retype_obj(g_env.b2.ram_cap.cptr(), oz::CapType::Frame, 4, g_env.b2_frame) &&
                verify_frame_rw(*g_env.mapper, g_env.b2_frame.cptr(), 4, 0xC3U) &&
                !xrel.is_ok() && xrel.error() == oz::OzError::PermissionDenied &&
                !bogus.is_ok() && bogus.error() == oz::OzError::NotFound;
    }
    report("T5: Multi-domain 2M+4M contiguous chunk & cross-domain ReleaseChunk denied", t5_ok);
}

void run_t6_update_quota() noexcept {
    oz::memman::AllocFailureDetail det{};
    const bool shrink_ok = oz::memman::client::update_quota(
                               g_env.admin_ep.cptr(), g_env.dom_a.domain_id, CHUNK_2MIB)
                               .is_ok();
    oz::memman::AllocFailureDetail shrink_det = oz::memman::AllocFailureDetail::None;
    auto a_shrunk =
        oz::memman::client::alloc_chunk(g_env.dom_a.alloc_ep.cptr(), CHUNK_2MIB, &shrink_det);
    const bool a1_still_ok = verify_frame_rw(*g_env.mapper, g_env.a1_frame.cptr(), 4, 0x99U);
    const bool expand_ok = oz::memman::client::update_quota(
                               g_env.admin_ep.cptr(), g_env.dom_a.domain_id, 6ULL * MIB)
                               .is_ok();
    auto a3_res = oz::memman::client::alloc_chunk(g_env.dom_a.alloc_ep.cptr(), CHUNK_2MIB, &det);
    if (a3_res.is_ok()) {
        g_env.a3 = std::move(a3_res.value());
    }
    const bool t6_ok = shrink_ok &&
                       !a_shrunk.is_ok() && a_shrunk.error() == oz::OzError::OutOfMemory &&
                       shrink_det == oz::memman::AllocFailureDetail::QuotaExceeded &&
                       a1_still_ok && expand_ok && a3_res.is_ok() &&
                       g_env.a3.actual_size_bytes == CHUNK_2MIB;
    report("T6: UpdateQuota shrink preserves live chunks & expand enables allocation", t6_ok);
}

void run_t7_release_and_reuse() noexcept {
    oz::memman::AllocFailureDetail det{};
    const bool rel_ok =
        oz::memman::client::release_chunk(g_env.dom_a.alloc_ep.cptr(), g_env.a2.chunk_token).is_ok();
    auto a2_after = oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.a2.ram_cap.cptr());
    g_env.a2.ram_cap.reset();
    auto ds_a_rel =
        oz::memman::client::query_domain_stats(g_env.admin_ep.cptr(), g_env.dom_a.domain_id);
    auto ps_rel = oz::memman::client::query_pool_stats(g_env.admin_ep.cptr());
    auto a2_reuse_res =
        oz::memman::client::alloc_chunk(g_env.dom_a.alloc_ep.cptr(), CHUNK_2MIB, &det);
    if (a2_reuse_res.is_ok()) {
        g_env.a2_reuse = std::move(a2_reuse_res.value());
    }
    auto ps_reuse = oz::memman::client::query_pool_stats(g_env.admin_ep.cptr());
    auto reuse_info = g_env.a2_reuse.ram_cap.is_valid()
                          ? oz::kproto::ram::get_info(g_env.a2_reuse.ram_cap.cptr())
                          : oz::Result<oz::kproto::ram::RamInfo>(oz::OzError::InvalidCptr);
    const bool t7_ok = rel_ok && !a2_after.is_ok() &&
                       ds_a_rel.is_ok() && ds_a_rel.value().used_bytes == 4ULL * MIB &&
                       ds_a_rel.value().chunk_count == 2 &&
                       ps_rel.is_ok() && ps_rel.value().free_chunk_count == 1 &&
                       ps_rel.value().total_managed_bytes == EXPECTED_POOL_BYTES &&
                       a2_reuse_res.is_ok() &&
                       ps_reuse.is_ok() && ps_reuse.value().free_chunk_count == 0 &&
                       reuse_info.is_ok() && reuse_info.value().remaining_bytes == CHUNK_2MIB;
    report("T7: Mid-lifetime ReleaseChunk revokes/resets & subsequent AllocChunk reuses", t7_ok);
}

void run_t8_reclaim_domain() noexcept {
    oz::rt::OwnedCPtr a3_frame{}, a3_ep{}, a3_sched{};
    const bool t8_objs_ok =
        retype_obj(g_env.a3.ram_cap.cptr(), oz::CapType::Frame, 1, a3_frame) &&
        retype_obj(g_env.a3.ram_cap.cptr(), oz::CapType::RecvEndpoint, 0, a3_ep) &&
        retype_obj(g_env.a3.ram_cap.cptr(), oz::CapType::SchedNode, 0, a3_sched);
    const bool rec_a_ok =
        oz::memman::client::reclaim_domain(g_env.admin_ep.cptr(), g_env.dom_a.domain_id).is_ok();
    const bool ep_revoked =
        !oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.dom_a.alloc_ep.cptr()).is_ok();
    const bool rams_revoked =
        !oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.a1.ram_cap.cptr()).is_ok() &&
        !oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.a2_reuse.ram_cap.cptr()).is_ok() &&
        !oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.a3.ram_cap.cptr()).is_ok();
    const bool objs_revoked =
        !oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.a1_frame.cptr()).is_ok() &&
        !oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, a3_frame.cptr()).is_ok() &&
        !oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, a3_ep.cptr()).is_ok() &&
        !oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, a3_sched.cptr()).is_ok();
    auto ds_a_gone =
        oz::memman::client::query_domain_stats(g_env.admin_ep.cptr(), g_env.dom_a.domain_id);
    auto rec_a_again =
        oz::memman::client::reclaim_domain(g_env.admin_ep.cptr(), g_env.dom_a.domain_id);
    auto ps_after_a = oz::memman::client::query_pool_stats(g_env.admin_ep.cptr());

    g_env.a1_frame.reset();
    a3_frame.reset();
    a3_ep.reset();
    a3_sched.reset();
    g_env.a1.ram_cap.reset();
    g_env.a2_reuse.ram_cap.reset();
    g_env.a3.ram_cap.reset();
    g_env.dom_a.alloc_ep.reset();

    const bool t8_ok = t8_objs_ok && rec_a_ok && ep_revoked && rams_revoked && objs_revoked &&
                       !ds_a_gone.is_ok() && ds_a_gone.error() == oz::OzError::NotFound &&
                       !rec_a_again.is_ok() && rec_a_again.error() == oz::OzError::NotFound &&
                       ps_after_a.is_ok() && ps_after_a.value().allocated_bytes == 6ULL * MIB &&
                       ps_after_a.value().free_bytes == EXPECTED_POOL_BYTES - (6ULL * MIB) &&
                       ps_after_a.value().total_managed_bytes == EXPECTED_POOL_BYTES;
    report("T8: ReclaimDomain revokes alloc_ep/child RAMs/objects & restores 6 MiB", t8_ok);

    const bool rec_b_ok =
        oz::memman::client::reclaim_domain(g_env.admin_ep.cptr(), g_env.dom_b.domain_id).is_ok();
    g_env.b2_frame.reset();
    g_env.b1.ram_cap.reset();
    g_env.b2.ram_cap.reset();
    g_env.dom_b.alloc_ep.reset();
    if (!rec_b_ok) {
        report("T8 cleanup: ReclaimDomain(B)", false);
    }
}

void run_t9_exhaust_and_coalesce() noexcept {
    oz::memman::AllocFailureDetail det{};
    auto dom_c_res = oz::memman::client::create_domain(g_env.admin_ep.cptr(), 24ULL * MIB);
    oz::memman::client::CreatedDomain dom_c =
        dom_c_res.is_ok() ? std::move(dom_c_res.value()) : oz::memman::client::CreatedDomain{};
    // T8 leaves Root 0 with 3x2M+1x4M free, Root 1 with 1x2M free + 4M unsliced, Root 2 with 4M unsliced.
    // Allocating 8x2M + 1x4M fills all 20 MiB exactly with zero unsliced bytes remaining.
    oz::rt::OwnedCPtr c_rams[9]{};
    bool c_alloc_ok = dom_c_res.is_ok();
    for (std::size_t i = 0; i < 8 && c_alloc_ok; ++i) {
        auto cr = oz::memman::client::alloc_chunk(dom_c.alloc_ep.cptr(), CHUNK_2MIB, &det);
        if (!cr.is_ok() || cr.value().actual_size_bytes != CHUNK_2MIB) {
            c_alloc_ok = false;
            break;
        }
        c_rams[i] = std::move(cr.value().ram_cap);
    }
    if (c_alloc_ok) {
        auto cr4 = oz::memman::client::alloc_chunk(dom_c.alloc_ep.cptr(), 4ULL * MIB, &det);
        if (!cr4.is_ok() || cr4.value().actual_size_bytes != 4ULL * MIB) {
            c_alloc_ok = false;
        } else {
            c_rams[8] = std::move(cr4.value().ram_cap);
        }
    }
    oz::memman::AllocFailureDetail exh_det = oz::memman::AllocFailureDetail::None;
    auto c_exh = oz::memman::client::alloc_chunk(dom_c.alloc_ep.cptr(), CHUNK_2MIB, &exh_det);
    auto ps_full = oz::memman::client::query_pool_stats(g_env.admin_ep.cptr());
    const bool rec_c_ok =
        oz::memman::client::reclaim_domain(g_env.admin_ep.cptr(), dom_c.domain_id).is_ok();
    for (auto& r : c_rams) {
        r.reset();
    }
    dom_c.alloc_ep.reset();

    auto ps_idle = oz::memman::client::query_pool_stats(g_env.admin_ep.cptr());
    auto dom_d_res = oz::memman::client::create_domain(g_env.admin_ep.cptr(), 10ULL * MIB);
    oz::memman::client::CreatedDomain dom_d =
        dom_d_res.is_ok() ? std::move(dom_d_res.value()) : oz::memman::client::CreatedDomain{};
    auto d8_res = dom_d_res.is_ok()
                      ? oz::memman::client::alloc_chunk(dom_d.alloc_ep.cptr(), 8ULL * MIB, &det)
                      : oz::Result<oz::memman::client::AllocatedChunk>(oz::OzError::InvalidCptr);
    oz::memman::client::AllocatedChunk d8 =
        d8_res.is_ok() ? std::move(d8_res.value()) : oz::memman::client::AllocatedChunk{};
    oz::rt::OwnedCPtr d8_frame{};
    auto d8_info = d8.ram_cap.is_valid()
                       ? oz::kproto::ram::get_info(d8.ram_cap.cptr())
                       : oz::Result<oz::kproto::ram::RamInfo>(oz::OzError::InvalidCptr);
    const bool d8_frame_ok =
        d8.ram_cap.is_valid() && retype_obj(d8.ram_cap.cptr(), oz::CapType::Frame, 16, d8_frame);
    const bool rec_d_ok =
        dom_d_res.is_ok() &&
        oz::memman::client::reclaim_domain(g_env.admin_ep.cptr(), dom_d.domain_id).is_ok();
    d8_frame.reset();
    d8.ram_cap.reset();
    dom_d.alloc_ep.reset();
    auto ps_final9 = oz::memman::client::query_pool_stats(g_env.admin_ep.cptr());

    const bool t9_ok = c_alloc_ok &&
                       !c_exh.is_ok() && c_exh.error() == oz::OzError::OutOfMemory &&
                       exh_det == oz::memman::AllocFailureDetail::PoolExhausted &&
                       ps_full.is_ok() && ps_full.value().allocated_bytes == EXPECTED_POOL_BYTES &&
                       ps_full.value().free_bytes == 0 &&
                       rec_c_ok &&
                       ps_idle.is_ok() && ps_idle.value().allocated_bytes == 0 &&
                       ps_idle.value().free_chunk_count == 9 &&
                       ps_idle.value().free_bytes == EXPECTED_POOL_BYTES &&
                       d8_res.is_ok() && d8.actual_size_bytes == 8ULL * MIB &&
                       d8_info.is_ok() && d8_info.value().total_bytes == 8ULL * MIB &&
                       d8_frame_ok && rec_d_ok &&
                       ps_final9.is_ok() && ps_final9.value().allocated_bytes == 0 &&
                       ps_final9.value().free_bytes == EXPECTED_POOL_BYTES &&
                       ps_final9.value().total_managed_bytes == EXPECTED_POOL_BYTES;
    report("T9: Pool exhaustion & idle-root coalescing (8 MiB contiguous)", t9_ok);
}

void run_t10_reply_error_rollback() noexcept {
    oz::memman::AllocFailureDetail det{};
    const oz::CapRights no_grant =
        oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE);
    oz::rt::OwnedCPtr ng_admin{}, ng_alloc{};
    const bool ng_admin_ok = copy_cap(g_env.admin_ep.cptr(), no_grant, ng_admin);
    auto ng_cd = ng_admin_ok
                     ? oz::memman::client::create_domain(ng_admin.cptr(), CHUNK_2MIB)
                     : oz::Result<oz::memman::client::CreatedDomain>(oz::OzError::InvalidCptr);
    auto ps_after_ng_cd = oz::memman::client::query_pool_stats(g_env.admin_ep.cptr());

    auto dom_e_res = oz::memman::client::create_domain(g_env.admin_ep.cptr(), 4ULL * MIB);
    oz::memman::client::CreatedDomain dom_e =
        dom_e_res.is_ok() ? std::move(dom_e_res.value()) : oz::memman::client::CreatedDomain{};
    const bool ng_alloc_ok =
        dom_e_res.is_ok() && copy_cap(dom_e.alloc_ep.cptr(), no_grant, ng_alloc);
    auto ng_ac = ng_alloc_ok
                     ? oz::memman::client::alloc_chunk(ng_alloc.cptr(), CHUNK_2MIB, &det)
                     : oz::Result<oz::memman::client::AllocatedChunk>(oz::OzError::InvalidCptr);
    auto ds_e = dom_e_res.is_ok()
                    ? oz::memman::client::query_domain_stats(g_env.admin_ep.cptr(), dom_e.domain_id)
                    : oz::Result<oz::memman::QueryDomainStatsResp>(oz::OzError::InvalidCptr);
    const bool rec_e_ok =
        dom_e_res.is_ok() &&
        oz::memman::client::reclaim_domain(g_env.admin_ep.cptr(), dom_e.domain_id).is_ok();
    ng_admin.reset();
    ng_alloc.reset();
    dom_e.alloc_ep.reset();
    auto ps_end = oz::memman::client::query_pool_stats(g_env.admin_ep.cptr());

    const bool t10_ok = ng_admin_ok &&
                        !ng_cd.is_ok() && ng_cd.error() == oz::OzError::PermissionDenied &&
                        ps_after_ng_cd.is_ok() && ps_after_ng_cd.value().active_domain_count == 0 &&
                        ng_alloc_ok &&
                        !ng_ac.is_ok() && ng_ac.error() == oz::OzError::PermissionDenied &&
                        ds_e.is_ok() && ds_e.value().used_bytes == 0 &&
                        ds_e.value().chunk_count == 0 &&
                        rec_e_ok &&
                        ps_end.is_ok() && ps_end.value().active_domain_count == 0 &&
                        ps_end.value().allocated_bytes == 0 &&
                        ps_end.value().free_bytes == EXPECTED_POOL_BYTES &&
                        ps_end.value().total_managed_bytes == EXPECTED_POOL_BYTES;
    report("T10: Phase-1 reply error rollback leaks no domain or chunk", t10_ok);
}

} // namespace

extern "C" int oz_boot_main(const oz::BootInfo* boot_info) {
    log_str("\n\r========================================================\n\r");
    log_str(" [OZ_OS] Tier-1 MemMan Test Runner (mtest, pure Tier-0)\n\r");
    log_str("========================================================\n\r");

    if (!boot_info || boot_info->initrd_size == 0) {
        report("BootInfo present with InitRD", false);
        exit_qemu();
    }

    const std::size_t initrd_pages =
        static_cast<std::size_t>((boot_info->initrd_size + boot_info->initrd_offset + 4095ULL) / 4096ULL);
    if (!oz::boot_env::map_frame(
             INITRD_VADDR, oz::boot_env::initrd_cap(), initrd_pages, oz::MapFrameFlags::NONE)
             .is_ok()) {
        report("Map InitRD read-only", false);
        exit_qemu();
    }

    const auto* initrd_ptr =
        reinterpret_cast<const std::uint8_t*>(INITRD_VADDR + boot_info->initrd_offset);
    const auto initrd_size = static_cast<std::size_t>(boot_info->initrd_size);

    const oz::loader::TarFile mem_elf = oz::loader::tar_find_file(initrd_ptr, initrd_size, "memman");
    if (!mem_elf.data) {
        report("Find Tier-1 memman binary in initrd", false);
        exit_qemu();
    }

    // T1a: Manifest v2 check.
    oz::proc_env::Manifest mf{};
    const bool mf_ok = oz::loader::parse_manifest(mem_elf.data, mem_elf.size, mf) &&
                       mf.root_cnode_size_bits == 12 &&
                       mf.heap_policy == oz::proc_env::HeapPolicy::None &&
                       mf.initial_heap_size == 0 &&
                       mf.provides_name("svc/memman") &&
                       mf.requires_name(oz::memman::init_caps::CTRL_EP);
    report("T1a: memman Manifest v2 (bits=12, HeapPolicy::None, svc/memman)", mf_ok);

    // Prepare bootstrap RAM + 3 root RamObjects (10+6+4 = 20 MiB managed).
    oz::rt::OwnedCPtr spawn_ram{}, root0{}, root1{}, root2{}, ram_cnode{};
    oz::rt::OwnedCPtr ctrl_recv{}, temp_sched{};
    const bool setup_ok = slice_ram(BOOTSTRAP_RAM_PAGES, spawn_ram) &&
                          slice_ram(ROOT0_PAGES, root0) &&
                          slice_ram(ROOT1_PAGES, root1) &&
                          slice_ram(ROOT2_PAGES, root2) &&
                          retype_obj(oz::boot_env::ram_cap(), oz::CapType::CNode, 4, ram_cnode) &&
                          retype_obj(oz::boot_env::ram_cap(), oz::CapType::RecvEndpoint, 0, ctrl_recv) &&
                          retype_obj(oz::boot_env::ram_cap(), oz::CapType::SchedNode, 0, temp_sched);
    if (!setup_ok) {
        report("Bootstrap RAM/CNode/Endpoint setup", false);
        exit_qemu();
    }

    const std::uint8_t root_bits = oz::rt::RootCSpace::root_size_bits();
    const oz::sys::CPtr cn_slot0{oz::compose_cptr(ram_cnode.cptr().raw, 0, 4, root_bits)};
    const oz::sys::CPtr cn_slot1{oz::compose_cptr(ram_cnode.cptr().raw, 1, 4, root_bits)};
    const bool cn_ok =
        oz::kproto::cnode::copy(
            oz::sys::CPTR_ROOT, cn_slot0, root0.cptr(), oz::memman::ROOT_RAM_REQUIRED_RIGHTS)
            .is_ok() &&
        oz::kproto::cnode::copy(
            oz::sys::CPTR_ROOT, cn_slot1, root1.cptr(), oz::memman::ROOT_RAM_REQUIRED_RIGHTS)
            .is_ok();
    if (!cn_ok) {
        report("Populate memman/ram_cnode slots 0 and 1", false);
        exit_qemu();
    }

    auto admin_slot = oz::rt::RootCSpace::alloc();
    if (!admin_slot.is_ok() ||
        !oz::kproto::ipc::create_send_endpoint(
             ctrl_recv.cptr(),
             admin_slot.value().cptr(),
             oz::CapRights::for_endpoint(
                 oz::SlotRights::DUPLICATE | oz::SlotRights::REVOKE,
                 oz::CommRights::GRANT | oz::CommRights::GRANT_REPLY),
             oz::memman::badge::ADMIN_UNBADGED)
             .is_ok()) {
        report("Create unbadged admin SendEndpoint", false);
        exit_qemu();
    }
    g_env.admin_ep = std::move(admin_slot.value());

    const oz::CapRights ram_cnode_rights = oz::CapRights::for_cnode(
        oz::SlotRights::DUPLICATE, oz::CommRights::GRANT, oz::ObjectRights::CNode::LOOKUP);
    const oz::loader::InitialCap init_caps[] = {
        {oz::memman::init_caps::CTRL_EP, ctrl_recv.cptr(), oz::memman::CTRL_EP_REQUIRED_RIGHTS, 0},
        {oz::memman::init_caps::RAM_CNODE, ram_cnode.cptr(), ram_cnode_rights, 4},
        {"memman/ram/0", root2.cptr(), oz::memman::ROOT_RAM_REQUIRED_RIGHTS, 0},
    };
    oz::loader::SpawnConfig spawn_cfg{};
    spawn_cfg.ram = spawn_ram.cptr();
    spawn_cfg.self_vspace = oz::boot_env::self_vspace();
    spawn_cfg.staging_vaddr = STAGING_VADDR;
    spawn_cfg.caps = init_caps;
    spawn_cfg.cap_count = 3;

    auto proc_res = oz::loader::spawn_process(spawn_cfg, mem_elf.data, mem_elf.size);
    if (!proc_res.is_ok()) {
        report("Spawn Tier-1 memman", false);
        exit_qemu();
    }
    oz::loader::SpawnedProcess mem_proc = std::move(proc_res.value());
    root0.reset();
    root1.reset();
    root2.reset();
    ram_cnode.reset();
    ctrl_recv.reset();

    // Boot memman into passive BlockedOnRecv state via disposable SchedNode.
    const bool boot_sched_ok =
        oz::kproto::tcb::bind_sched_node(mem_proc.tcb.cptr(), temp_sched.cptr()).is_ok() &&
        oz::kproto::sched::switch_to(oz::boot_env::root_sched_node_cap(), temp_sched.cptr(), 100000)
            .is_ok();
    auto st_res = oz::kproto::sched::get_state(temp_sched.cptr());
    const bool passive_ok =
        boot_sched_ok && st_res.is_ok() &&
        st_res.value().dispatch_state == oz::SchedNodeDispatchState::Unready;
    (void)oz::kproto::tcb::unbind_sched_node(mem_proc.tcb.cptr());
    temp_sched.reset();
    if (!passive_ok) {
        report("memman entered passive BlockedOnRecv state", false);
        exit_qemu();
    }

    ScratchMapper mapper(oz::boot_env::self_vspace(), oz::boot_env::ram_cap(), SCRATCH_VADDR);
    if (!mapper.init()) {
        report("Initialize ScratchMapper", false);
        exit_qemu();
    }
    g_env.mapper = &mapper;

    run_t1_initial_stats();
    run_t2_create_domain();
    run_t3_privilege_separation();
    run_t4_alloc_and_quota();
    run_t5_multi_domain();
    run_t6_update_quota();
    run_t7_release_and_reuse();
    run_t8_reclaim_domain();
    run_t9_exhaust_and_coalesce();
    run_t10_reply_error_rollback();

    g_env.mapper = nullptr;
    g_env.admin_ep.reset();
    mem_proc.tcb.reset();
    mem_proc.vspace.reset();
    mem_proc.cspace.reset();
    spawn_ram.reset();

    exit_qemu();
}
