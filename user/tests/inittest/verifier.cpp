#include "../../src/init/boot_cfg.hpp"
#include "test_protocol.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/hwman/protocol.hpp>
#include <oz/init/protocol.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/ioport.hpp>
#include <oz/loader/tar.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/proc_env/proc_env.hpp>
#include <oz/sched/protocol.hpp>
#include <oz/vmm/protocol.hpp>
#include <cstddef>
#include <cstdint>

OZ_PROC_CNODE_AND_MANIFEST(12, (oz::proc_env::Manifest{
    .initial_heap_size = 0,
    .magic = oz::proc_env::Manifest::MAGIC,
    .version = oz::proc_env::Manifest::VERSION,
    .stack_size = 16384,
    .root_cnode_size_bits = 12,
    .heap_policy = oz::proc_env::HeapPolicy::None,
    .reserved = {},
    .provides = {},
    .required = {"sched/query", "memman/readonly", "svc/hwman", "svc/vmm", "vmo/initrd"},
}));

namespace {

constexpr std::uint64_t INITRD_MAP_VADDR = 0x200000000000ULL;
constexpr std::uint32_t MAX_RETIRE_POLLS = 500000U;

int g_passes = 0;
int g_failures = 0;
oz::init::BootConfig g_cfg_tmp{};
oz::init::BootConfig g_live_cfg{};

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
    log_str(ok ? "[INITTEST][PASS] " : "[INITTEST][FAIL] ");
    log_str(name);
    log_str("\n\r");
    if (ok) {
        ++g_passes;
    } else {
        ++g_failures;
    }
}

[[nodiscard]] std::size_t str_len(const char* s) noexcept {
    std::size_t n = 0;
    while (s[n] != '\0') {
        ++n;
    }
    return n;
}

[[nodiscard]] bool streq(const char* a, const char* b) noexcept {
    std::size_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return false;
        }
        ++i;
    }
    return a[i] == b[i];
}

