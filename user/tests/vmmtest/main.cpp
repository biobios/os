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
#include <oz/kproto/notif.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/sched.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/kproto/vspace.hpp>
#include <oz/loader/loader.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/rt/rt.hpp>
#include <oz/vmm/protocol.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

extern "C" const std::uint8_t vmm_probe_code_start[];
extern "C" const std::uint8_t vmm_probe_code_end[];
extern "C" const std::uint8_t vmm_probe_read_start[];
extern "C" const std::uint8_t vmm_probe_read_end[];

__asm__(
    ".text\n"
    ".global vmm_probe_code_start\n"
    ".global vmm_probe_code_end\n"
    ".global vmm_probe_read_start\n"
    ".global vmm_probe_read_end\n"
    "vmm_probe_code_start:\n"
    "  mov (%rsp), %rdi\n"
    "  mov 8(%rsp), %rsi\n"
    "  mov (%rdi), %rax\n"
    "  xor $0x55AA, %rax\n"
    "  mov %rax, (%rsi)\n"
    "  movq $0x12345678, (%rdi)\n"
    "1:\n"
    "  jmp 1b\n"
    "vmm_probe_read_start:\n"
    "  mov (%rsp), %rdi\n"
    "  mov (%rdi), %rax\n"
    "2:\n"
    "  jmp 2b\n"
    "vmm_probe_read_end:\n"
    "vmm_probe_code_end:\n"
);

namespace {

constexpr std::uint64_t INITRD_VADDR = 0x500000000000ULL;
constexpr std::uint64_t STAGING_MEMMAN_VADDR = 0x550000000000ULL;
constexpr std::uint64_t STAGING_VMM_VADDR = 0x551000000000ULL;
constexpr std::uint64_t PAGE_SIZE = 4096ULL;
constexpr std::uint64_t MIB = 1024ULL * 1024ULL;
constexpr std::uint64_t CHUNK_PAGES = oz::memman::CHUNK_PAGES;

// 16 MiB total managed pool in memman across 2 roots (10 MiB + 6 MiB).
constexpr std::uint64_t ROOT0_PAGES = (5ULL * CHUNK_PAGES) + 16ULL;
constexpr std::uint64_t ROOT1_PAGES = (3ULL * CHUNK_PAGES) + 16ULL;
constexpr std::uint64_t BOOTSTRAP_RAM_PAGES = 1024ULL; // 4 MiB per spawned server

// Disjoint PML4 virtual addresses for adopted self-VSpace mappings (PML4[64..76]).
constexpr std::uint64_t VA_T4_WIN = 0x210000000000ULL;      // Domain B (PML4[66])
constexpr std::uint64_t VA_T7_BOUNDARY = 0x2180001FE000ULL; // Domain B (PML4[67], crosses 2 MiB L1)
constexpr std::uint64_t VA_T7_ALT_PML4 = 0x228000000000ULL; // Domain B (PML4[69])
constexpr std::uint64_t VA_T8_INITRD = 0x220000000000ULL;   // Domain A (PML4[68])
constexpr std::uint64_t VA_T9_DOM_A = 0x230000000000ULL;    // Domain A (PML4[70])
constexpr std::uint64_t VA_T9_DOM_B = 0x240000000000ULL;    // Domain B (PML4[72])
constexpr std::uint64_t VA_T10_STAGE_A = 0x250000000000ULL; // Domain A (PML4[74])
constexpr std::uint64_t VA_T10_STAGE_B = 0x258000000000ULL; // Domain B (PML4[75])

// Worker VSpace addresses (T10, VSpace created strictly by vmm::CreateVSpace).
constexpr std::uint64_t VA_W_CODE = 0x400000000000ULL;
constexpr std::uint64_t VA_W_STACK = 0x400000100000ULL;
constexpr std::uint64_t VA_W_SHARED_RO = 0x400000200000ULL;
constexpr std::uint64_t VA_W_OUT_RW = 0x400000300000ULL;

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
    log_str(ok ? "[VMMTEST][PASS] " : "[VMMTEST][FAIL] ");
    log_str(name);
    log_str("\n\r");
    if (ok) {
        ++g_passes;
    } else {
        ++g_failures;
    }
}

[[noreturn]] void exit_qemu() noexcept {
    log_str("\n\r[VMMTEST] Summary: passes=");
    log_dec(static_cast<std::uint64_t>(g_passes));
    log_str(" failures=");
    log_dec(static_cast<std::uint64_t>(g_failures));
    log_str("\n\r");
    const std::uint32_t exit_val = (g_failures == 0) ? 0x10U : 0x11U;
    (void)oz::kproto::ioport::out(oz::boot_env::root_ioport_cap(), 0xF4, 1, exit_val);
    oz::boot_env::halt();
}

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

[[nodiscard]] bool park_passive_server(const oz::loader::SpawnedProcess& proc,
                                       oz::sys::CPtr temp_sched) noexcept {
    if (!oz::kproto::tcb::bind_sched_node(proc.tcb.cptr(), temp_sched).is_ok()) {
        return false;
    }
    if (!oz::kproto::sched::switch_to(oz::boot_env::root_sched_node_cap(), temp_sched, 50000).is_ok()) {
        return false;
    }
    auto st = oz::kproto::sched::get_state(temp_sched);
    const bool parked =
        st.is_ok() && st.value().dispatch_state == oz::SchedNodeDispatchState::Unready;
    (void)oz::kproto::tcb::unbind_sched_node(proc.tcb.cptr());
    return parked;
}

struct TestEnv {
    const oz::BootInfo* boot_info{nullptr};
    oz::rt::OwnedCPtr mem_admin{};
    oz::rt::OwnedCPtr vmm_admin{};
    oz::memman::client::CreatedDomain mem_vmm_host{};
    oz::memman::client::CreatedDomain mem_a{};
    oz::memman::client::CreatedDomain mem_b{};
    oz::vmm::client::CreatedDomain dom_a{};
    oz::vmm::client::CreatedDomain dom_b{};
    std::uint64_t self_vs_a{oz::vmm::INVALID_VSPACE_ID};
    std::uint64_t self_vs_b{oz::vmm::INVALID_VSPACE_ID};
    oz::vmm::client::CreatedVSpace vs_a{};
    std::uint64_t initrd_vmo_id{oz::vmm::INVALID_VMO_ID};
    std::uint64_t initrd_frame_size{0};
};

TestEnv g_env{};

