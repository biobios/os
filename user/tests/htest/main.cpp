#include <oz/BootInfo.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/Result.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/boot_env/boot_env.hpp>
#include <oz/hwman/protocol.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/cpu.hpp>
#include <oz/kproto/device.hpp>
#include <oz/kproto/ioport.hpp>
#include <oz/kproto/ipc.hpp>
#include <oz/kproto/irq.hpp>
#include <oz/kproto/notif.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/sched.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/loader/loader.hpp>
#include <oz/rt/rt.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace {

constexpr std::uint64_t INITRD_VADDR = 0x500000000000ULL;
constexpr std::uint64_t STAGING_VADDR = 0x550000000000ULL;
constexpr std::uint64_t BOOTSTRAP_RAM_PAGES = 1024ULL; // 4 MiB for spawning hwman
constexpr std::uint64_t IO_RAM_PAGES = 64ULL;          // 256 KiB for IOPageTable / Notifications
constexpr std::uint32_t INVALID_GID = 0xFFFFFFFFU;
constexpr std::uint32_t AHCI_CLASS_CODE = 0x010601U;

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

void log_hex(std::uint64_t val, int nibbles) noexcept {
    const char* digits = "0123456789ABCDEF";
    char out[20]{};
    if (nibbles > 16) {
        nibbles = 16;
    }
    for (int i = nibbles - 1; i >= 0; --i) {
        out[i] = digits[val & 0xFULL];
        val >>= 4;
    }
    out[nibbles] = '\0';
    log_str(out);
}

void report(const char* name, bool ok) noexcept {
    log_str(ok ? "[HTEST][PASS] " : "[HTEST][FAIL] ");
    log_str(name);
    log_str("\n\r");
    if (ok) {
        ++g_passes;
    } else {
        ++g_failures;
    }
}

[[noreturn]] void exit_qemu() noexcept {
    log_str("\n\r[HTEST] Summary: passes=");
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

[[nodiscard]] bool is_cap_revoked(oz::sys::CPtr cptr) noexcept {
    return !oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, cptr).is_ok();
}