[[nodiscard]] bool has_service(const oz::init::BootConfig& cfg, const char* name) noexcept {
    for (std::size_t i = 0; i < cfg.service_count; ++i) {
        if (streq(cfg.services[i].name, name)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool run_t1_parser_tests() noexcept {
    const char* valid_cfg =
        "# Sample boot config\r\n"
        "\r\n"
        "[service]\r\n"
        "name = alpha\r\n"
        "binary = /bin/alpha\r\n"
        "mem_quota = 4M\r\n"
        "sched_role = none\r\n"
        "caps = svc/hwman=hwman/devman, vmo/initrd\r\n"
        "ready_sync = true\r\n"
        "\r\n"
        "[service]\r\n"
        "name = beta\r\n"
        "binary = /bin/beta\r\n"
        "mem_quota = 512K\r\n"
        "sched_role = ux_seat\r\n"
        "caps = \r\n"
        "ready_sync = no\r\n"
        "\r\n"
        "[service]\r\n"
        "name = gamma\r\n"
        "binary = /bin/gamma\r\n"
        "mem_quota = 1G\r\n"
        "sched_role = workload\r\n"
        "ready_sync = 0\r\n";

    oz::init::BootCfgParseError err{};
    if (!oz::init::parse_boot_cfg(valid_cfg, str_len(valid_cfg), g_cfg_tmp, &err)) {
        return false;
    }
    if (g_cfg_tmp.service_count != 3) {
        return false;
    }
    if (!streq(g_cfg_tmp.services[0].name, "alpha") ||
        !streq(g_cfg_tmp.services[0].binary, "/bin/alpha") ||
        g_cfg_tmp.services[0].mem_quota != 4ULL * 1024ULL * 1024ULL ||
        g_cfg_tmp.services[0].sched_role != oz::init::SchedRoleSpec::None ||
        !g_cfg_tmp.services[0].ready_sync ||
        g_cfg_tmp.services[0].cap_count != 2 ||
        !streq(g_cfg_tmp.services[0].caps[0].dest_name, "svc/hwman") ||
        !streq(g_cfg_tmp.services[0].caps[0].src_token, "hwman/devman") ||
        !streq(g_cfg_tmp.services[0].caps[1].dest_name, "vmo/initrd") ||
        !streq(g_cfg_tmp.services[0].caps[1].src_token, "vmo/initrd")) {
        return false;
    }
    if (g_cfg_tmp.services[1].mem_quota != 512ULL * 1024ULL ||
        g_cfg_tmp.services[1].sched_role != oz::init::SchedRoleSpec::UxSeat ||
        g_cfg_tmp.services[1].ready_sync ||
        g_cfg_tmp.services[1].cap_count != 0) {
        return false;
    }
    if (g_cfg_tmp.services[2].mem_quota != 1024ULL * 1024ULL * 1024ULL ||
        g_cfg_tmp.services[2].sched_role != oz::init::SchedRoleSpec::Workload) {
        return false;
    }

    const char* const bad_cases[] = {
        "name = orphan\n",
        "[unknown]\nname = x\n",
        "[service]\nname = only_name\n",
        "[service]\nbinary = /bin/no_name\n",
        "[service]\nname = a\nbinary = /a\n[service]\nname = a\nbinary = /b\n",
        "[service]\nname = a\nbinary = /a\ncaps = x, x\n",
        "[service]\nname = a\nbinary = /a\nsched_role = bogus\n",
        "[service]\nname = a\nbinary = /a\nmem_quota = 999999999999999G\n",
        "[service]\nname = a\nbinary = /a\nready_sync = maybe\n",
        "[service]\nname = a\nbinary = /a\nunknown_key = 1\n",
    };
    for (const char* bad : bad_cases) {
        if (oz::init::parse_boot_cfg(bad, str_len(bad), g_cfg_tmp, &err)) {
            return false;
        }
    }
    return true;
}

[[noreturn]] void exit_qemu(oz::sys::CPtr hwman_ep) noexcept {
    log_str("\n\r[INITTEST] Summary: passes=");
    log_dec(static_cast<std::uint64_t>(g_passes));
    log_str(" failures=");
    log_dec(static_cast<std::uint64_t>(g_failures));
    log_str("\n\r");
    const std::uint32_t exit_val = (g_failures == 0) ? 0x10U : 0x11U;
    auto io = oz::hwman::client::acquire_ioport_range(hwman_ep, 0xF4, 1);
    if (io.is_ok()) {
        (void)oz::kproto::ioport::out(io.value().ioport_cap.cptr(), 0xF4, 1, exit_val);
    }
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}

} // namespace

extern "C" int oz_main(int argc, const char* const* argv) {
    log_str("\n\r========================================================\n\r");
    log_str(" [OZ_OS] Tier-1 init Two-Phase Cold-Boot Test (inittest)\n\r");
    log_str("========================================================\n\r");

    const oz::sys::CPtr sched_ep = oz::proc_env::find("sched/query");
    const oz::sys::CPtr mem_ep = oz::proc_env::find("memman/readonly");
    const oz::sys::CPtr hwman_ep = oz::proc_env::find("svc/hwman");
    const oz::sys::CPtr vmm_ep = oz::proc_env::find("svc/vmm");
    const oz::sys::CPtr initrd_ep = oz::proc_env::find("vmo/initrd");
    const oz::sys::CPtr t2_ep = oz::proc_env::find("svc/mock_tier2");
    const oz::sys::CPtr osman_ep = oz::proc_env::find("svc/mock_osman");

    // T1: boot.cfg parser unit tests.
    report("T1: boot.cfg parser valid & invalid cases", run_t1_parser_tests());

    // T2: Wait for init to finish teardown and unbind BSP HostCore.
    std::uint32_t cpu_count = 0;
    std::uint32_t bsp_id = 0;
    std::uint64_t online_mask = 0;
    bool retired_ok = false;
    const auto q_cpu = oz::sched::client::query_cpu_count(sched_ep);
    if (q_cpu.is_ok()) {
        cpu_count = q_cpu.value().cpu_count;
        bsp_id = q_cpu.value().bsp_cpu_id;
        online_mask = q_cpu.value().online_ap_mask;
        for (std::uint32_t i = 0; i < MAX_RETIRE_POLLS; ++i) {
            const auto st = oz::sched::client::query_role_state(
                sched_ep, bsp_id, oz::sched::Role::HostCore);
            if (st.is_ok() && st.value().bound == 0) {
                retired_ok = true;
                break;
            }
            __asm__ volatile("pause" ::: "memory");
        }
    }
    report("T2: init retired cleanly and unbound BSP HostCore", retired_ok);

    // T3: All online CPUs brought up by init Phase 2.
    const std::uint64_t expected_mask =
        (cpu_count >= 64) ? ~std::uint64_t{0} : ((std::uint64_t{1} << cpu_count) - 1ULL);
    report("T3: sched reports all CPUs online",
           q_cpu.is_ok() && cpu_count >= 1 && online_mask == expected_mask);

    // T4: memman and hwman live and consistent after root-cap handoff.
    const auto ps = oz::memman::client::query_pool_stats(mem_ep);
    const auto hs = oz::hwman::client::query_summary(hwman_ep);
    const bool t4_ok = ps.is_ok() && ps.value().root_ram_count >= 1 &&
                       ps.value().total_managed_bytes > 0 &&
                       ps.value().active_domain_count >= 3 &&
                       hs.is_ok() && hs.value().group_count >= 1 &&
                       hs.value().iommu_enabled == 1 &&
                       hs.value().cpu_count == cpu_count;
    report("T4: memman & hwman stats consistent post-handoff", t4_ok);

    // T5: vmm InitRd immutable VMO mapping, RO enforcement, and live boot.cfg parse.
    std::uint64_t self_vs = 0;
    std::uint64_t view_id = 0;
    std::uint64_t data_off = 0;
    std::uint64_t data_size = 0;
    std::uint64_t frame_size = 0;
    const bool args_ok =
        oz::init::args::parse_u64_arg(argc, argv, oz::init::args::VMM_SELF_VSPACE, self_vs) &&
        oz::init::args::parse_u64_arg(argc, argv, oz::init::args::INITRD_VIEW, view_id) &&
        oz::init::args::parse_u64_arg(argc, argv, oz::init::args::INITRD_OFFSET, data_off) &&
        oz::init::args::parse_u64_arg(argc, argv, oz::init::args::INITRD_SIZE, data_size) &&
        oz::init::args::parse_u64_arg(argc, argv, oz::init::args::INITRD_FRAME_SIZE, frame_size);
    const auto rd_info = oz::vmm::client::query_initrd_info(initrd_ep);
    bool t5_ok = rd_info.is_ok() && args_ok && frame_size > 0;
    bool live_cfg_ok = false;
    if (t5_ok) {
        const auto rw_deny = oz::vmm::client::map_vmo(
            vmm_ep, self_vs, INITRD_MAP_VADDR, view_id, 0, frame_size,
            oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE);
        const auto ro_map = oz::vmm::client::map_vmo(
            vmm_ep, self_vs, INITRD_MAP_VADDR, view_id, 0, frame_size,
            oz::vmm::VmoRights::READ);
        t5_ok = !rw_deny.is_ok() && rw_deny.error() == oz::OzError::PermissionDenied && ro_map.is_ok();
        if (ro_map.is_ok()) {
            const auto* ptr = reinterpret_cast<const std::uint8_t*>(INITRD_MAP_VADDR + data_off);
            const oz::loader::TarFile cfg =
                oz::loader::tar_find_file(ptr, static_cast<std::size_t>(data_size), "boot.cfg");
            oz::init::BootCfgParseError err{};
            live_cfg_ok = cfg.data != nullptr &&
                          oz::init::parse_boot_cfg(
                              reinterpret_cast<const char*>(cfg.data), cfg.size, g_live_cfg, &err) &&
                          has_service(g_live_cfg, "vmm") &&
                          has_service(g_live_cfg, "mock_tier2") &&
                          has_service(g_live_cfg, "verifier");
            (void)oz::vmm::client::unmap_range(vmm_ep, self_vs, INITRD_MAP_VADDR, frame_size);
        }
    }
    report("T5: vmo/initrd RO map, RW denied, and live boot.cfg valid", t5_ok && live_cfg_ok);

    // T6: Service wiring & boot.cfg headless/desktop profile check.
    const auto p_t2 = t2_ep.is_valid()
                          ? oz::inittest::ping(t2_ep)
                          : oz::Result<oz::inittest::PingResp>(oz::OzError::InvalidCptr);
    const bool t2_ok = p_t2.is_ok() &&
                       p_t2.value().role_tag == oz::inittest::ROLE_TIER2 &&
                       p_t2.value().check_mask == oz::inittest::TIER2_ALL_CHECKS;
    bool profile_ok = false;
    const bool expect_desktop = live_cfg_ok && has_service(g_live_cfg, "mock_osman");
    if (expect_desktop) {
        const auto p_os = osman_ep.is_valid()
                              ? oz::inittest::ping(osman_ep)
                              : oz::Result<oz::inittest::PingResp>(oz::OzError::InvalidCptr);
        profile_ok = osman_ep.is_valid() && p_os.is_ok() &&
                     p_os.value().role_tag == oz::inittest::ROLE_OSMAN &&
                     p_os.value().check_mask == oz::inittest::OSMAN_ALL_CHECKS &&
                     cpu_count >= 2;
        report("T6: Desktop profile (mock_tier2 + mock_osman + SMP)", t2_ok && profile_ok);
    } else {
        profile_ok = !osman_ep.is_valid();
        report("T6: Headless profile (mock_tier2 only, no mock_osman)", t2_ok && profile_ok);
    }

    // T7: Exit QEMU via hwman-leased IOPort 0xF4.
    exit_qemu(hwman_ep);
}