void run_t2_domains_and_privileges() noexcept {
    auto ma = oz::memman::client::create_domain(g_env.mem_admin.cptr(), 4ULL * MIB);
    auto mb = oz::memman::client::create_domain(g_env.mem_admin.cptr(), 2ULL * MIB);
    bool ok = ma.is_ok() && mb.is_ok();
    if (ma.is_ok()) {
        g_env.mem_a = std::move(ma.value());
    }
    if (mb.is_ok()) {
        g_env.mem_b = std::move(mb.value());
    }

    auto da = ok ? oz::vmm::client::create_domain(g_env.vmm_admin.cptr(), g_env.mem_a.alloc_ep.cptr())
                 : oz::Result<oz::vmm::client::CreatedDomain>(oz::OzError::InvalidCptr);
    auto db = ok ? oz::vmm::client::create_domain(g_env.vmm_admin.cptr(), g_env.mem_b.alloc_ep.cptr())
                 : oz::Result<oz::vmm::client::CreatedDomain>(oz::OzError::InvalidCptr);
    if (da.is_ok()) {
        g_env.dom_a = std::move(da.value());
    }
    if (db.is_ok()) {
        g_env.dom_b = std::move(db.value());
    }

    auto vs_adopt_a = da.is_ok()
                          ? oz::vmm::client::adopt_vspace(
                                g_env.vmm_admin.cptr(), g_env.dom_a.domain_id, oz::boot_env::self_vspace())
                          : oz::Result<std::uint64_t>(oz::OzError::InvalidCptr);
    auto vs_adopt_b = db.is_ok()
                          ? oz::vmm::client::adopt_vspace(
                                g_env.vmm_admin.cptr(), g_env.dom_b.domain_id, oz::boot_env::self_vspace())
                          : oz::Result<std::uint64_t>(oz::OzError::InvalidCptr);
    if (vs_adopt_a.is_ok()) {
        g_env.self_vs_a = vs_adopt_a.value();
    }
    if (vs_adopt_b.is_ok()) {
        g_env.self_vs_b = vs_adopt_b.value();
    }

    // Badge privilege separation & invalid capability validation.
    oz::rt::OwnedCPtr ro_admin{}, bad_admin{}, ng_alloc{}, dummy_frame{};
    const oz::CapRights ep_basic =
        oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT);
    const bool caps_ok =
        mint_ep(g_env.vmm_admin.cptr(), ep_basic, oz::vmm::badge::PERM_QUERY_STATS, ro_admin) &&
        mint_ep(g_env.vmm_admin.cptr(), ep_basic, 1ULL << 12, bad_admin) &&
        copy_cap(g_env.mem_a.alloc_ep.cptr(),
                 oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE),
                 ng_alloc) &&
        retype_obj(oz::boot_env::ram_cap(), oz::CapType::Frame, 1, dummy_frame);

    bool priv_ok = caps_ok && da.is_ok() && db.is_ok() && vs_adopt_a.is_ok() && vs_adopt_b.is_ok();
    if (priv_ok) {
        auto dom_cd = oz::vmm::client::create_domain(g_env.dom_a.vm_ep.cptr(), g_env.mem_a.alloc_ep.cptr());
        auto dom_qs = oz::vmm::client::query_stats(g_env.dom_a.vm_ep.cptr());
        auto dom_qi = oz::vmm::client::query_initrd_info(g_env.dom_a.vm_ep.cptr());
        auto adm_cv = oz::vmm::client::create_vmo(g_env.vmm_admin.cptr(), oz::vmm::VmoKind::Normal, PAGE_SIZE);
        auto adm_cvs = oz::vmm::client::create_vspace(g_env.vmm_admin.cptr());
        auto ro_qs = oz::vmm::client::query_stats(ro_admin.cptr());
        auto ro_cd = oz::vmm::client::create_domain(ro_admin.cptr(), g_env.mem_a.alloc_ep.cptr());
        auto bad_qs = oz::vmm::client::query_stats(bad_admin.cptr());
        auto bad_frame_cd = oz::vmm::client::create_domain(g_env.vmm_admin.cptr(), dummy_frame.cptr());
        auto ng_cd = oz::vmm::client::create_domain(g_env.vmm_admin.cptr(), ng_alloc.cptr());

        priv_ok = !dom_cd.is_ok() && dom_cd.error() == oz::OzError::PermissionDenied &&
                  !dom_qs.is_ok() && dom_qs.error() == oz::OzError::PermissionDenied &&
                  !dom_qi.is_ok() && dom_qi.error() == oz::OzError::PermissionDenied &&
                  !adm_cv.is_ok() && adm_cv.error() == oz::OzError::PermissionDenied &&
                  !adm_cvs.is_ok() && adm_cvs.error() == oz::OzError::PermissionDenied &&
                  ro_qs.is_ok() && ro_qs.value().active_domain_count == 2 &&
                  !ro_cd.is_ok() && ro_cd.error() == oz::OzError::PermissionDenied &&
                  !bad_qs.is_ok() && bad_qs.error() == oz::OzError::PermissionDenied &&
                  !bad_frame_cd.is_ok() && bad_frame_cd.error() == oz::OzError::InvalidArgument &&
                  !ng_cd.is_ok() && ng_cd.error() == oz::OzError::PermissionDenied;
    }
    report("T2: CreateDomain, adopt self VSpace, badge separation & cap checks", priv_ok);
}

void run_t3_bind_vspace_cap_and_billing() noexcept {
    auto cvs = oz::vmm::client::create_vspace(g_env.dom_a.vm_ep.cptr());
    bool ok = cvs.is_ok() && cvs.value().vspace_id != oz::vmm::INVALID_VSPACE_ID &&
              cvs.value().bind_only_cap.is_valid();
    if (cvs.is_ok()) {
        g_env.vs_a = std::move(cvs.value());
    }
    if (ok) {
        auto id_res = oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.vs_a.bind_only_cap.cptr());
        const oz::CapRights r = id_res.is_ok() ? oz::CapRights::from_raw(id_res.value().rights)
                                               : oz::CapRights::NONE;
        oz::rt::OwnedCPtr dummy_pt{}, dummy_tcb{};
        const bool prep_ok =
            retype_obj(oz::boot_env::ram_cap(), oz::CapType::PageTable, 3, dummy_pt) &&
            retype_obj(oz::boot_env::ram_cap(), oz::CapType::TCB, 0, dummy_tcb);

        const bool map_denied =
            prep_ok &&
            oz::kproto::vspace::map_table(g_env.vs_a.bind_only_cap.cptr(), 0, dummy_pt.cptr()).error() ==
                oz::OzError::PermissionDenied;
        const bool unmap_denied =
            prep_ok &&
            oz::kproto::vspace::unmap(g_env.vs_a.bind_only_cap.cptr(), 0).error() ==
                oz::OzError::PermissionDenied;
        const bool bind_ok =
            prep_ok &&
            oz::kproto::tcb::set_vspace(dummy_tcb.cptr(), g_env.vs_a.bind_only_cap.cptr()).is_ok();
        auto mem_ds = oz::memman::client::query_domain_stats(g_env.mem_admin.cptr(), g_env.mem_a.domain_id);

        ok = id_res.is_ok() &&
             static_cast<oz::CapType>(id_res.value().type) == oz::CapType::VSpace &&
             r.has_object(oz::ObjectRights::PageTable::BIND_VSPACE) &&
             !r.has_object(oz::ObjectRights::PageTable::MAP) &&
             !r.has_object(oz::ObjectRights::PageTable::UNMAP) &&
             !r.has(oz::SlotRights::REVOKE) &&
             map_denied && unmap_denied && bind_ok &&
             mem_ds.is_ok() && mem_ds.value().used_bytes == 2ULL * MIB;
    }
    report("T3: CreateVSpace BIND_VSPACE-only cap, MAP/UNMAP denied & 2 MiB billing", ok);
}