[[nodiscard]] bool wait_notif_bit(oz::sys::CPtr notif_recv, std::uint64_t bit) noexcept {
    for (int i = 0; i < 200000; ++i) {
        auto p = oz::kproto::notif::poll(notif_recv);
        if (p.is_ok() && (p.value().lo & bit) != 0) {
            return true;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

[[nodiscard]] bool poll_finish_reset(oz::sys::CPtr ep,
                                     std::uint32_t group_id,
                                     std::uint32_t& out_busy_polls) noexcept {
    out_busy_polls = 0;
    for (std::uint32_t i = 0; i < 500000; ++i) {
        auto res = oz::hwman::client::finish_reset(ep, group_id);
        if (!res.is_ok()) {
            return false;
        }
        const auto& r = res.value();
        if (r.status == static_cast<std::int32_t>(oz::OzError::Success)) {
            return true;
        }
        if (r.status != static_cast<std::int32_t>(oz::OzError::WouldBlock) ||
            r.kernel_err != oz::SYS_ERR_BUSY) {
            return false;
        }
        ++out_busy_polls;
        for (int p = 0; p < 500; ++p) {
            __asm__ volatile("pause" ::: "memory");
        }
    }
    return false;
}

struct TestEnv {
    const oz::BootInfo* boot_info{nullptr};
    oz::rt::OwnedCPtr io_ram{};
    oz::rt::OwnedCPtr admin_ep{};
    oz::rt::OwnedCPtr ro_ep{};
    oz::rt::OwnedCPtr devman_ep{};
    oz::rt::OwnedCPtr osman_ep{};
    oz::rt::OwnedCPtr bad_ep{};
    oz::hwman::client::AcquiredGroup non_flr_grp{};
    oz::hwman::client::AcquiredDevice non_flr_dev{};
    oz::hwman::client::AcquiredDevice non_flr_dev1{};
    std::uint32_t flr_gid{INVALID_GID};
    std::uint32_t flr_vid{0};
    std::uint32_t flr_has_msi_or_msix{0};
    std::uint32_t non_flr_gid{INVALID_GID};
    std::uint32_t multi_dev_gid{INVALID_GID};
    std::uint32_t online_cpus{0};
    std::uint32_t fb_present{0};
    bool iommu_enabled{false};
    [[maybe_unused]] std::uint8_t pad[3]{};
};

TestEnv g_env{};

void run_t1_enumeration() noexcept {
    auto sum_res = oz::hwman::client::query_summary(g_env.admin_ep.cptr());
    if (!sum_res.is_ok()) {
        report("T1: QuerySummary & group/device enumeration", false);
        return;
    }
    const auto& sum = sum_res.value();
    g_env.fb_present = sum.fb_present;
    g_env.iommu_enabled = (sum.iommu_enabled != 0);

    log_str("[HTEST] Summary: groups=");
    log_dec(sum.group_count);
    log_str(" devices=");
    log_dec(sum.device_count);
    log_str(" cpus=");
    log_dec(sum.cpu_count);
    log_str(" iommu=");
    log_dec(sum.iommu_enabled);
    log_str(" fb=");
    log_dec(sum.fb_present);
    log_str("\n\r");

    bool enum_ok = true;
    std::uint32_t non_flr_fallback = INVALID_GID;
    for (std::uint32_t gid = 0; gid < sum.group_count; ++gid) {
        auto gres = oz::hwman::client::get_group_info(g_env.admin_ep.cptr(), gid);
        if (!gres.is_ok()) {
            enum_ok = false;
            break;
        }
        const auto& g = gres.value();
        if (g.state != static_cast<std::uint32_t>(oz::hwman::GroupState::Free)) {
            enum_ok = false;
        }
        if (g.device_count >= 2 && g_env.multi_dev_gid == INVALID_GID) {
            g_env.multi_dev_gid = gid;
        }
        if (g.all_flr_capable() && g.passthrough_eligible() && g_env.flr_gid == INVALID_GID) {
            g_env.flr_gid = gid;
        }
        for (std::uint32_t i = 0; i < g.device_count; ++i) {
            auto dres = oz::hwman::client::get_group_device_info(g_env.admin_ep.cptr(), gid, i);
            if (!dres.is_ok()) {
                enum_ok = false;
                break;
            }
            const auto& d = dres.value();
            log_str("[HTEST]   grp=");
            log_dec(gid);
            log_str(" idx=");
            log_dec(i);
            log_str(" sbdf=0x");
            log_hex(d.segment_bdf, 6);
            log_str(" vd=0x");
            log_hex(d.vendor_device_id, 8);
            log_str(" cls=0x");
            log_hex(d.class_code, 6);
            log_str(" flr=");
            log_dec(d.flr_capable() ? 1 : 0);
            log_str(" msi=");
            log_dec(d.has_msi() ? 1 : 0);
            log_str(" msix=");
            log_dec(d.has_msix() ? 1 : 0);
            log_str("\n\r");
            if (gid == g_env.flr_gid && i == 0) {
                g_env.flr_vid = d.vendor_device_id & 0xFFFFU;
                g_env.flr_has_msi_or_msix = (d.has_msi() || d.has_msix()) ? 1U : 0U;
            }
            if (!g.all_flr_capable()) {
                if (d.class_code == AHCI_CLASS_CODE && g_env.non_flr_gid == INVALID_GID) {
                    g_env.non_flr_gid = gid;
                }
                if (non_flr_fallback == INVALID_GID) {
                    non_flr_fallback = gid;
                }
            }
        }
    }
    if (g_env.non_flr_gid == INVALID_GID) {
        g_env.non_flr_gid = non_flr_fallback;
    }

    const bool t1_ok = enum_ok && sum.group_count >= 2 && sum.cpu_count >= 2 &&
                       sum.iommu_enabled == 1 && g_env.flr_gid != INVALID_GID &&
                       g_env.non_flr_gid != INVALID_GID;
    report("T1: QuerySummary & enumeration (FLR + non-FLR groups, SMP CPUs)", t1_ok);
}

void run_t2_badge_privileges() noexcept {
    oz::hwman::AcquireFailureDetail det{};
    const auto ro_sum = oz::hwman::client::query_summary(g_env.ro_ep.cptr());
    const auto ro_gi = oz::hwman::client::get_group_info(g_env.ro_ep.cptr(), 0);
    const auto ro_di = oz::hwman::client::get_group_device_info(g_env.ro_ep.cptr(), 0, 0);
    const auto ro_acq = oz::hwman::client::acquire_group(
        g_env.ro_ep.cptr(), g_env.non_flr_gid, oz::hwman::LeasePurpose::HostDriver, &det);
    const auto ro_irq = oz::hwman::client::alloc_irq(g_env.ro_ep.cptr(), 0);
    const auto ro_io = oz::hwman::client::acquire_ioport_range(g_env.ro_ep.cptr(), 0x80, 1);
    const auto ro_fb = oz::hwman::client::acquire_framebuffer(g_env.ro_ep.cptr());
    const auto ro_rst = oz::hwman::client::begin_reset(g_env.ro_ep.cptr(), g_env.non_flr_gid);

    const auto dm_pt = oz::hwman::client::acquire_group(
        g_env.devman_ep.cptr(), g_env.flr_gid, oz::hwman::LeasePurpose::Passthrough, &det);
    const auto os_host = oz::hwman::client::acquire_group(
        g_env.osman_ep.cptr(), g_env.non_flr_gid, oz::hwman::LeasePurpose::HostDriver, &det);
    const auto os_io = oz::hwman::client::acquire_ioport_range(g_env.osman_ep.cptr(), 0x80, 1);
    const auto os_fb = oz::hwman::client::acquire_framebuffer(g_env.osman_ep.cptr());
    const auto bad_sum = oz::hwman::client::query_summary(g_env.bad_ep.cptr());

    const bool t2_ok =
        ro_sum.is_ok() && ro_gi.is_ok() && ro_di.is_ok() &&
        !ro_acq.is_ok() && ro_acq.error() == oz::OzError::PermissionDenied &&
        !ro_irq.is_ok() && ro_irq.error() == oz::OzError::PermissionDenied &&
        !ro_io.is_ok() && ro_io.error() == oz::OzError::PermissionDenied &&
        !ro_fb.is_ok() && ro_fb.error() == oz::OzError::PermissionDenied &&
        !ro_rst.is_ok() && ro_rst.error() == oz::OzError::PermissionDenied &&
        !dm_pt.is_ok() && dm_pt.error() == oz::OzError::PermissionDenied &&
        !os_host.is_ok() && os_host.error() == oz::OzError::PermissionDenied &&
        !os_io.is_ok() && os_io.error() == oz::OzError::PermissionDenied &&
        !os_fb.is_ok() && os_fb.error() == oz::OzError::PermissionDenied &&
        !bad_sum.is_ok() && bad_sum.error() == oz::OzError::PermissionDenied;
    report("T2: Badge privilege separation (READONLY/DEVMAN/OSMAN/invalid)", t2_ok);
}

void run_t3_exclusivity_and_attenuation() noexcept {
    oz::hwman::AcquireFailureDetail pt_det{};
    const auto pt_reject = oz::hwman::client::acquire_group(
        g_env.osman_ep.cptr(), g_env.non_flr_gid, oz::hwman::LeasePurpose::Passthrough, &pt_det);

    oz::hwman::AcquireFailureDetail acq_det{};
    auto grp_res = oz::hwman::client::acquire_group(
        g_env.devman_ep.cptr(), g_env.non_flr_gid, oz::hwman::LeasePurpose::HostDriver, &acq_det);
    if (!grp_res.is_ok()) {
        report("T3: Exclusivity, FLR gate, attenuated rights & IOAS concrete cap check", false);
        return;
    }
    g_env.non_flr_grp = std::move(grp_res.value());

    oz::hwman::AcquireFailureDetail dup_det{};
    const auto dup_acq = oz::hwman::client::acquire_group(
        g_env.admin_ep.cptr(), g_env.non_flr_gid, oz::hwman::LeasePurpose::HostDriver, &dup_det);
    const auto foreign_dev = oz::hwman::client::get_group_device(
        g_env.osman_ep.cptr(), g_env.non_flr_gid, 0);
    const auto admin_dev = oz::hwman::client::get_group_device(
        g_env.admin_ep.cptr(), g_env.non_flr_gid, 0);

    auto dev_res = oz::hwman::client::get_group_device(
        g_env.devman_ep.cptr(), g_env.non_flr_gid, 0);
    if (!dev_res.is_ok()) {
        report("T3: Exclusivity, FLR gate, attenuated rights & IOAS concrete cap check", false);
        return;
    }
    g_env.non_flr_dev = std::move(dev_res.value());

    bool second_dev_ok = true;
    if (g_env.non_flr_grp.device_count >= 2) {
        auto dev1_res = oz::hwman::client::get_group_device(
            g_env.devman_ep.cptr(), g_env.non_flr_gid, 1);
        second_dev_ok = dev1_res.is_ok();
        if (dev1_res.is_ok()) {
            g_env.non_flr_dev1 = std::move(dev1_res.value());
        }
    }

    auto grp_id = oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.non_flr_grp.group_cap.cptr());
    auto dev_id = oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, g_env.non_flr_dev.dev_cap.cptr());
    const oz::CapRights grp_rights =
        grp_id.is_ok() ? oz::CapRights::from_raw(grp_id.value().rights) : oz::CapRights::NONE;
    const oz::CapRights dev_rights =
        dev_id.is_ok() ? oz::CapRights::from_raw(dev_id.value().rights) : oz::CapRights::NONE;

    auto tmp_slot = oz::rt::RootCSpace::alloc();
    const bool rights_attenuated =
        grp_id.is_ok() && dev_id.is_ok() &&
        !grp_rights.has(oz::SlotRights::REVOKE) &&
        !grp_rights.has_object(oz::ObjectRights::IommuGroup::CREATE_DEVICE) &&
        !dev_rights.has(oz::SlotRights::REVOKE) &&
        !dev_rights.has_object(oz::ObjectRights::Device::RESET) &&
        tmp_slot.is_ok() &&
        oz::kproto::device::group_create_device(
            g_env.non_flr_grp.group_cap.cptr(),
            g_env.non_flr_dev.info.segment_bdf,
            tmp_slot.value().cptr())
                .error() == oz::OzError::PermissionDenied &&
        oz::kproto::device::reset(g_env.non_flr_dev.dev_cap.cptr(), 0).error() ==
            oz::OzError::PermissionDenied;

    // Concrete cap check at IOAS boundary: proxy SendEndpoint rejected, real root IOPT accepted.
    const auto proxy_bind = oz::kproto::device::group_bind_ioas(
        g_env.non_flr_grp.group_cap.cptr(), g_env.admin_ep.cptr());
    oz::rt::OwnedCPtr root_iopt{};
    const bool iopt_ok = retype_obj(g_env.io_ram.cptr(), oz::CapType::IOPageTable, 0, root_iopt);
    const bool real_bind_ok =
        iopt_ok &&
        oz::kproto::device::group_bind_ioas(
            g_env.non_flr_grp.group_cap.cptr(), root_iopt.cptr())
            .is_ok() &&
        oz::kproto::device::set_bus_master(g_env.non_flr_dev.dev_cap.cptr(), true).is_ok();
    root_iopt.reset();

    const bool t3_ok =
        !pt_reject.is_ok() && pt_reject.error() == oz::OzError::NotSupported &&
        pt_det == oz::hwman::AcquireFailureDetail::FlrRequiredForPassthrough &&
        !dup_acq.is_ok() && dup_acq.error() == oz::OzError::AlreadyExists &&
        dup_det == oz::hwman::AcquireFailureDetail::AlreadyLeased &&
        !foreign_dev.is_ok() && foreign_dev.error() == oz::OzError::PermissionDenied &&
        !admin_dev.is_ok() && admin_dev.error() == oz::OzError::PermissionDenied &&
        second_dev_ok && rights_attenuated &&
        !proxy_bind.is_ok() && proxy_bind.error() == oz::OzError::InvalidArgument &&
        real_bind_ok;
    report("T3: Exclusivity, FLR gate, attenuated rights & IOAS concrete cap check", t3_ok);
}

void run_t4_non_flr_recovery() noexcept {
    // Attempt to derive a BAR frame from the leased devices (BAR5 on AHCI in grp 4 idx 1, etc.).
    oz::rt::OwnedCPtr bar_cap{};
    bool has_bar = false;
    auto try_bar = [&](oz::sys::CPtr dev_cap, std::uint32_t bar_idx) noexcept {
        if (dev_cap.is_null()) {
            return false;
        }
        auto slot = oz::rt::RootCSpace::alloc();
        if (!slot.is_ok()) {
            return false;
        }
        oz::rt::OwnedCPtr cap = std::move(slot.value());
        if (oz::kproto::device::derive_bar_frame(dev_cap, bar_idx, cap.cptr()).is_ok()) {
            bar_cap = std::move(cap);
            return true;
        }
        return false;
    };
    const oz::sys::CPtr dev0_cap = g_env.non_flr_dev.dev_cap.cptr();
    const oz::sys::CPtr dev1_cap = g_env.non_flr_dev1.dev_cap.cptr();
    has_bar = try_bar(dev1_cap, 5) || try_bar(dev0_cap, 5);
    for (std::uint32_t b = 0; !has_bar && b < 6; ++b) {
        has_bar = try_bar(dev1_cap, b) || try_bar(dev0_cap, b);
    }

    auto irq_res = oz::hwman::client::alloc_irq(g_env.devman_ep.cptr(), 0, g_env.non_flr_gid);
    auto io_res = oz::hwman::client::acquire_ioport_range(
        g_env.devman_ep.cptr(), 0x2F0, 2, g_env.non_flr_gid, 0x1234U);
    if (!irq_res.is_ok() || !io_res.is_ok()) {
        report("T4: Non-FLR HostDriver 2-stage recovery & coupled revoke", false);
        return;
    }
    const oz::sys::CPtr grp_cptr = g_env.non_flr_grp.group_cap.cptr();
    const oz::sys::CPtr dev_cptr = dev0_cap;
    const oz::sys::CPtr dev1_cptr = dev1_cap;
    const bool has_dev1 = dev1_cptr.is_valid();
    const oz::sys::CPtr bar_cptr = bar_cap.cptr();
    const oz::sys::CPtr irq_cptr = irq_res.value().irq_cap.cptr();
    const oz::sys::CPtr io_cptr = io_res.value().ioport_cap.cptr();

    const auto non_owner_rst = oz::hwman::client::begin_reset(g_env.osman_ep.cptr(), g_env.non_flr_gid);
    const auto begin_res = oz::hwman::client::begin_reset(g_env.devman_ep.cptr(), g_env.non_flr_gid);
    const bool caps_revoked =
        is_cap_revoked(grp_cptr) &&
        is_cap_revoked(dev_cptr) &&
        (!has_dev1 || is_cap_revoked(dev1_cptr)) &&
        has_bar && is_cap_revoked(bar_cptr) &&
        is_cap_revoked(irq_cptr) &&
        is_cap_revoked(io_cptr);

    // Clear OwnedCPtrs without failing (kernel delete on already-revoked slot is harmless).
    g_env.non_flr_grp.group_cap.reset();
    g_env.non_flr_dev.dev_cap.reset();
    g_env.non_flr_dev1.dev_cap.reset();
    bar_cap.reset();
    irq_res.value().irq_cap.reset();
    io_res.value().ioport_cap.reset();

    oz::hwman::AcquireFailureDetail rst_det{};
    const auto acq_while_rst = oz::hwman::client::acquire_group(
        g_env.devman_ep.cptr(), g_env.non_flr_gid, oz::hwman::LeasePurpose::HostDriver, &rst_det);
    const auto fin_res = oz::hwman::client::finish_reset(g_env.devman_ep.cptr(), g_env.non_flr_gid);

    // Re-acquire and re-bind IOAS, then return group to Free.
    oz::rt::OwnedCPtr root_iopt{};
    auto re_grp = oz::hwman::client::acquire_group(
        g_env.devman_ep.cptr(), g_env.non_flr_gid, oz::hwman::LeasePurpose::HostDriver);
    const bool rebind_ok =
        re_grp.is_ok() &&
        retype_obj(g_env.io_ram.cptr(), oz::CapType::IOPageTable, 0, root_iopt) &&
        oz::kproto::device::group_bind_ioas(re_grp.value().group_cap.cptr(), root_iopt.cptr()).is_ok();
    root_iopt.reset();
    if (re_grp.is_ok()) {
        re_grp.value().group_cap.reset();
        (void)oz::hwman::client::begin_reset(g_env.devman_ep.cptr(), g_env.non_flr_gid);
        (void)oz::hwman::client::finish_reset(g_env.devman_ep.cptr(), g_env.non_flr_gid);
    }

    const bool t4_ok =
        !non_owner_rst.is_ok() && non_owner_rst.error() == oz::OzError::PermissionDenied &&
        begin_res.is_ok() &&
        begin_res.value().flr_device_count == 0 &&
        begin_res.value().revoked_irq_count == 1 &&
        begin_res.value().revoked_ioport_count == 1 &&
        caps_revoked &&
        !acq_while_rst.is_ok() && acq_while_rst.error() == oz::OzError::AlreadyExists &&
        rst_det == oz::hwman::AcquireFailureDetail::ResetInProgress &&
        fin_res.is_ok() &&
        fin_res.value().status == static_cast<std::int32_t>(oz::OzError::Success) &&
        fin_res.value().remaining_flr_devices == 0 &&
        rebind_ok;
    report("T4: Non-FLR HostDriver 2-stage recovery & coupled revoke", t4_ok);
}

void run_t5_flr_passthrough_recovery() noexcept {
    auto grp_res = oz::hwman::client::acquire_group(
        g_env.osman_ep.cptr(), g_env.flr_gid, oz::hwman::LeasePurpose::Passthrough);
    if (!grp_res.is_ok()) {
        report("T5: FLR Passthrough non-blocking 2-stage recovery", false);
        return;
    }
    auto dev_res = oz::hwman::client::get_group_device(g_env.osman_ep.cptr(), g_env.flr_gid, 0);
    auto irq_res = oz::hwman::client::alloc_irq(g_env.osman_ep.cptr(), 1, g_env.flr_gid);
    oz::rt::OwnedCPtr root_iopt{};
    const bool setup_ok =
        dev_res.is_ok() && dev_res.value().info.flr_capable() && irq_res.is_ok() &&
        retype_obj(g_env.io_ram.cptr(), oz::CapType::IOPageTable, 0, root_iopt) &&
        oz::kproto::device::group_bind_ioas(grp_res.value().group_cap.cptr(), root_iopt.cptr()).is_ok() &&
        oz::kproto::device::set_bus_master(dev_res.value().dev_cap.cptr(), true).is_ok();
    if (setup_ok && g_env.flr_has_msi_or_msix != 0) {
        (void)oz::kproto::device::configure_msi(
            dev_res.value().dev_cap.cptr(), 0, irq_res.value().irq_cap.cptr());
    }
    root_iopt.reset();
    if (!setup_ok) {
        report("T5: FLR Passthrough non-blocking 2-stage recovery", false);
        return;
    }

    const oz::sys::CPtr grp_cptr = grp_res.value().group_cap.cptr();
    const oz::sys::CPtr dev_cptr = dev_res.value().dev_cap.cptr();
    const oz::sys::CPtr irq_cptr = irq_res.value().irq_cap.cptr();

    const auto begin_res = oz::hwman::client::begin_reset(g_env.osman_ep.cptr(), g_env.flr_gid);
    const bool revoked_ok =
        is_cap_revoked(grp_cptr) && is_cap_revoked(dev_cptr) && is_cap_revoked(irq_cptr);
    grp_res.value().group_cap.reset();
    dev_res.value().dev_cap.reset();
    irq_res.value().irq_cap.reset();

    const auto imm_fin = oz::hwman::client::finish_reset(g_env.osman_ep.cptr(), g_env.flr_gid);
    const bool imm_busy_ok =
        imm_fin.is_ok() &&
        imm_fin.value().status == static_cast<std::int32_t>(oz::OzError::WouldBlock) &&
        imm_fin.value().kernel_err == oz::SYS_ERR_BUSY &&
        imm_fin.value().remaining_flr_devices >= 1;

    std::uint32_t busy_polls = 0;
    const bool polled_ok = poll_finish_reset(g_env.osman_ep.cptr(), g_env.flr_gid, busy_polls);

    // Re-acquire and verify vendor ID intact, BME cleared, and IOAS re-bindable.
    auto re_grp = oz::hwman::client::acquire_group(
        g_env.osman_ep.cptr(), g_env.flr_gid, oz::hwman::LeasePurpose::Passthrough);
    auto re_dev = re_grp.is_ok()
                      ? oz::hwman::client::get_group_device(g_env.osman_ep.cptr(), g_env.flr_gid, 0)
                      : oz::Result<oz::hwman::client::AcquiredDevice>(oz::OzError::InvalidArgument);
    const auto vid_res = re_dev.is_ok()
                             ? oz::kproto::device::read_config(re_dev.value().dev_cap.cptr(), 0x00, 2)
                             : oz::Result<std::uint32_t>(oz::OzError::InvalidArgument);
    const auto cmd_res = re_dev.is_ok()
                             ? oz::kproto::device::read_config(re_dev.value().dev_cap.cptr(), 0x04, 2)
                             : oz::Result<std::uint32_t>(oz::OzError::InvalidArgument);
    oz::rt::OwnedCPtr re_iopt{};
    const bool rebind_ok =
        re_grp.is_ok() &&
        retype_obj(g_env.io_ram.cptr(), oz::CapType::IOPageTable, 0, re_iopt) &&
        oz::kproto::device::group_bind_ioas(re_grp.value().group_cap.cptr(), re_iopt.cptr()).is_ok();
    re_iopt.reset();
    if (re_grp.is_ok()) {
        re_grp.value().group_cap.reset();
        if (re_dev.is_ok()) {
            re_dev.value().dev_cap.reset();
        }
        (void)oz::hwman::client::begin_reset(g_env.osman_ep.cptr(), g_env.flr_gid);
        std::uint32_t cleanup_polls = 0;
        (void)poll_finish_reset(g_env.osman_ep.cptr(), g_env.flr_gid, cleanup_polls);
    }

    const bool t5_ok =
        begin_res.is_ok() && begin_res.value().flr_device_count >= 1 &&
        begin_res.value().revoked_irq_count == 1 &&
        revoked_ok && imm_busy_ok && polled_ok &&
        vid_res.is_ok() && vid_res.value() == g_env.flr_vid &&
        cmd_res.is_ok() && (cmd_res.value() & 0x4U) == 0 &&
        rebind_ok;
    report("T5: FLR Passthrough non-blocking 2-stage recovery", t5_ok);
}

void run_t6_percpu_irq() noexcept {
    auto v0a = oz::hwman::client::alloc_irq(g_env.devman_ep.cptr(), 0);
    auto v0b = oz::hwman::client::alloc_irq(g_env.devman_ep.cptr(), 0);
    auto v1 = oz::hwman::client::alloc_irq(g_env.devman_ep.cptr(), 1);
    const auto bad_cpu = oz::hwman::client::alloc_irq(g_env.devman_ep.cptr(), 99);
    const auto unleased_grp = oz::hwman::client::alloc_irq(g_env.devman_ep.cptr(), 0, g_env.flr_gid);

    const bool alloc_ok =
        v0a.is_ok() && v0b.is_ok() && v1.is_ok() &&
        v0a.value().vector >= oz::hwman::USER_IRQ_VECTOR_MIN &&
        v0a.value().vector <= oz::hwman::USER_IRQ_VECTOR_MAX &&
        v0b.value().vector >= oz::hwman::USER_IRQ_VECTOR_MIN &&
        v0b.value().vector <= oz::hwman::USER_IRQ_VECTOR_MAX &&
        v1.value().vector >= oz::hwman::USER_IRQ_VECTOR_MIN &&
        v1.value().vector <= oz::hwman::USER_IRQ_VECTOR_MAX &&
        v0a.value().vector != v0b.value().vector &&
        !bad_cpu.is_ok() && bad_cpu.error() == oz::OzError::NotFound &&
        !unleased_grp.is_ok() && unleased_grp.error() == oz::OzError::InvalidArgument;
    if (!alloc_ok) {
        report("T6: Per-CPU AllocIrq, delivery, sanitize & vector reuse", false);
        return;
    }

    oz::rt::OwnedCPtr n0_recv{}, n0_send{}, n1_recv{}, n1_send{};
    const bool notif_ok =
        retype_obj(g_env.io_ram.cptr(), oz::CapType::RecvNotification, 0, n0_recv) &&
        retype_obj(g_env.io_ram.cptr(), oz::CapType::RecvNotification, 0, n1_recv);
    auto s0_slot = oz::rt::RootCSpace::alloc();
    auto s1_slot = oz::rt::RootCSpace::alloc();
    const bool send_ok =
        notif_ok && s0_slot.is_ok() && s1_slot.is_ok() &&
        oz::kproto::notif::create_send_notification(n0_recv.cptr(), s0_slot.value().cptr()).is_ok() &&
        oz::kproto::notif::create_send_notification(n1_recv.cptr(), s1_slot.value().cptr()).is_ok();
    if (send_ok) {
        n0_send = std::move(s0_slot.value());
        n1_send = std::move(s1_slot.value());
    }

    const bool bind0_ok =
        send_ok &&
        oz::kproto::irq::set_notification(v0a.value().irq_cap.cptr(), n0_send.cptr(), 0x1ULL, 0).is_ok() &&
        oz::kproto::irq::configure_budget(v0a.value().irq_cap.cptr(), 100000, 10000).is_ok() &&
        oz::kproto::irq::ack(v0a.value().irq_cap.cptr()).is_ok() &&
        oz::kproto::irq::trigger(v0a.value().irq_cap.cptr()).is_ok() &&
        wait_notif_bit(n0_recv.cptr(), 0x1ULL);

    const bool bind1_ok =
        send_ok &&
        oz::kproto::irq::set_notification(v1.value().irq_cap.cptr(), n1_send.cptr(), 0x2ULL, 0).is_ok() &&
        oz::kproto::irq::configure_budget(v1.value().irq_cap.cptr(), 100000, 10000).is_ok() &&
        oz::kproto::irq::ack(v1.value().irq_cap.cptr()).is_ok() &&
        oz::kproto::irq::trigger(v1.value().irq_cap.cptr()).is_ok() &&
        wait_notif_bit(n1_recv.cptr(), 0x2ULL);

    // Release v0a, verify revocation + sanitization on vector reuse (no stale notification to n0).
    const std::uint32_t old_vec = v0a.value().vector;
    const oz::sys::CPtr old_cptr = v0a.value().irq_cap.cptr();
    const bool rel_ok = oz::hwman::client::release_irq(g_env.devman_ep.cptr(), v0a.value().irq_token).is_ok();
    const bool old_revoked = is_cap_revoked(old_cptr);
    v0a.value().irq_cap.reset();

    auto v0_reuse = oz::hwman::client::alloc_irq(g_env.devman_ep.cptr(), 0);
    bool no_stale_notif = false;
    if (v0_reuse.is_ok()) {
        (void)oz::kproto::irq::configure_budget(v0_reuse.value().irq_cap.cptr(), 100000, 10000);
        (void)oz::kproto::irq::ack(v0_reuse.value().irq_cap.cptr());
        (void)oz::kproto::irq::trigger(v0_reuse.value().irq_cap.cptr());
        for (int i = 0; i < 50000; ++i) {
            __asm__ volatile("pause" ::: "memory");
        }
        auto stale_poll = oz::kproto::notif::poll(n0_recv.cptr());
        no_stale_notif = !stale_poll.is_ok() && stale_poll.error() == oz::OzError::WouldBlock;
        (void)oz::hwman::client::release_irq(g_env.devman_ep.cptr(), v0_reuse.value().irq_token);
    }

    (void)oz::hwman::client::release_irq(g_env.devman_ep.cptr(), v0b.value().irq_token);
    (void)oz::hwman::client::release_irq(g_env.devman_ep.cptr(), v1.value().irq_token);

    // Group-coupled cleanup on BeginReset.
    auto g_tmp = oz::hwman::client::acquire_group(
        g_env.devman_ep.cptr(), g_env.non_flr_gid, oz::hwman::LeasePurpose::HostDriver);
    auto g_irq = g_tmp.is_ok()
                     ? oz::hwman::client::alloc_irq(g_env.devman_ep.cptr(), 0, g_env.non_flr_gid)
                     : oz::Result<oz::hwman::client::AllocatedIrq>(oz::OzError::InvalidArgument);
    const oz::sys::CPtr g_irq_cptr = g_irq.is_ok() ? g_irq.value().irq_cap.cptr() : oz::sys::CPTR_NULL;
    auto g_rst = g_tmp.is_ok()
                     ? oz::hwman::client::begin_reset(g_env.devman_ep.cptr(), g_env.non_flr_gid)
                     : oz::Result<oz::hwman::BeginResetResp>(oz::OzError::InvalidArgument);
    const bool grp_irq_revoked = g_irq.is_ok() && is_cap_revoked(g_irq_cptr);
    if (g_tmp.is_ok()) {
        g_tmp.value().group_cap.reset();
        if (g_irq.is_ok()) {
            g_irq.value().irq_cap.reset();
        }
        (void)oz::hwman::client::finish_reset(g_env.devman_ep.cptr(), g_env.non_flr_gid);
    }

    const bool t6_ok =
        bind0_ok && bind1_ok && rel_ok && old_revoked &&
        v0_reuse.is_ok() && v0_reuse.value().vector == old_vec && no_stale_notif &&
        g_rst.is_ok() && g_rst.value().revoked_irq_count == 1 && grp_irq_revoked;
    report("T6: Per-CPU AllocIrq, delivery, sanitize & vector reuse", t6_ok);
}

void run_t7_ioport_exclusivity() noexcept {
    auto r_low = oz::hwman::client::acquire_ioport_range(g_env.devman_ep.cptr(), 0x80, 2);
    const auto in_res = r_low.is_ok()
                            ? oz::kproto::ioport::in(r_low.value().ioport_cap.cptr(), 0x80, 1)
                            : oz::Result<std::uint32_t>(oz::OzError::InvalidArgument);
    const auto overlap = oz::hwman::client::acquire_ioport_range(g_env.devman_ep.cptr(), 0x81, 2);
    auto r_adj = oz::hwman::client::acquire_ioport_range(g_env.devman_ep.cptr(), 0x82, 2);
    auto r_high = oz::hwman::client::acquire_ioport_range(g_env.devman_ep.cptr(), 0x1000, 4);

    const auto cfg_mid = oz::hwman::client::acquire_ioport_range(g_env.devman_ep.cptr(), 0xCF8, 8);
    const auto cfg_lo = oz::hwman::client::acquire_ioport_range(g_env.devman_ep.cptr(), 0xCF7, 2);
    const auto cfg_hi = oz::hwman::client::acquire_ioport_range(g_env.devman_ep.cptr(), 0xCFF, 2);

    const oz::sys::CPtr low_cptr = r_low.is_ok() ? r_low.value().ioport_cap.cptr() : oz::sys::CPTR_NULL;
    const bool rel_ok =
        r_low.is_ok() &&
        oz::hwman::client::release_ioport_range(g_env.devman_ep.cptr(), r_low.value().port_token).is_ok();
    const bool low_revoked = r_low.is_ok() && is_cap_revoked(low_cptr);
    if (r_low.is_ok()) {
        r_low.value().ioport_cap.reset();
    }
    auto re_low = oz::hwman::client::acquire_ioport_range(g_env.devman_ep.cptr(), 0x80, 2);

    if (re_low.is_ok()) {
        (void)oz::hwman::client::release_ioport_range(g_env.devman_ep.cptr(), re_low.value().port_token);
    }
    if (r_adj.is_ok()) {
        (void)oz::hwman::client::release_ioport_range(g_env.devman_ep.cptr(), r_adj.value().port_token);
    }
    if (r_high.is_ok()) {
        (void)oz::hwman::client::release_ioport_range(g_env.devman_ep.cptr(), r_high.value().port_token);
    }

    const bool t7_ok =
        r_low.is_ok() && in_res.is_ok() &&
        !overlap.is_ok() && overlap.error() == oz::OzError::AlreadyExists &&
        r_adj.is_ok() && r_high.is_ok() &&
        !cfg_mid.is_ok() && cfg_mid.error() == oz::OzError::InvalidArgument &&
        !cfg_lo.is_ok() && cfg_lo.error() == oz::OzError::InvalidArgument &&
        !cfg_hi.is_ok() && cfg_hi.error() == oz::OzError::InvalidArgument &&
        rel_ok && low_revoked && re_low.is_ok();
    report("T7: IOPort range exclusivity, 0xCF8..0xCFF guard & release/reuse", t7_ok);
}

void run_t8_framebuffer_lease() noexcept {
    if (g_env.fb_present == 0) {
        const auto res = oz::hwman::client::acquire_framebuffer(g_env.devman_ep.cptr());
        report("T8: FrameBuffer absent returns NotFound",
               !res.is_ok() && res.error() == oz::OzError::NotFound);
        return;
    }

    auto fb1 = oz::hwman::client::acquire_framebuffer(g_env.devman_ep.cptr());
    const auto fb_dup = oz::hwman::client::acquire_framebuffer(g_env.admin_ep.cptr());
    bool meta_ok = false;
    bool rights_ok = false;
    bool revoked_ok = false;
    if (fb1.is_ok()) {
        const auto& f = fb1.value();
        meta_ok = f.phys_addr == g_env.boot_info->fb_phys_addr &&
                  f.size_bytes >= g_env.boot_info->fb_size &&
                  f.width == g_env.boot_info->fb_width &&
                  f.height == g_env.boot_info->fb_height;
        auto id = oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, f.fb_cap.cptr());
        const oz::CapRights r =
            id.is_ok() ? oz::CapRights::from_raw(id.value().rights) : oz::CapRights::NONE;
        rights_ok = id.is_ok() &&
                    !r.has(oz::SlotRights::REVOKE) &&
                    !r.has_object(oz::ObjectRights::Memory::EXECUTE) &&
                    r.has_object(oz::ObjectRights::Memory::READ | oz::ObjectRights::Memory::WRITE |
                                 oz::ObjectRights::Memory::NOCACHE);
        const oz::sys::CPtr cptr = f.fb_cap.cptr();
        const bool rel_ok = oz::hwman::client::release_framebuffer(g_env.devman_ep.cptr()).is_ok();
        revoked_ok = rel_ok && is_cap_revoked(cptr);
        fb1.value().fb_cap.reset();
    }
    auto fb2 = oz::hwman::client::acquire_framebuffer(g_env.devman_ep.cptr());
    if (fb2.is_ok()) {
        (void)oz::hwman::client::release_framebuffer(g_env.devman_ep.cptr());
    }

    const bool t8_ok = fb1.is_ok() && !fb_dup.is_ok() &&
                       fb_dup.error() == oz::OzError::AlreadyExists &&
                       meta_ok && rights_ok && revoked_ok && fb2.is_ok();
    report("T8: FrameBuffer exclusivity, metadata, attenuated rights & release/reuse", t8_ok);
}

