#include <oz/BootInfo.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/boot_env/boot_env.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/kproto.hpp>
#include <oz/loader/loader.hpp>
#include <oz/rt/rt.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

constexpr std::uint64_t INITRD_VADDR = 0x500000000000ULL;
constexpr std::uint64_t STAGING_VADDR = 0x550000000000ULL;
constexpr std::uint64_t SLICE_PAGES_2MB = (2ULL * 1024ULL * 1024ULL) / 4096ULL;

int g_passes = 0;
int g_failures = 0;

std::uint32_t g_ctor_calls = 0;
std::uint64_t g_ctor_magic = 0;

[[gnu::constructor(101)]] void envtest_ctor() {
    ++g_ctor_calls;
    g_ctor_magic = 0x454E565445535431ULL;
}

void log_str(const char* s) noexcept {
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, s);
}

void log_hex(std::uint64_t val) noexcept {
    char buf[19]{'0', 'x'};
    for (int i = 15; i >= 0; --i) {
        const auto nibble = static_cast<int>((val >> (i * 4)) & 0xFU);
        buf[2 + (15 - i)] = static_cast<char>((nibble < 10) ? ('0' + nibble) : ('A' + nibble - 10));
    }
    buf[18] = '\0';
    log_str(buf);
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

void report(const char* name, bool ok, std::uint64_t detail = 0, bool show_detail = false) noexcept {
    log_str(ok ? "[ENVTEST][PASS] " : "[ENVTEST][FAIL] ");
    log_str(name);
    if (!ok && show_detail) {
        log_str(" (got=");
        log_hex(detail);
        log_str(")");
    }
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

struct ChildRunResult {
    bool spawned{false};
    bool switched{false};
    bool clean_exit{false};
    bool got_result{false};
    bool got_exit{false};
    std::uint64_t result_lo{0};
    std::uint64_t exit_lo{0};
};

[[nodiscard]] bool create_notif_pair(oz::rt::OwnedCPtr& out_recv,
                                     oz::rt::OwnedCPtr& out_send) noexcept {
    auto r_res = oz::rt::RootCSpace::alloc();
    auto s_res = oz::rt::RootCSpace::alloc();
    if (!r_res.is_ok() || !s_res.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr r = std::move(r_res.value());
    oz::rt::OwnedCPtr s = std::move(s_res.value());
    if (!oz::kproto::ram::retype(oz::boot_env::ram_cap(), oz::CapType::RecvNotification, 0, r.cptr()).is_ok()) {
        return false;
    }
    if (!oz::kproto::notif::create_send_notification(r.cptr(), s.cptr()).is_ok()) {
        return false;
    }
    out_recv = std::move(r);
    out_send = std::move(s);
    return true;
}

[[nodiscard]] bool create_dummy_send_ep(oz::rt::OwnedCPtr& out_recv,
                                        oz::rt::OwnedCPtr& out_send) noexcept {
    auto r_res = oz::rt::RootCSpace::alloc();
    auto s_res = oz::rt::RootCSpace::alloc();
    if (!r_res.is_ok() || !s_res.is_ok()) {
        return false;
    }
    oz::rt::OwnedCPtr r = std::move(r_res.value());
    oz::rt::OwnedCPtr s = std::move(s_res.value());
    if (!oz::kproto::ram::retype(oz::boot_env::ram_cap(), oz::CapType::RecvEndpoint, 0, r.cptr()).is_ok()) {
        return false;
    }
    if (!oz::kproto::ipc::create_send_endpoint(r.cptr(), s.cptr()).is_ok()) {
        return false;
    }
    out_recv = std::move(r);
    out_send = std::move(s);
    return true;
}

ChildRunResult run_child(const oz::loader::SpawnConfig& cfg,
                         const oz::loader::TarFile& elf,
                         oz::sys::CPtr res_recv,
                         oz::sys::CPtr exit_recv) noexcept {
    ChildRunResult out{};
    auto proc_res = oz::loader::spawn_process(cfg, elf.data, elf.size);
    if (!proc_res.is_ok()) {
        return out;
    }
    out.spawned = true;
    oz::loader::SpawnedProcess proc = std::move(proc_res.value());

    auto sched_res = oz::rt::RootCSpace::alloc();
    if (!sched_res.is_ok()) {
        return out;
    }
    oz::rt::OwnedCPtr child_sched = std::move(sched_res.value());
    if (!oz::kproto::ram::retype(oz::boot_env::ram_cap(), oz::CapType::SchedNode, 0, child_sched.cptr()).is_ok()) {
        return out;
    }
    if (!oz::kproto::tcb::bind_sched_node(proc.tcb.cptr(), child_sched.cptr()).is_ok()) {
        return out;
    }

    auto sw = oz::kproto::sched::switch_to(oz::boot_env::root_sched_node_cap(), child_sched.cptr(), 200000);
    out.switched = sw.is_ok();

    if (auto st = oz::kproto::sched::get_state(child_sched.cptr()); st.is_ok()) {
        const auto& info = st.value();
        out.clean_exit = (info.state == oz::SchedNodeState::WAIT_START &&
                          info.dispatch_state == oz::SchedNodeDispatchState::Unready &&
                          !info.has_tcb);
    }

    if (auto rr = oz::kproto::notif::poll(res_recv); rr.is_ok()) {
        out.got_result = true;
        out.result_lo = rr.value().lo;
    }
    if (auto er = oz::kproto::notif::poll(exit_recv); er.is_ok()) {
        out.got_exit = true;
        out.exit_lo = er.value().lo;
    }
    return out;
}

} // namespace

extern "C" int oz_boot_main(const oz::BootInfo* boot_info) {
    log_str("\n\r========================================================\n\r");
    log_str(" [OZ_OS] Tier-0 Env & Loader Test Runner (envtest)\n\r");
    log_str("========================================================\n\r");

    // 1. oz_boot_env invariants.
    const bool boot_ok = (boot_info != nullptr &&
                          boot_info == oz::boot_env::boot_info() &&
                          boot_info->initrd_size > 0 &&
                          g_ctor_calls == 1 &&
                          g_ctor_magic == 0x454E565445535431ULL &&
                          oz::rt::RootCSpace::root_size_bits() == oz::boot_env::ROOT_CNODE_SIZE_BITS &&
                          oz::rt::RootCSpace::is_used(oz::CAP_RAM) &&
                          oz::rt::RootCSpace::is_used(oz::CAP_BOOTINFO) &&
                          oz::rt::RootCSpace::is_used(oz::CAP_SELF_CNODE) &&
                          !oz::rt::RootCSpace::is_used(1));
    report("oz_boot_env startup (BootInfo, RootCSpace, init_array, no slot leak)", boot_ok);

    // Quick malloc check on oz_boot_env heap.
    void* boot_buf = malloc(4096);
    if (boot_buf) {
        std::memset(boot_buf, 0xA5, 4096);
    }
    const bool boot_heap_ok = (boot_buf != nullptr && static_cast<std::uint8_t*>(boot_buf)[4095] == 0xA5U);
    free(boot_buf);
    report("oz_boot_env kproto heap malloc/free", boot_heap_ok);

    // 1b. Pure Tier-0 oz_ipc verification (no oz_legacy_* linked).
    {
        struct Demo48 {
            std::uint64_t w[6]{};
        };
        struct Demo40 {
            std::uint64_t w[5]{};
        };
        const Demo48 d48{{1, 2, 3, 4, 5, 6}};
        const oz::sys::Message m48 = oz::ipc::pack(d48);
        const auto u48 = oz::ipc::try_unpack<Demo48>(m48);
        const Demo40 d40{{10, 20, 30, 40, 50}};
        const oz::sys::Message m40 =
            oz::ipc::pack_with_cap(d40, oz::sys::CPTR_ROOT, oz::IpcSendCapMode::COPY);
        const bool codec_ok = u48.is_ok() && u48.value().w[5] == 6 &&
                              oz::ipc::try_unpack<Demo40>(m40).is_ok() &&
                              oz::ipc::try_unpack<Demo48>(m40).error() == oz::OzError::BufferTooSmall;

        auto count_used_low = []() -> std::size_t {
            std::size_t count = 0;
            for (std::uint32_t s = 1; s < 64; ++s) {
                if (oz::rt::RootCSpace::is_used(s)) {
                    ++count;
                }
            }
            return count;
        };

        const std::size_t used_before = count_used_low();
        bool recv_ok = false;
        {
            auto ep_res = oz::rt::RootCSpace::alloc();
            if (ep_res.is_ok()) {
                oz::rt::OwnedCPtr ep = std::move(ep_res.value());
                if (oz::kproto::ram::retype(oz::boot_env::ram_cap(), oz::CapType::RecvEndpoint, 0, ep.cptr())
                        .is_ok()) {
                    auto nb = oz::ipc::recv(ep.cptr(), /*accept_cap=*/true, /*nonblock=*/true);
                    recv_ok = (!nb.is_ok() && nb.error() == oz::OzError::WouldBlock);
                }
            }
        }
        const oz::OzError null_loop = oz::ipc::ServerLoop(oz::sys::CPTR_NULL, true).run(
            [](oz::ipc::IncomingMessage&) { return oz::ipc::ReplyMessage::empty(); });
        const bool no_leak = (count_used_low() == used_before);
        report("oz_ipc pure Tier-0 (codec, nonblock recv WouldBlock, null ServerLoop, no slot leak)",
               codec_ok && recv_ok && null_loop == oz::OzError::InvalidCptr && no_leak);
    }

    if (!boot_info || boot_info->initrd_size == 0) {
        exit_qemu();
    }

    // 2. Map InitRD via oz_boot_env::map_frame.
    const std::size_t initrd_pages =
        static_cast<std::size_t>((boot_info->initrd_size + boot_info->initrd_offset + 4095ULL) / 4096ULL);
    const bool initrd_mapped = oz::boot_env::map_frame(
                                   INITRD_VADDR, oz::boot_env::initrd_cap(), initrd_pages, oz::MapFrameFlags::NONE)
                                   .is_ok();
    report("oz_boot_env::map_frame maps InitRD read-only", initrd_mapped);
    if (!initrd_mapped) {
        exit_qemu();
    }

    const auto* initrd_ptr = reinterpret_cast<const std::uint8_t*>(INITRD_VADDR + boot_info->initrd_offset);
    const auto initrd_size = static_cast<std::size_t>(boot_info->initrd_size);

    // 3. TAR exact-match lookup.
    const oz::loader::TarFile tiny_elf = oz::loader::tar_find_file(initrd_ptr, initrd_size, "proc_env_tiny_test");
    const oz::loader::TarFile ram_elf = oz::loader::tar_find_file(initrd_ptr, initrd_size, "proc_env_ram_test");
    const oz::loader::TarFile prefix_miss = oz::loader::tar_find_file(initrd_ptr, initrd_size, "proc_env_tiny");
    report("oz_loader::tar_find_file finds ELF binaries and rejects prefix mismatch",
           tiny_elf.data != nullptr && ram_elf.data != nullptr && prefix_miss.data == nullptr);
    if (!tiny_elf.data || !ram_elf.data) {
        exit_qemu();
    }

    // 4. Parse v2 .oz_manifest sections.
    oz::proc_env::Manifest tiny_mf{};
    oz::proc_env::Manifest ram_mf{};
    const bool mf_ok = oz::loader::parse_manifest(tiny_elf.data, tiny_elf.size, tiny_mf) &&
                       oz::loader::parse_manifest(ram_elf.data, ram_elf.size, ram_mf) &&
                       tiny_mf.root_cnode_size_bits == 4 &&
                       tiny_mf.heap_policy == oz::proc_env::HeapPolicy::Premapped &&
                       tiny_mf.initial_heap_size == 64ULL * 1024ULL &&
                       tiny_mf.provides_name("svc/tiny_demo") &&
                       tiny_mf.requires_name("stdout") &&
                       tiny_mf.requires_name("data/greeting") &&
                       !tiny_mf.requires_name("nonexistent") &&
                       ram_mf.root_cnode_size_bits == 6 &&
                       ram_mf.heap_policy == oz::proc_env::HeapPolicy::Dynamic &&
                       ram_mf.requires_name("ram");
    report("oz_loader::parse_manifest reads v2 string-based manifests (bits 4 & 6)", mf_ok);

    // 5. Spawn & run proc_env_tiny_test (OZ_ROOT_CNODE_BITS(4), 64 KiB premapped heap, no "ram").
    {
        oz::rt::OwnedCPtr res_r{}, res_s{}, exit_r{}, exit_s{}, out_r{}, out_s{}, greet_r{}, greet_s{};
        const bool prep_ok = create_notif_pair(res_r, res_s) &&
                             create_notif_pair(exit_r, exit_s) &&
                             create_dummy_send_ep(out_r, out_s) &&
                             create_dummy_send_ep(greet_r, greet_s);
        const oz::CapRights notif_rights =
            oz::CapRights::for_send_notification(oz::SlotRights::NONE, oz::CommRights::NONE);
        const oz::CapRights ep_rights =
            oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT);
        const oz::loader::InitialCap caps[] = {
            {"stdout", out_s.cptr(), ep_rights, 0},
            {"data/greeting", greet_s.cptr(), ep_rights, 0},
            {"result_notif", res_s.cptr(), notif_rights, 0},
        };
        const char* const argv[] = {"proc_env_tiny_test", "alpha", "spaced arg"};
        oz::loader::SpawnConfig cfg{};
        cfg.ram = oz::boot_env::ram_cap();
        cfg.self_vspace = oz::boot_env::self_vspace();
        cfg.staging_vaddr = STAGING_VADDR;
        cfg.exit_notif = exit_s.cptr();
        cfg.caps = caps;
        cfg.cap_count = 3;
        cfg.argv = argv;
        cfg.argc = 3;

        const ChildRunResult rr = prep_ok ? run_child(cfg, tiny_elf, res_r.cptr(), exit_r.cptr())
                                          : ChildRunResult{};
        const bool tiny_ok = prep_ok && rr.spawned && rr.switched && rr.clean_exit &&
                             rr.got_result && rr.result_lo == 0x3FULL &&
                             rr.got_exit && rr.exit_lo == (oz::EXIT_NOTIF_EXITED_BIT | 0ULL);
        report("oz_proc_env 4-bit CNode (16 slots), .init_array, argv, POLA & premapped heap",
               tiny_ok, rr.result_lo, true);
    }

    // 6. Spawn & run proc_env_ram_test (OZ_ROOT_CNODE_BITS(6), pure "ram" heap fallback).
    {
        oz::rt::OwnedCPtr res_r{}, res_s{}, exit_r{}, exit_s{};
        auto ram_slot = oz::rt::RootCSpace::alloc();
        const bool prep_ok = create_notif_pair(res_r, res_s) &&
                             create_notif_pair(exit_r, exit_s) &&
                             ram_slot.is_ok() &&
                             oz::kproto::ram::slice(oz::boot_env::ram_cap(), ram_slot.value().cptr(), SLICE_PAGES_2MB)
                                 .is_ok();
        oz::rt::OwnedCPtr child_ram = ram_slot.is_ok() ? std::move(ram_slot.value()) : oz::rt::OwnedCPtr{};
        const oz::CapRights notif_rights =
            oz::CapRights::for_send_notification(oz::SlotRights::NONE, oz::CommRights::NONE);
        const oz::CapRights ram_rights =
            oz::CapRights::for_ram(oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::Ram::ALL);
        const oz::loader::InitialCap caps[] = {
            {"ram", child_ram.cptr(), ram_rights, 0},
            {"result_notif", res_s.cptr(), notif_rights, 0},
        };
        const char* const argv[] = {"proc_env_ram_test"};
        oz::loader::SpawnConfig cfg{};
        cfg.ram = oz::boot_env::ram_cap();
        cfg.self_vspace = oz::boot_env::self_vspace();
        cfg.staging_vaddr = STAGING_VADDR;
        cfg.exit_notif = exit_s.cptr();
        cfg.caps = caps;
        cfg.cap_count = 2;
        cfg.argv = argv;
        cfg.argc = 1;

        const ChildRunResult rr = prep_ok ? run_child(cfg, ram_elf, res_r.cptr(), exit_r.cptr())
                                          : ChildRunResult{};
        const bool ram_ok = prep_ok && rr.spawned && rr.switched && rr.clean_exit &&
                            rr.got_result && rr.result_lo == 0x7ULL &&
                            rr.got_exit && rr.exit_lo == (oz::EXIT_NOTIF_EXITED_BIT | 42ULL);
        report("oz_proc_env 6-bit CNode (64 slots), pure 'ram' heap fallback & exit code 42",
               ram_ok, rr.result_lo, true);
    }

    // 7. Spawn & run proc_env_ram_test in hybrid mode (64 KiB premapped -> "ram" fallback).
    {
        oz::rt::OwnedCPtr res_r{}, res_s{}, exit_r{}, exit_s{};
        auto ram_slot = oz::rt::RootCSpace::alloc();
        const bool prep_ok = create_notif_pair(res_r, res_s) &&
                             create_notif_pair(exit_r, exit_s) &&
                             ram_slot.is_ok() &&
                             oz::kproto::ram::slice(oz::boot_env::ram_cap(), ram_slot.value().cptr(), SLICE_PAGES_2MB)
                                 .is_ok();
        oz::rt::OwnedCPtr child_ram = ram_slot.is_ok() ? std::move(ram_slot.value()) : oz::rt::OwnedCPtr{};
        const oz::CapRights notif_rights =
            oz::CapRights::for_send_notification(oz::SlotRights::NONE, oz::CommRights::NONE);
        const oz::CapRights ram_rights =
            oz::CapRights::for_ram(oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::Ram::ALL);
        const oz::loader::InitialCap caps[] = {
            {"ram", child_ram.cptr(), ram_rights, 0},
            {"result_notif", res_s.cptr(), notif_rights, 0},
        };
        const char* const argv[] = {"proc_env_ram_test", "--hybrid"};
        oz::loader::SpawnConfig cfg{};
        cfg.ram = oz::boot_env::ram_cap();
        cfg.self_vspace = oz::boot_env::self_vspace();
        cfg.staging_vaddr = STAGING_VADDR;
        cfg.premapped_heap_size = 64ULL * 1024ULL;
        cfg.exit_notif = exit_s.cptr();
        cfg.caps = caps;
        cfg.cap_count = 2;
        cfg.argv = argv;
        cfg.argc = 2;

        const ChildRunResult rr = prep_ok ? run_child(cfg, ram_elf, res_r.cptr(), exit_r.cptr())
                                          : ChildRunResult{};
        const bool hybrid_ok = prep_ok && rr.spawned && rr.switched && rr.clean_exit &&
                               rr.got_result && rr.result_lo == 0x7ULL &&
                               rr.got_exit && rr.exit_lo == (oz::EXIT_NOTIF_EXITED_BIT | 42ULL);
        report("oz_proc_env hybrid heap (64 KiB premapped -> 'ram' fallback) & exit code 42",
               hybrid_ok, rr.result_lo, true);
    }

    log_str("\n\r========================================================\n\r");
    log_str(" [ENVTEST SUMMARY]\n\r");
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