void run_t4_frame_pool_reuse_and_zeroing() noexcept {
    constexpr std::uint64_t VMO_BYTES = 8ULL * PAGE_SIZE;
    auto v1 = oz::vmm::client::create_vmo(g_env.dom_b.vm_ep.cptr(), oz::vmm::VmoKind::Normal, VMO_BYTES);
    bool ok = v1.is_ok() && v1.value().actual_size_bytes == VMO_BYTES;
    if (ok) {
        ok = oz::vmm::client::map_vmo(
                 g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T4_WIN,
                 v1.value().vmo_id, 0, VMO_BYTES,
                 oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                 .is_ok();
    }
    std::uint32_t retyped_after_first = 0;
    if (ok) {
        auto* p = reinterpret_cast<volatile std::uint8_t*>(VA_T4_WIN);
        for (std::uint64_t i = 0; i < VMO_BYTES; ++i) {
            p[i] = static_cast<std::uint8_t>(0xA5U ^ (i & 0xFFU));
        }
        auto ds1 = oz::vmm::client::query_domain_stats(g_env.dom_b.vm_ep.cptr());
        retyped_after_first = ds1.is_ok() ? ds1.value().retyped_frame_count : 0U;
        ok = ds1.is_ok() && ds1.value().chunk_count == 1 &&
             ds1.value().retyped_frame_count == 8 &&
             ds1.value().in_use_frame_count == 8 &&
             ds1.value().free_frame_count == 0;
    }
    if (ok) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_b.vm_ep.cptr(), v1.value().vmo_id).is_ok();
    }
    if (ok) {
        auto ds_mid = oz::vmm::client::query_domain_stats(g_env.dom_b.vm_ep.cptr());
        ok = ds_mid.is_ok() && ds_mid.value().in_use_frame_count == 0 &&
             ds_mid.value().free_frame_count == 8 &&
             ds_mid.value().pt_count == 0;
    }
    auto v2 = ok ? oz::vmm::client::create_vmo(g_env.dom_b.vm_ep.cptr(), oz::vmm::VmoKind::Normal, VMO_BYTES)
                 : oz::Result<oz::vmm::client::CreatedVmo>(oz::OzError::InvalidArgument);
    if (ok && v2.is_ok()) {
        auto ds2 = oz::vmm::client::query_domain_stats(g_env.dom_b.vm_ep.cptr());
        const bool mapped = oz::vmm::client::map_vmo(
                                g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T4_WIN,
                                v2.value().vmo_id, 0, VMO_BYTES,
                                oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                                .is_ok();
        bool all_zero = mapped;
        if (mapped) {
            const auto* p = reinterpret_cast<const volatile std::uint8_t*>(VA_T4_WIN);
            for (std::uint64_t i = 0; i < VMO_BYTES; ++i) {
                if (p[i] != 0) {
                    all_zero = false;
                    break;
                }
            }
        }
        const bool cleaned = oz::vmm::client::destroy_vmo(g_env.dom_b.vm_ep.cptr(), v2.value().vmo_id).is_ok();
        ok = ds2.is_ok() && ds2.value().chunk_count == 1 &&
             ds2.value().retyped_frame_count == retyped_after_first &&
             all_zero && cleaned;
    } else {
        ok = false;
    }
    report("T4: Single 2 MiB chunk coexistence, 4KB frame reuse & ScratchZeroer zeroing", ok);
}

void run_t5_multichunk_and_quota_rollback() noexcept {
    constexpr std::uint64_t VMO_PART_BYTES = 300ULL * PAGE_SIZE; // ~1.17 MiB
    auto v1 = oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::Normal, VMO_PART_BYTES);
    auto v2 = v1.is_ok()
                  ? oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::Normal, VMO_PART_BYTES)
                  : oz::Result<oz::vmm::client::CreatedVmo>(oz::OzError::OutOfMemory);
    auto ds_before = oz::vmm::client::query_domain_stats(g_env.dom_a.vm_ep.cptr());
    auto mem_before = oz::memman::client::query_domain_stats(g_env.mem_admin.cptr(), g_env.mem_a.domain_id);

    auto v_over = v2.is_ok()
                      ? oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::Normal, 500ULL * PAGE_SIZE)
                      : oz::Result<oz::vmm::client::CreatedVmo>(oz::OzError::InvalidArgument);
    auto ds_after = oz::vmm::client::query_domain_stats(g_env.dom_a.vm_ep.cptr());

    bool ok = v1.is_ok() && v2.is_ok() &&
              ds_before.is_ok() && ds_before.value().chunk_count == 2 &&
              mem_before.is_ok() && mem_before.value().used_bytes == 4ULL * MIB &&
              !v_over.is_ok() && v_over.error() == oz::OzError::OutOfMemory &&
              ds_after.is_ok() &&
              ds_after.value().vmo_count == ds_before.value().vmo_count &&
              ds_after.value().in_use_frame_count == ds_before.value().in_use_frame_count &&
              ds_after.value().chunk_count == ds_before.value().chunk_count;

    if (v1.is_ok()) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_a.vm_ep.cptr(), v1.value().vmo_id).is_ok() && ok;
    }
    if (v2.is_ok()) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_a.vm_ep.cptr(), v2.value().vmo_id).is_ok() && ok;
    }
    report("T5: Multi-chunk dynamic growth (4 MiB) & quota-exceeded atomic rollback", ok);
}