void run_t9_reply_error_rollback() noexcept {
    oz::rt::OwnedCPtr ng_ep{};
    const oz::CapRights no_grant =
        oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE);
    if (!copy_cap(g_env.admin_ep.cptr(), no_grant, ng_ep)) {
        report("T9: Phase-1 reply error rollback leaks no hardware state", false);
        return;
    }

    const auto rb_grp = oz::hwman::client::acquire_group(
        ng_ep.cptr(), g_env.non_flr_gid, oz::hwman::LeasePurpose::HostDriver);
    const auto rb_irq = oz::hwman::client::alloc_irq(ng_ep.cptr(), 0);
    const auto rb_io = oz::hwman::client::acquire_ioport_range(ng_ep.cptr(), 0x80, 1);
    const auto rb_fb = (g_env.fb_present != 0)
                           ? oz::hwman::client::acquire_framebuffer(ng_ep.cptr())
                           : oz::Result<oz::hwman::client::AcquiredFrameBuffer>(oz::OzError::PermissionDenied);

    const auto sum = oz::hwman::client::query_summary(g_env.admin_ep.cptr());
    const auto gi = oz::hwman::client::get_group_info(g_env.admin_ep.cptr(), g_env.non_flr_gid);

    const bool t9_ok =
        !rb_grp.is_ok() && rb_grp.error() == oz::OzError::PermissionDenied &&
        !rb_irq.is_ok() && rb_irq.error() == oz::OzError::PermissionDenied &&
        !rb_io.is_ok() && rb_io.error() == oz::OzError::PermissionDenied &&
        !rb_fb.is_ok() && rb_fb.error() == oz::OzError::PermissionDenied &&
        sum.is_ok() &&
        sum.value().active_irq_count == 0 &&
        sum.value().active_ioport_count == 0 &&
        sum.value().fb_leased == 0 &&
        gi.is_ok() &&
        gi.value().state == static_cast<std::uint32_t>(oz::hwman::GroupState::Free);
    report("T9: Phase-1 reply error rollback leaks no hardware state", t9_ok);
}

} // namespace