void run_t6_isolation_and_kind_checks() noexcept {
    auto va = oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::Normal, PAGE_SIZE);
    bool ok = va.is_ok();
    if (ok) {
        auto d_foreign = oz::vmm::client::destroy_vmo(g_env.dom_b.vm_ep.cptr(), va.value().vmo_id);
        auto m_foreign = oz::vmm::client::map_vmo(
            g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T4_WIN,
            va.value().vmo_id, 0, PAGE_SIZE, oz::vmm::VmoRights::READ);
        auto g_foreign = oz::vmm::client::grant_vmo_view(
            g_env.dom_b.vm_ep.cptr(), va.value().vmo_id, g_env.dom_b.domain_id,
            0, PAGE_SIZE, oz::vmm::VmoRights::READ);
        auto dv_foreign = oz::vmm::client::destroy_vspace(g_env.dom_b.vm_ep.cptr(), g_env.vs_a.vspace_id);
        auto mv_foreign = oz::vmm::client::map_vmo(
            g_env.dom_a.vm_ep.cptr(), g_env.self_vs_b, VA_T4_WIN,
            va.value().vmo_id, 0, PAGE_SIZE, oz::vmm::VmoRights::READ);
        auto uv_foreign = oz::vmm::client::unmap_range(
            g_env.dom_b.vm_ep.cptr(), g_env.vs_a.vspace_id, VA_T4_WIN, PAGE_SIZE);

        auto dz = oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::DemandZero, PAGE_SIZE);
        auto dma = oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::DmaPinned, PAGE_SIZE);
        auto imm = oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::ImmutableInitRd, PAGE_SIZE);

        ok = !d_foreign.is_ok() && d_foreign.error() == oz::OzError::PermissionDenied &&
             !m_foreign.is_ok() && m_foreign.error() == oz::OzError::PermissionDenied &&
             !g_foreign.is_ok() && g_foreign.error() == oz::OzError::PermissionDenied &&
             !dv_foreign.is_ok() && dv_foreign.error() == oz::OzError::PermissionDenied &&
             !mv_foreign.is_ok() && mv_foreign.error() == oz::OzError::PermissionDenied &&
             !uv_foreign.is_ok() && uv_foreign.error() == oz::OzError::PermissionDenied &&
             !dz.is_ok() && dz.error() == oz::OzError::NotSupported &&
             !dma.is_ok() && dma.error() == oz::OzError::NotSupported &&
             !imm.is_ok() && imm.error() == oz::OzError::InvalidArgument;
        ok = oz::vmm::client::destroy_vmo(g_env.dom_a.vm_ep.cptr(), va.value().vmo_id).is_ok() && ok;
    }
    report("T6: Single-owner cross-domain isolation & unsupported VmoKind rejection", ok);
}

void run_t7_pt_hierarchy_split_and_prune() noexcept {
    constexpr std::uint64_t FOUR_PAGES = 4ULL * PAGE_SIZE;
    auto v4 = oz::vmm::client::create_vmo(g_env.dom_b.vm_ep.cptr(), oz::vmm::VmoKind::Normal, FOUR_PAGES);
    auto v1 = oz::vmm::client::create_vmo(g_env.dom_b.vm_ep.cptr(), oz::vmm::VmoKind::Normal, PAGE_SIZE);
    bool ok = v4.is_ok() && v1.is_ok();
    if (ok) {
        ok = oz::vmm::client::map_vmo(
                 g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T7_BOUNDARY,
                 v4.value().vmo_id, 0, FOUR_PAGES,
                 oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                 .is_ok() &&
             oz::vmm::client::map_vmo(
                 g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T7_ALT_PML4,
                 v1.value().vmo_id, 0, PAGE_SIZE,
                 oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                 .is_ok();
    }
    if (ok) {
        auto* p0 = reinterpret_cast<volatile std::uint64_t*>(VA_T7_BOUNDARY);
        auto* p3 = reinterpret_cast<volatile std::uint64_t*>(VA_T7_BOUNDARY + (3ULL * PAGE_SIZE));
        auto* pa = reinterpret_cast<volatile std::uint64_t*>(VA_T7_ALT_PML4);
        *p0 = 0x1111222233334444ULL;
        *p3 = 0x5555666677778888ULL;
        *pa = 0x9999AAAABBBBCCCCULL;

        auto overlap = oz::vmm::client::map_vmo(
            g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T7_BOUNDARY + PAGE_SIZE,
            v1.value().vmo_id, 0, PAGE_SIZE, oz::vmm::VmoRights::READ);
        // Middle split: unmap pages 1 and 2, leaving pages 0 and 3 mapped.
        const bool split_ok = oz::vmm::client::unmap_range(
                                  g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b,
                                  VA_T7_BOUNDARY + PAGE_SIZE, 2ULL * PAGE_SIZE)
                                  .is_ok();
        const bool edges_intact =
            (*p0 == 0x1111222233334444ULL) &&
            (*p3 == 0x5555666677778888ULL) &&
            (*pa == 0x9999AAAABBBBCCCCULL);
        auto info4 = oz::vmm::client::query_vmo_info(g_env.dom_b.vm_ep.cptr(), v4.value().vmo_id);
        const bool unmap_all =
            oz::vmm::client::unmap_range(
                g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T7_BOUNDARY, FOUR_PAGES)
                .is_ok() &&
            oz::vmm::client::unmap_range(
                g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T7_ALT_PML4, PAGE_SIZE)
                .is_ok();
        auto ds_end = oz::vmm::client::query_domain_stats(g_env.dom_b.vm_ep.cptr());

        ok = !overlap.is_ok() && overlap.error() == oz::OzError::AlreadyExists &&
             split_ok && edges_intact &&
             info4.is_ok() && info4.value().mapping_count == 2 &&
             unmap_all && ds_end.is_ok() && ds_end.value().pt_count == 0;
    }
    if (v4.is_ok()) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_b.vm_ep.cptr(), v4.value().vmo_id).is_ok() && ok;
    }
    if (v1.is_ok()) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_b.vm_ep.cptr(), v1.value().vmo_id).is_ok() && ok;
    }
    report("T7: Index-only PT L1-boundary + alt-PML4, overlap reject, VMA split & PT prune", ok);
}

void run_t8_initrd_immutable_vmo() noexcept {
    auto reg = oz::vmm::client::register_initrd_vmo(
        g_env.vmm_admin.cptr(),
        oz::boot_env::initrd_cap(),
        g_env.boot_info->initrd_offset,
        g_env.boot_info->initrd_size);
    bool ok = reg.is_ok() && reg.value().vmo_id != oz::vmm::INVALID_VMO_ID &&
              reg.value().frame_size_bytes >= 2ULL * PAGE_SIZE;
    if (reg.is_ok()) {
        g_env.initrd_vmo_id = reg.value().vmo_id;
        g_env.initrd_frame_size = reg.value().frame_size_bytes;
    }
    if (ok) {
        auto dup = oz::vmm::client::register_initrd_vmo(
            g_env.vmm_admin.cptr(), oz::boot_env::initrd_cap(), 0, 0);
        auto destroy_denied = oz::vmm::client::destroy_vmo(g_env.dom_a.vm_ep.cptr(), g_env.initrd_vmo_id);
        auto rw_view_denied = oz::vmm::client::grant_vmo_view(
            g_env.vmm_admin.cptr(), g_env.initrd_vmo_id, g_env.dom_a.domain_id,
            0, 2ULL * PAGE_SIZE, oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE);
        auto view_res = oz::vmm::client::grant_vmo_view(
            g_env.vmm_admin.cptr(), g_env.initrd_vmo_id, g_env.dom_a.domain_id,
            PAGE_SIZE, PAGE_SIZE, oz::vmm::VmoRights::READ);
        bool data_ok = false;
        if (view_res.is_ok()) {
            const std::uint64_t vid = view_res.value();
            auto rw_map_denied = oz::vmm::client::map_vmo(
                g_env.dom_a.vm_ep.cptr(), g_env.self_vs_a, VA_T8_INITRD,
                vid, 0, PAGE_SIZE, oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE);
            auto map_res = oz::vmm::client::map_vmo(
                                    g_env.dom_a.vm_ep.cptr(), g_env.self_vs_a, VA_T8_INITRD,
                                    vid, 0, PAGE_SIZE, oz::vmm::VmoRights::READ);
            bool match = map_res.is_ok();
            if (match) {
                const auto* mapped_ptr = reinterpret_cast<const std::uint8_t*>(VA_T8_INITRD);
                const auto* orig_ptr = reinterpret_cast<const std::uint8_t*>(INITRD_VADDR + PAGE_SIZE);
                match = (std::memcmp(mapped_ptr, orig_ptr, static_cast<std::size_t>(PAGE_SIZE)) == 0);
            }
            const bool revoked = oz::vmm::client::revoke_vmo_view(g_env.vmm_admin.cptr(), vid).is_ok();
            data_ok = !rw_map_denied.is_ok() && rw_map_denied.error() == oz::OzError::PermissionDenied &&
                      match && revoked;
        }
        ok = !dup.is_ok() && dup.error() == oz::OzError::AlreadyExists &&
             !destroy_denied.is_ok() && destroy_denied.error() == oz::OzError::PermissionDenied &&
             !rw_view_denied.is_ok() && rw_view_denied.error() == oz::OzError::PermissionDenied &&
             data_ok;
    }
    report("T8: RegisterInitRdVmo immutable checks & RO sub-frame view match", ok);
}