extern "C" int oz_boot_main(const oz::BootInfo* boot_info) {
    log_str("\n\r========================================================\n\r");
    log_str(" [OZ_OS] Tier-1 HwMan Test Runner (htest, pure Tier-0)\n\r");
    log_str("========================================================\n\r");

    if (!boot_info || boot_info->initrd_size == 0) {
        report("BootInfo present with InitRD", false);
        exit_qemu();
    }
    g_env.boot_info = boot_info;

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

    const oz::loader::TarFile hw_elf = oz::loader::tar_find_file(initrd_ptr, initrd_size, "hwman");
    if (!hw_elf.data) {
        report("Find Tier-1 hwman binary in initrd", false);
        exit_qemu();
    }

    oz::proc_env::Manifest mf{};
    const bool mf_ok = oz::loader::parse_manifest(hw_elf.data, hw_elf.size, mf) &&
                       mf.root_cnode_size_bits == 12 &&
                       mf.heap_policy == oz::proc_env::HeapPolicy::None &&
                       mf.initial_heap_size == 0 &&
                       mf.provides_name("svc/hwman") &&
                       mf.requires_name(oz::hwman::init_caps::CTRL_EP) &&
                       mf.requires_name(oz::hwman::init_caps::DEVICE_CONTROL);
    report("T1a: hwman Manifest v2 (bits=12, HeapPolicy::None, svc/hwman)", mf_ok);

    oz::rt::OwnedCPtr spawn_ram{}, cpu_cnode{}, ctrl_recv{}, temp_sched{};
    auto cpu_cnt_res = oz::kproto::cpu::get_cpu_count(oz::boot_env::cpu_control_cap());
    if (!cpu_cnt_res.is_ok() || cpu_cnt_res.value().online_count == 0) {
        report("Query online CPUs from CpuControl", false);
        exit_qemu();
    }
    g_env.online_cpus = cpu_cnt_res.value().online_count;

    const bool setup_ok =
        slice_ram(BOOTSTRAP_RAM_PAGES, spawn_ram) &&
        slice_ram(IO_RAM_PAGES, g_env.io_ram) &&
        retype_obj(oz::boot_env::ram_cap(), oz::CapType::CNode, 6, cpu_cnode) &&
        retype_obj(oz::boot_env::ram_cap(), oz::CapType::RecvEndpoint, 0, ctrl_recv) &&
        retype_obj(oz::boot_env::ram_cap(), oz::CapType::SchedNode, 0, temp_sched);
    if (!setup_ok) {
        report("Bootstrap RAM/CNode/Endpoint setup", false);
        exit_qemu();
    }

    const std::uint8_t root_bits = oz::rt::RootCSpace::root_size_bits();
    for (std::uint32_t c = 0; c < g_env.online_cpus && c < oz::hwman::MAX_CPUS; ++c) {
        oz::rt::OwnedCPtr raw_core{};
        auto slot = oz::rt::RootCSpace::alloc();
        if (!slot.is_ok()) {
            report("Allocate slot for CpuCore", false);
            exit_qemu();
        }
        raw_core = std::move(slot.value());
        const oz::sys::CPtr dst{oz::compose_cptr(cpu_cnode.cptr().raw, c, 6, root_bits)};
        if (!oz::kproto::cpu::create_core(oz::boot_env::cpu_control_cap(), c, raw_core.cptr()).is_ok() ||
            !oz::kproto::cnode::copy(
                 oz::sys::CPTR_ROOT, dst, raw_core.cptr(), oz::hwman::CPU_CORE_REQUIRED_RIGHTS)
                 .is_ok()) {
            report("Populate hwman/cpu_cnode", false);
            exit_qemu();
        }
    }

    auto admin_slot = oz::rt::RootCSpace::alloc();
    if (!admin_slot.is_ok() ||
        !oz::kproto::ipc::create_send_endpoint(
             ctrl_recv.cptr(),
             admin_slot.value().cptr(),
             oz::CapRights::for_endpoint(
                 oz::SlotRights::DUPLICATE | oz::SlotRights::REVOKE,
                 oz::CommRights::GRANT | oz::CommRights::GRANT_REPLY),
             oz::hwman::badge::ADMIN_UNBADGED)
             .is_ok()) {
        report("Create unbadged admin SendEndpoint", false);
        exit_qemu();
    }
    g_env.admin_ep = std::move(admin_slot.value());

    const oz::CapRights ep_rights = oz::CapRights::for_endpoint(
        oz::SlotRights::DUPLICATE, oz::CommRights::GRANT | oz::CommRights::GRANT_REPLY);
    const bool badges_ok =
        mint_ep(g_env.admin_ep.cptr(), ep_rights, oz::hwman::badge::PERM_READONLY, g_env.ro_ep) &&
        mint_ep(g_env.admin_ep.cptr(),
                ep_rights,
                oz::hwman::badge::make_badge(oz::hwman::badge::PERM_DEVMAN, 1),
                g_env.devman_ep) &&
        mint_ep(g_env.admin_ep.cptr(),
                ep_rights,
                oz::hwman::badge::make_badge(oz::hwman::badge::PERM_OSMAN, 2),
                g_env.osman_ep) &&
        mint_ep(g_env.admin_ep.cptr(), ep_rights, 0x1000ULL, g_env.bad_ep);
    if (!badges_ok) {
        report("Mint badged caller endpoints", false);
        exit_qemu();
    }

    const oz::CapRights cpu_cnode_rights = oz::CapRights::for_cnode(
        oz::SlotRights::DUPLICATE, oz::CommRights::GRANT, oz::ObjectRights::CNode::LOOKUP);
    oz::loader::InitialCap init_caps[6]{};
    std::size_t cap_count = 0;
    init_caps[cap_count++] = {
        oz::hwman::init_caps::CTRL_EP, ctrl_recv.cptr(), oz::hwman::CTRL_EP_REQUIRED_RIGHTS, 0};
    init_caps[cap_count++] = {
        oz::hwman::init_caps::DEVICE_CONTROL,
        oz::boot_env::device_control_cap(),
        oz::hwman::DEVICE_CONTROL_REQUIRED_RIGHTS,
        0};
    init_caps[cap_count++] = {
        oz::hwman::init_caps::IOPORT_LOW,
        oz::boot_env::root_ioport_cap(),
        oz::hwman::IOPORT_REQUIRED_RIGHTS,
        0};
    init_caps[cap_count++] = {
        oz::hwman::init_caps::IOPORT_HIGH,
        oz::boot_env::root_ioport_high_cap(),
        oz::hwman::IOPORT_REQUIRED_RIGHTS,
        0};
    init_caps[cap_count++] = {
        oz::hwman::init_caps::CPU_CNODE, cpu_cnode.cptr(), cpu_cnode_rights, 6};
    if (boot_info->fb_phys_addr != 0) {
        init_caps[cap_count++] = {
            oz::hwman::init_caps::FRAMEBUFFER,
            oz::boot_env::framebuffer_cap(),
            oz::hwman::FB_REQUIRED_RIGHTS,
            oz::hwman::pack_fb_dimensions(
                static_cast<std::uint16_t>(boot_info->fb_width),
                static_cast<std::uint16_t>(boot_info->fb_height))};
    }

    oz::loader::SpawnConfig spawn_cfg{};
    spawn_cfg.ram = spawn_ram.cptr();
    spawn_cfg.self_vspace = oz::boot_env::self_vspace();
    spawn_cfg.staging_vaddr = STAGING_VADDR;
    spawn_cfg.caps = init_caps;
    spawn_cfg.cap_count = cap_count;

    auto proc_res = oz::loader::spawn_process(spawn_cfg, hw_elf.data, hw_elf.size);
    if (!proc_res.is_ok()) {
        report("Spawn Tier-1 hwman", false);
        exit_qemu();
    }
    oz::loader::SpawnedProcess hw_proc = std::move(proc_res.value());
    cpu_cnode.reset();
    ctrl_recv.reset();

    const bool boot_sched_ok =
        oz::kproto::tcb::bind_sched_node(hw_proc.tcb.cptr(), temp_sched.cptr()).is_ok() &&
        oz::kproto::sched::switch_to(oz::boot_env::root_sched_node_cap(), temp_sched.cptr(), 200000)
            .is_ok();
    auto st_res = oz::kproto::sched::get_state(temp_sched.cptr());
    const bool passive_ok =
        boot_sched_ok && st_res.is_ok() &&
        st_res.value().dispatch_state == oz::SchedNodeDispatchState::Unready;
    (void)oz::kproto::tcb::unbind_sched_node(hw_proc.tcb.cptr());
    temp_sched.reset();
    if (!passive_ok) {
        report("hwman entered passive BlockedOnRecv state", false);
        exit_qemu();
    }

    run_t1_enumeration();
    if (g_env.flr_gid != INVALID_GID && g_env.non_flr_gid != INVALID_GID) {
        run_t2_badge_privileges();
        run_t3_exclusivity_and_attenuation();
        run_t4_non_flr_recovery();
        run_t5_flr_passthrough_recovery();
        run_t6_percpu_irq();
        run_t7_ioport_exclusivity();
        run_t8_framebuffer_lease();
        run_t9_reply_error_rollback();
    }

    g_env.non_flr_grp.group_cap.reset();
    g_env.non_flr_dev.dev_cap.reset();
    g_env.non_flr_dev1.dev_cap.reset();
    g_env.bad_ep.reset();
    g_env.osman_ep.reset();
    g_env.devman_ep.reset();
    g_env.ro_ep.reset();
    g_env.admin_ep.reset();
    g_env.io_ram.reset();
    hw_proc.tcb.reset();
    hw_proc.vspace.reset();
    hw_proc.cspace.reset();
    spawn_ram.reset();

    exit_qemu();
}