void run_t9_cross_domain_zero_copy_view() noexcept {
    constexpr std::uint64_t FOUR_PAGES = 4ULL * PAGE_SIZE;
    constexpr std::uint64_t TWO_PAGES = 2ULL * PAGE_SIZE;
    auto va = oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::Normal, FOUR_PAGES);
    bool ok = va.is_ok();
    std::uint64_t vid = oz::vmm::INVALID_VIEW_ID;
    if (ok) {
        ok = oz::vmm::client::map_vmo(
                 g_env.dom_a.vm_ep.cptr(), g_env.self_vs_a, VA_T9_DOM_A,
                 va.value().vmo_id, 0, FOUR_PAGES,
                 oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                 .is_ok();
    }
    if (ok) {
        auto vres = oz::vmm::client::grant_vmo_view(
            g_env.dom_a.vm_ep.cptr(), va.value().vmo_id, g_env.dom_b.domain_id,
            PAGE_SIZE, TWO_PAGES, oz::vmm::VmoRights::READ);
        ok = vres.is_ok();
        if (ok) {
            vid = vres.value();
        }
    }
    if (ok) {
        auto rw_denied = oz::vmm::client::map_vmo(
            g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T9_DOM_B,
            vid, 0, TWO_PAGES, oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE);
        auto oob_denied = oz::vmm::client::map_vmo(
            g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T9_DOM_B,
            vid, PAGE_SIZE, TWO_PAGES, oz::vmm::VmoRights::READ);
        auto rev_denied = oz::vmm::client::revoke_vmo_view(g_env.dom_b.vm_ep.cptr(), vid);
        const bool mapped_b = oz::vmm::client::map_vmo(
                                  g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T9_DOM_B,
                                  vid, 0, TWO_PAGES, oz::vmm::VmoRights::READ)
                                  .is_ok();
        bool visible = false;
        if (mapped_b) {
            auto* a_p1 = reinterpret_cast<volatile std::uint64_t*>(VA_T9_DOM_A + PAGE_SIZE);
            auto* a_p2 = reinterpret_cast<volatile std::uint64_t*>(VA_T9_DOM_A + TWO_PAGES);
            const auto* b_p0 = reinterpret_cast<const volatile std::uint64_t*>(VA_T9_DOM_B);
            const auto* b_p1 = reinterpret_cast<const volatile std::uint64_t*>(VA_T9_DOM_B + PAGE_SIZE);
            *a_p1 = 0xCAFEBABE11223344ULL;
            *a_p2 = 0x0123456789ABCDEFULL;
            visible = (*b_p0 == 0xCAFEBABE11223344ULL) && (*b_p1 == 0x0123456789ABCDEFULL);
        }
        const bool rev_ok = oz::vmm::client::revoke_vmo_view(g_env.dom_a.vm_ep.cptr(), vid).is_ok();
        auto remap_gone = oz::vmm::client::map_vmo(
            g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T9_DOM_B,
            vid, 0, TWO_PAGES, oz::vmm::VmoRights::READ);
        const bool owner_alive =
            (*reinterpret_cast<const volatile std::uint64_t*>(VA_T9_DOM_A + PAGE_SIZE) ==
             0xCAFEBABE11223344ULL);

        ok = !rw_denied.is_ok() && rw_denied.error() == oz::OzError::PermissionDenied &&
             !oob_denied.is_ok() && oob_denied.error() == oz::OzError::InvalidArgument &&
             !rev_denied.is_ok() && rev_denied.error() == oz::OzError::PermissionDenied &&
             visible && rev_ok &&
             !remap_gone.is_ok() && remap_gone.error() == oz::OzError::NotFound &&
             owner_alive;
    }
    if (va.is_ok()) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_a.vm_ep.cptr(), va.value().vmo_id).is_ok() && ok;
    }
    report("T9: Cross-domain zero-copy GrantVmoView & RevokeVmoView isolation", ok);
}

void run_t10_hardware_execution_and_pf_enforcement() noexcept {
    constexpr std::uint64_t MAGIC_IN = 0x135724680000A55AULL;
    auto a_src = oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::Normal, PAGE_SIZE);
    auto b_code = oz::vmm::client::create_vmo(g_env.dom_b.vm_ep.cptr(), oz::vmm::VmoKind::Normal, PAGE_SIZE);
    auto b_stack = oz::vmm::client::create_vmo(g_env.dom_b.vm_ep.cptr(), oz::vmm::VmoKind::Normal, PAGE_SIZE);
    auto b_out = oz::vmm::client::create_vmo(g_env.dom_b.vm_ep.cptr(), oz::vmm::VmoKind::Normal, PAGE_SIZE);
    auto b_vs = oz::vmm::client::create_vspace(g_env.dom_b.vm_ep.cptr());

    bool ok = a_src.is_ok() && b_code.is_ok() && b_stack.is_ok() && b_out.is_ok() && b_vs.is_ok();
    std::uint64_t vid = oz::vmm::INVALID_VIEW_ID;
    if (ok) {
        auto vres = oz::vmm::client::grant_vmo_view(
            g_env.dom_a.vm_ep.cptr(), a_src.value().vmo_id, g_env.dom_b.domain_id,
            0, PAGE_SIZE, oz::vmm::VmoRights::READ);
        ok = vres.is_ok();
        if (ok) {
            vid = vres.value();
        }
    }

    const auto code_size = static_cast<std::size_t>(vmm_probe_code_end - vmm_probe_code_start);
    const auto read_off = static_cast<std::uint64_t>(vmm_probe_read_start - vmm_probe_code_start);

    if (ok) {
        // Stage input data, probe code, and stack arguments via adopted self VSpaces.
        ok = oz::vmm::client::map_vmo(
                 g_env.dom_a.vm_ep.cptr(), g_env.self_vs_a, VA_T10_STAGE_A,
                 a_src.value().vmo_id, 0, PAGE_SIZE,
                 oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                 .is_ok() &&
             oz::vmm::client::map_vmo(
                 g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T10_STAGE_B,
                 b_code.value().vmo_id, 0, PAGE_SIZE,
                 oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                 .is_ok();
        if (ok) {
            *reinterpret_cast<volatile std::uint64_t*>(VA_T10_STAGE_A) = MAGIC_IN;
            std::memcpy(reinterpret_cast<void*>(VA_T10_STAGE_B), vmm_probe_code_start, code_size);
            ok = oz::vmm::client::unmap_range(
                     g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T10_STAGE_B, PAGE_SIZE)
                     .is_ok() &&
                 oz::vmm::client::map_vmo(
                     g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T10_STAGE_B,
                     b_stack.value().vmo_id, 0, PAGE_SIZE,
                     oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                     .is_ok();
        }
        if (ok) {
            auto* sp_args = reinterpret_cast<volatile std::uint64_t*>(VA_T10_STAGE_B + PAGE_SIZE - 16);
            sp_args[0] = VA_W_SHARED_RO;
            sp_args[1] = VA_W_OUT_RW;
            ok = oz::vmm::client::unmap_range(
                     g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T10_STAGE_B, PAGE_SIZE)
                     .is_ok() &&
                 oz::vmm::client::map_vmo(
                     g_env.dom_b.vm_ep.cptr(), g_env.self_vs_b, VA_T10_STAGE_B,
                     b_out.value().vmo_id, 0, PAGE_SIZE,
                     oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                     .is_ok();
        }
    }

    if (ok) {
        const std::uint64_t vs_id = b_vs.value().vspace_id;
        auto r_code = oz::vmm::client::map_vmo(
                 g_env.dom_b.vm_ep.cptr(), vs_id, VA_W_CODE,
                 b_code.value().vmo_id, 0, PAGE_SIZE,
                 oz::vmm::VmoRights::READ | oz::vmm::VmoRights::EXECUTE);
            auto r_stk = oz::vmm::client::map_vmo(
                 g_env.dom_b.vm_ep.cptr(), vs_id, VA_W_STACK,
                 b_stack.value().vmo_id, 0, PAGE_SIZE,
                 oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE);
            auto r_sh = oz::vmm::client::map_vmo(
                 g_env.dom_b.vm_ep.cptr(), vs_id, VA_W_SHARED_RO,
                 vid, 0, PAGE_SIZE, oz::vmm::VmoRights::READ);
            auto r_out = oz::vmm::client::map_vmo(
                 g_env.dom_b.vm_ep.cptr(), vs_id, VA_W_OUT_RW,
                 b_out.value().vmo_id, 0, PAGE_SIZE,
                 oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE);
            ok = r_code.is_ok() && r_stk.is_ok() && r_sh.is_ok() && r_out.is_ok();
    }

    if (ok) {
        oz::rt::OwnedCPtr wtcb{}, wsched{}, wcn{}, fault_recv{}, fault_send{};
        ok = retype_obj(oz::boot_env::ram_cap(), oz::CapType::TCB, 0, wtcb) &&
             retype_obj(oz::boot_env::ram_cap(), oz::CapType::SchedNode, 0, wsched) &&
             retype_obj(oz::boot_env::ram_cap(), oz::CapType::CNode, 4, wcn) &&
             retype_obj(oz::boot_env::ram_cap(), oz::CapType::RecvNotification, 0, fault_recv);
        if (ok) {
            auto fs_slot = oz::rt::RootCSpace::alloc();
            ok = fs_slot.is_ok() &&
                 oz::kproto::notif::create_send_notification(
                     fault_recv.cptr(),
                     fs_slot.value().cptr(),
                     oz::CapRights::for_send_notification(oz::SlotRights::DUPLICATE, oz::CommRights::GRANT),
                     1ULL,
                     0ULL)
                     .is_ok();
            if (ok) {
                fault_send = std::move(fs_slot.value());
            }
        }
        if (ok) {
            ok = oz::kproto::tcb::set_cspace(wtcb.cptr(), wcn.cptr()).is_ok() &&
                 oz::kproto::tcb::set_vspace(wtcb.cptr(), b_vs.value().bind_only_cap.cptr()).is_ok() &&
                 oz::kproto::tcb::set_fault_notif(wtcb.cptr(), fault_send.cptr(), 1ULL, 0ULL).is_ok() &&
                 oz::kproto::tcb::set_context(wtcb.cptr(), VA_W_CODE, VA_W_STACK + PAGE_SIZE - 16).is_ok() &&
                 oz::kproto::tcb::bind_sched_node(wtcb.cptr(), wsched.cptr()).is_ok();
        }
        if (ok) {
            (void)oz::kproto::sched::switch_to(oz::boot_env::root_sched_node_cap(), wsched.cptr(), 50000);
            auto f1 = oz::kproto::tcb::get_fault_info(wtcb.cptr());
            auto n1 = oz::kproto::notif::poll(fault_recv.cptr());
            const std::uint64_t out_val =
                *reinterpret_cast<const volatile std::uint64_t*>(VA_T10_STAGE_B);
            const bool phase1_ok =
                n1.is_ok() && (n1.value().lo & 1ULL) != 0 &&
                out_val == (MAGIC_IN ^ 0x55AAULL) &&
                f1.is_ok() && f1.value().vector == 14 &&
                (f1.value().error_code & 0x3ULL) == 0x3ULL &&
                f1.value().fault_addr == VA_W_SHARED_RO;

            // Phase 2: revoke view and verify read faults with Not-Present (error_code & 1 == 0).
            const bool rev_ok = oz::vmm::client::revoke_vmo_view(g_env.dom_a.vm_ep.cptr(), vid).is_ok();
            bool phase2_ok = false;
            if (rev_ok &&
                oz::kproto::tcb::set_context(
                    wtcb.cptr(), VA_W_CODE + read_off, VA_W_STACK + PAGE_SIZE - 16)
                    .is_ok() &&
                oz::kproto::tcb::resume_fault(wtcb.cptr()).is_ok()) {
                (void)oz::kproto::sched::switch_to(oz::boot_env::root_sched_node_cap(), wsched.cptr(), 50000);
                auto f2 = oz::kproto::tcb::get_fault_info(wtcb.cptr());
                auto n2 = oz::kproto::notif::poll(fault_recv.cptr());
                phase2_ok = n2.is_ok() && (n2.value().lo & 1ULL) != 0 &&
                            f2.is_ok() && f2.value().vector == 14 &&
                            (f2.value().error_code & 0x1ULL) == 0ULL &&
                            f2.value().fault_addr == VA_W_SHARED_RO;
            }
            (void)oz::kproto::tcb::unbind_sched_node(wtcb.cptr());
            ok = phase1_ok && rev_ok && phase2_ok;
        }
    }

    if (b_vs.is_ok()) {
        ok = oz::vmm::client::destroy_vspace(g_env.dom_b.vm_ep.cptr(), b_vs.value().vspace_id).is_ok() && ok;
    }
    if (b_out.is_ok()) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_b.vm_ep.cptr(), b_out.value().vmo_id).is_ok() && ok;
    }
    if (b_stack.is_ok()) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_b.vm_ep.cptr(), b_stack.value().vmo_id).is_ok() && ok;
    }
    if (b_code.is_ok()) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_b.vm_ep.cptr(), b_code.value().vmo_id).is_ok() && ok;
    }
    if (a_src.is_ok()) {
        ok = oz::vmm::client::destroy_vmo(g_env.dom_a.vm_ep.cptr(), a_src.value().vmo_id).is_ok() && ok;
    }
    report("T10: BIND_VSPACE worker execution, RO #PF write fault & revoke not-present #PF", ok);
}

void run_t11_cascade_destroy_vmo_and_vspace() noexcept {
    auto va = oz::vmm::client::create_vmo(g_env.dom_a.vm_ep.cptr(), oz::vmm::VmoKind::Normal, 2ULL * PAGE_SIZE);
    auto vb_vs = oz::vmm::client::create_vspace(g_env.dom_b.vm_ep.cptr());
    bool ok = va.is_ok() && vb_vs.is_ok();
    std::uint64_t vid = oz::vmm::INVALID_VIEW_ID;
    if (ok) {
        auto vres = oz::vmm::client::grant_vmo_view(
            g_env.dom_a.vm_ep.cptr(), va.value().vmo_id, g_env.dom_b.domain_id,
            0, 2ULL * PAGE_SIZE, oz::vmm::VmoRights::READ);
        ok = vres.is_ok();
        if (ok) {
            vid = vres.value();
            ok = oz::vmm::client::map_vmo(
                     g_env.dom_a.vm_ep.cptr(), g_env.self_vs_a, VA_T9_DOM_A,
                     va.value().vmo_id, 0, 2ULL * PAGE_SIZE,
                     oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE)
                     .is_ok() &&
                 oz::vmm::client::map_vmo(
                     g_env.dom_b.vm_ep.cptr(), vb_vs.value().vspace_id, VA_W_SHARED_RO,
                     vid, 0, 2ULL * PAGE_SIZE, oz::vmm::VmoRights::READ)
                     .is_ok();
        }
    }
    if (ok) {
        const bool destroyed_vmo =
            oz::vmm::client::destroy_vmo(g_env.dom_a.vm_ep.cptr(), va.value().vmo_id).is_ok();
        auto view_gone = oz::vmm::client::query_vmo_info(g_env.dom_b.vm_ep.cptr(), vid);
        const bool destroyed_vs_b =
            oz::vmm::client::destroy_vspace(g_env.dom_b.vm_ep.cptr(), vb_vs.value().vspace_id).is_ok();
        const bool destroyed_vs_a =
            oz::vmm::client::destroy_vspace(g_env.dom_a.vm_ep.cptr(), g_env.vs_a.vspace_id).is_ok();
        g_env.vs_a.bind_only_cap.reset();
        auto st = oz::vmm::client::query_stats(g_env.vmm_admin.cptr());
        ok = destroyed_vmo &&
             !view_gone.is_ok() && view_gone.error() == oz::OzError::NotFound &&
             destroyed_vs_b && destroyed_vs_a &&
             st.is_ok() && st.value().active_vma_count == 0 &&
             st.value().active_view_count == 0 &&
             st.value().active_pt_count == 0 &&
             st.value().active_vmo_count == 1; // Only ImmutableInitRd remains.
    }
    report("T11: DestroyVmo cascade-unmaps shared views & DestroyVSpace frees PTs", ok);
}

void run_t12_reply_error_rollback() noexcept {
    auto st_before = oz::vmm::client::query_stats(g_env.vmm_admin.cptr());
    const oz::CapRights no_grant =
        oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE);
    oz::rt::OwnedCPtr ng_admin{}, ng_dom{};
    const bool caps_ok =
        copy_cap(g_env.vmm_admin.cptr(), no_grant, ng_admin) &&
        copy_cap(g_env.dom_b.vm_ep.cptr(), no_grant, ng_dom);
    auto ng_cd = caps_ok
                     ? oz::vmm::client::create_domain(ng_admin.cptr(), g_env.mem_b.alloc_ep.cptr())
                     : oz::Result<oz::vmm::client::CreatedDomain>(oz::OzError::InvalidCptr);
    auto ng_vs = caps_ok
                     ? oz::vmm::client::create_vspace(ng_dom.cptr())
                     : oz::Result<oz::vmm::client::CreatedVSpace>(oz::OzError::InvalidCptr);
    auto st_after = oz::vmm::client::query_stats(g_env.vmm_admin.cptr());

    const bool ok = caps_ok && st_before.is_ok() && st_after.is_ok() &&
                    !ng_cd.is_ok() && ng_cd.error() == oz::OzError::PermissionDenied &&
                    !ng_vs.is_ok() && ng_vs.error() == oz::OzError::PermissionDenied &&
                    st_after.value().active_domain_count == st_before.value().active_domain_count &&
                    st_after.value().active_vspace_count == st_before.value().active_vspace_count &&
                    st_after.value().active_pt_count == st_before.value().active_pt_count;
    report("T12: Phase-1 reply error rollback leaks no domain, VSpace, or PT", ok);
}

} // namespace

extern "C" int oz_boot_main(const oz::BootInfo* boot_info) {
    log_str("\n\r========================================================\n\r");
    log_str(" [OZ_OS] Tier-2 VMM Core Test Runner (vmmtest, pure Tier-0)\n\r");
    log_str("========================================================\n\r");

    g_env.boot_info = boot_info;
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
    const oz::loader::TarFile vmm_elf = oz::loader::tar_find_file(initrd_ptr, initrd_size, "vmm");
    if (!mem_elf.data || !vmm_elf.data) {
        report("Find memman and vmm binaries in initrd", false);
        exit_qemu();
    }

    oz::proc_env::Manifest vmm_mf{};
    const bool mf_ok = oz::loader::parse_manifest(vmm_elf.data, vmm_elf.size, vmm_mf) &&
                       vmm_mf.root_cnode_size_bits == 12 &&
                       vmm_mf.heap_policy == oz::proc_env::HeapPolicy::None &&
                       vmm_mf.initial_heap_size == 0 &&
                       vmm_mf.provides_name("svc/vmm") &&
                       vmm_mf.requires_name(oz::vmm::init_caps::CTRL_EP);

    // Bootstrap memman (16 MiB pool across 2 root RamObjects).
    oz::rt::OwnedCPtr mem_spawn_ram{}, vmm_spawn_ram{}, root0{}, root1{};
    oz::rt::OwnedCPtr mem_ctrl_recv{}, vmm_ctrl_recv{}, temp_sched{};
    const bool setup_ok =
        slice_ram(BOOTSTRAP_RAM_PAGES, mem_spawn_ram) &&
        slice_ram(BOOTSTRAP_RAM_PAGES, vmm_spawn_ram) &&
        slice_ram(ROOT0_PAGES, root0) &&
        slice_ram(ROOT1_PAGES, root1) &&
        retype_obj(oz::boot_env::ram_cap(), oz::CapType::RecvEndpoint, 0, mem_ctrl_recv) &&
        retype_obj(oz::boot_env::ram_cap(), oz::CapType::RecvEndpoint, 0, vmm_ctrl_recv) &&
        retype_obj(oz::boot_env::ram_cap(), oz::CapType::SchedNode, 0, temp_sched);
    if (!setup_ok) {
        report("Bootstrap RAM/Endpoint setup", false);
        exit_qemu();
    }

    auto mem_admin_slot = oz::rt::RootCSpace::alloc();
    auto vmm_admin_slot = oz::rt::RootCSpace::alloc();
    if (!mem_admin_slot.is_ok() || !vmm_admin_slot.is_ok() ||
        !oz::kproto::ipc::create_send_endpoint(
             mem_ctrl_recv.cptr(),
             mem_admin_slot.value().cptr(),
             oz::CapRights::for_endpoint(
                 oz::SlotRights::DUPLICATE | oz::SlotRights::REVOKE,
                 oz::CommRights::GRANT | oz::CommRights::GRANT_REPLY),
             oz::memman::badge::ADMIN_UNBADGED)
             .is_ok() ||
        !oz::kproto::ipc::create_send_endpoint(
             vmm_ctrl_recv.cptr(),
             vmm_admin_slot.value().cptr(),
             oz::CapRights::for_endpoint(
                 oz::SlotRights::DUPLICATE | oz::SlotRights::REVOKE,
                 oz::CommRights::GRANT | oz::CommRights::GRANT_REPLY),
             oz::vmm::badge::ADMIN_UNBADGED)
             .is_ok()) {
        report("Create unbadged admin SendEndpoints", false);
        exit_qemu();
    }
    g_env.mem_admin = std::move(mem_admin_slot.value());
    g_env.vmm_admin = std::move(vmm_admin_slot.value());

    const oz::loader::InitialCap mem_init_caps[] = {
        {oz::memman::init_caps::CTRL_EP, mem_ctrl_recv.cptr(), oz::memman::CTRL_EP_REQUIRED_RIGHTS, 0},
        {"memman/ram/0", root0.cptr(), oz::memman::ROOT_RAM_REQUIRED_RIGHTS, 0},
        {"memman/ram/1", root1.cptr(), oz::memman::ROOT_RAM_REQUIRED_RIGHTS, 0},
    };
    oz::loader::SpawnConfig mem_cfg{};
    mem_cfg.ram = mem_spawn_ram.cptr();
    mem_cfg.self_vspace = oz::boot_env::self_vspace();
    mem_cfg.staging_vaddr = STAGING_MEMMAN_VADDR;
    mem_cfg.caps = mem_init_caps;
    mem_cfg.cap_count = sizeof(mem_init_caps) / sizeof(mem_init_caps[0]);
    mem_cfg.grant_self_cnode = true;
    mem_cfg.grant_self_tcb = false;
    mem_cfg.grant_self_vspace = false;

    auto mem_proc = oz::loader::spawn_process(mem_cfg, mem_elf.data, mem_elf.size);
    const bool mem_parked = mem_proc.is_ok() && park_passive_server(mem_proc.value(), temp_sched.cptr());

    auto vmm_host_dom = mem_parked
                            ? oz::memman::client::create_domain(g_env.mem_admin.cptr(), 2ULL * MIB)
                            : oz::Result<oz::memman::client::CreatedDomain>(oz::OzError::SystemError);
    if (vmm_host_dom.is_ok()) {
        g_env.mem_vmm_host = std::move(vmm_host_dom.value());
    }

    const oz::loader::InitialCap vmm_init_caps[] = {
        {oz::vmm::init_caps::CTRL_EP, vmm_ctrl_recv.cptr(), oz::vmm::CTRL_EP_REQUIRED_RIGHTS, 0},
        {oz::vmm::init_caps::SELF_ALLOC_EP, g_env.mem_vmm_host.alloc_ep.cptr(),
         oz::vmm::MEMMAN_ALLOC_EP_REQUIRED_RIGHTS, 0},
    };
    oz::loader::SpawnConfig vmm_cfg{};
    vmm_cfg.ram = vmm_spawn_ram.cptr();
    vmm_cfg.self_vspace = oz::boot_env::self_vspace();
    vmm_cfg.staging_vaddr = STAGING_VMM_VADDR;
    vmm_cfg.caps = vmm_init_caps;
    vmm_cfg.cap_count = sizeof(vmm_init_caps) / sizeof(vmm_init_caps[0]);
    vmm_cfg.grant_self_cnode = true;
    vmm_cfg.grant_self_tcb = false;
    vmm_cfg.grant_self_vspace = true;

    auto vmm_proc = vmm_host_dom.is_ok()
                        ? oz::loader::spawn_process(vmm_cfg, vmm_elf.data, vmm_elf.size)
                        : oz::Result<oz::loader::SpawnedProcess>(oz::OzError::SystemError);
    const bool vmm_parked = vmm_proc.is_ok() && park_passive_server(vmm_proc.value(), temp_sched.cptr());

    auto st0 = vmm_parked ? oz::vmm::client::query_stats(g_env.vmm_admin.cptr())
                          : oz::Result<oz::vmm::QueryStatsResp>(oz::OzError::SystemError);
    const bool t1_ok = mf_ok && mem_parked && vmm_host_dom.is_ok() && vmm_parked &&
                       st0.is_ok() && st0.value().active_domain_count == 0 &&
                       st0.value().active_vmo_count == 0 &&
                       st0.value().active_vspace_count == 0 &&
                       st0.value().initrd_registered == 0;
    report("T1: vmm Manifest v2, passive memman+vmm startup & initial QueryStats", t1_ok);
    if (!t1_ok) {
        exit_qemu();
    }

    run_t2_domains_and_privileges();
    run_t3_bind_vspace_cap_and_billing();
    run_t4_frame_pool_reuse_and_zeroing();
    run_t5_multichunk_and_quota_rollback();
    run_t6_isolation_and_kind_checks();
    run_t7_pt_hierarchy_split_and_prune();
    run_t8_initrd_immutable_vmo();
    run_t9_cross_domain_zero_copy_view();
    run_t10_hardware_execution_and_pf_enforcement();
    run_t11_cascade_destroy_vmo_and_vspace();
    run_t12_reply_error_rollback();

    exit_qemu();
}
