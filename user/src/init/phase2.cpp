#include "phase2.hpp"
#include "boot_cfg.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/ELF.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/boot_env/boot_env.hpp>
#include <oz/hwman/protocol.hpp>
#include <oz/init/protocol.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/ipc.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/sched.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/loader/loader.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/proc_env/manifest.hpp>
#include <oz/rt/root_cspace.hpp>
#include <oz/sched/protocol.hpp>
#include <oz/vmm/protocol.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

namespace oz::init {
namespace {

constexpr std::uint64_t HOST_DOMAIN_QUOTA_BYTES = 64ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t DEFAULT_SERVICE_QUOTA_BYTES = 4ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t SPAWN_STAGING_BASE_VADDR = 0x560000000000ULL;
constexpr std::uint64_t SPAWN_OVERHEAD_BYTES = 512ULL * 1024ULL;
constexpr std::uint64_t PAGE_SIZE = 4096ULL;
constexpr std::uint64_t MIN_STACK_BYTES = 8192ULL;
constexpr std::uint64_t MAX_AP_WAIT_SPINS = 20000000ULL;
constexpr std::uint32_t MAX_PARK_POLLS = 1000000U;

constexpr std::size_t MAX_SERVICES_REG = 48;
constexpr std::size_t MAX_CHILD_CAPS = 32;
constexpr std::size_t MAX_CHILD_ARGS = 8;
constexpr std::size_t ARG_STR_CAP = 64;

struct ServiceRegEntry {
    rt::OwnedCPtr ep{};
    char name[MAX_NAME_LEN]{};
    bool valid{false};
    std::uint8_t pad[7]{};
};

struct HostRamCursor {
    rt::OwnedCPtr alloc_ep{};
    rt::OwnedCPtr current_ram{};

    [[nodiscard]] bool ensure_bytes(std::uint64_t needed) noexcept {
        if (alloc_ep.is_null()) {
            return false;
        }
        const std::uint64_t min_needed = needed + 4096ULL;
        if (current_ram.is_valid()) {
            auto info = kproto::ram::get_info(current_ram.cptr());
            if (info.is_ok() && info.value().remaining_bytes >= min_needed) {
                return true;
            }
        }
        std::uint64_t req_size = memman::CHUNK_SIZE_BYTES;
        if (min_needed > req_size) {
            if (!memman::align_up_chunk(min_needed, req_size)) {
                return false;
            }
        }
        auto chunk_res = memman::client::alloc_chunk(alloc_ep.cptr(), req_size);
        if (!chunk_res.is_ok()) {
            return false;
        }
        // Keep backing chunks live until init retires (memman reclaims domain only on exit/reclaim).
        (void)current_ram.release();
        current_ram = std::move(chunk_res.value().ram_cap);
        return current_ram.is_valid();
    }

    [[nodiscard]] bool retype(CapType type, std::uint64_t arg, rt::OwnedCPtr& out) noexcept {
        if (!ensure_bytes(64ULL * 1024ULL)) {
            return false;
        }
        auto slot = rt::RootCSpace::alloc();
        if (!slot.is_ok()) {
            return false;
        }
        rt::OwnedCPtr cap = std::move(slot.value());
        if (!kproto::ram::retype(current_ram.cptr(), type, arg, cap.cptr()).is_ok()) {
            return false;
        }
        out = std::move(cap);
        return true;
    }

    void reset() noexcept {
        current_ram.reset();
        alloc_ep.reset();
    }
};

struct Phase2State {
    BootConfig boot_cfg{};
    HostRamCursor host_ram{};
    rt::OwnedCPtr ready_recv_ep{};
    rt::OwnedCPtr vmm_admin_ep{};
    rt::OwnedCPtr deferred_bsp_host_sched{};
    std::uint64_t initrd_vmo_id{vmm::INVALID_VMO_ID};
    std::uint64_t initrd_frame_size{0};
    std::uint64_t initrd_data_offset{0};
    std::uint64_t initrd_data_size{0};
    ServiceRegEntry registry[MAX_SERVICES_REG]{};
    loader::InitialCap child_caps[MAX_CHILD_CAPS]{};
    rt::OwnedCPtr minted_caps[MAX_CHILD_CAPS]{};
    char arg_bufs[MAX_CHILD_ARGS][ARG_STR_CAP]{};
    const char* arg_ptrs[MAX_CHILD_ARGS]{};
    proc_env::Manifest child_manifest{};
    bool role_occupied[sched::MAX_CPUS][sched::ROLE_COUNT]{};
    bool vmm_ready{false};
    std::uint8_t pad[7]{};
};

Phase2State g_p2{};

void log_str(const char* s) noexcept {
    (void)kproto::cnode::write_str(sys::CPTR_ROOT, s);
}

void log_warn(const char* s) noexcept {
    log_str("[init][WARN] ");
    log_str(s);
    log_str("\n\r");
}

void log_warn_err(const char* s, OzError err) noexcept {
    log_str("[init][WARN] ");
    log_str(s);
    log_str(" err=");
    std::int32_t v = static_cast<std::int32_t>(err);
    char buf[16]{};
    std::size_t pos = 0;
    if (v < 0) {
        buf[pos++] = '-';
        v = -v;
    }
    char rev[16]{};
    std::size_t rlen = 0;
    if (v == 0) {
        rev[rlen++] = '0';
    } else {
        while (v > 0 && rlen < sizeof(rev)) {
            rev[rlen++] = static_cast<char>('0' + (v % 10));
            v /= 10;
        }
    }
    while (rlen > 0 && pos + 1 < sizeof(buf)) {
        buf[pos++] = rev[--rlen];
    }
    buf[pos] = '\0';
    log_str(buf);
    log_str("\n\r");
}

void log_service_event(const char* tag, const char* name) noexcept {
    log_str("[init] ");
    log_str(tag);
    log_str(": ");
    log_str(name);
    log_str("\n\r");
}

[[nodiscard]] bool streq(const char* a, const char* b) noexcept {
    if (!a || !b) {
        return false;
    }
    std::size_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return false;
        }
        ++i;
    }
    return a[i] == b[i];
}

template <std::size_t N>
void copy_cstr(char (&dst)[N], const char* src) noexcept {
    std::size_t i = 0;
    while (src && src[i] != '\0' && i + 1 < N) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

template <std::size_t N>
void format_hex_arg(char (&dst)[N], const char* prefix, std::uint64_t value) noexcept {
    std::size_t pos = 0;
    while (prefix[pos] != '\0' && pos + 1 < N) {
        dst[pos] = prefix[pos];
        ++pos;
    }
    if (pos + 3 < N) {
        dst[pos++] = '0';
        dst[pos++] = 'x';
    }
    const char* digits = "0123456789abcdef";
    char tmp[16]{};
    std::size_t len = 0;
    if (value == 0) {
        tmp[len++] = '0';
    } else {
        std::uint64_t v = value;
        while (v > 0 && len < sizeof(tmp)) {
            tmp[len++] = digits[v & 0xFULL];
            v >>= 4;
        }
    }
    while (len > 0 && pos + 1 < N) {
        dst[pos++] = tmp[--len];
    }
    dst[pos] = '\0';
}

void format_svc_name(char (&dst)[MAX_NAME_LEN], const char* svc_name) noexcept {
    const char* prefix = "svc/";
    std::size_t pos = 0;
    while (prefix[pos] != '\0' && pos + 1 < MAX_NAME_LEN) {
        dst[pos] = prefix[pos];
        ++pos;
    }
    std::size_t k = 0;
    while (svc_name && svc_name[k] != '\0' && pos + 1 < MAX_NAME_LEN) {
        dst[pos++] = svc_name[k++];
    }
    dst[pos] = '\0';
}

[[nodiscard]] loader::TarFile find_elf_in_initrd(const std::uint8_t* initrd_ptr,
                                                   std::size_t initrd_size,
                                                   const char* path) noexcept {
    if (!path || path[0] == '\0') {
        return {};
    }
    const char* stripped = path;
    while (stripped[0] == '/') {
        ++stripped;
    }
    if (const loader::TarFile f = loader::tar_find_file(initrd_ptr, initrd_size, stripped);
        f.data != nullptr) {
        return f;
    }
    char dot_path[MAX_PATH_LEN + 2]{};
    dot_path[0] = '.';
    dot_path[1] = '/';
    std::size_t pos = 2;
    for (std::size_t i = 0; stripped[i] != '\0' && pos + 1 < sizeof(dot_path); ++i) {
        dot_path[pos++] = stripped[i];
    }
    dot_path[pos] = '\0';
    if (const loader::TarFile f = loader::tar_find_file(initrd_ptr, initrd_size, dot_path);
        f.data != nullptr) {
        return f;
    }
    const char* base = stripped;
    for (std::size_t i = 0; stripped[i] != '\0'; ++i) {
        if (stripped[i] == '/' && stripped[i + 1] != '\0') {
            base = &stripped[i + 1];
        }
    }
    return loader::tar_find_file(initrd_ptr, initrd_size, base);
}

[[nodiscard]] std::uint64_t estimate_spawn_ram(const std::uint8_t* elf_data,
                                               std::size_t elf_size,
                                               const proc_env::Manifest* manifest) noexcept {
    std::uint64_t total = SPAWN_OVERHEAD_BYTES;
    if (elf_data && elf_size >= sizeof(elf::Elf64_Ehdr)) {
        const auto* ehdr = reinterpret_cast<const elf::Elf64_Ehdr*>(elf_data);
        if (elf::isValidElf(ehdr) && ehdr->e_phentsize >= sizeof(elf::Elf64_Phdr)) {
            const std::uint64_t ph_bytes =
                static_cast<std::uint64_t>(ehdr->e_phnum) * static_cast<std::uint64_t>(ehdr->e_phentsize);
            if (ehdr->e_phoff <= elf_size && ph_bytes <= elf_size - ehdr->e_phoff) {
                for (std::uint16_t i = 0; i < ehdr->e_phnum; ++i) {
                    const auto* ph = reinterpret_cast<const elf::Elf64_Phdr*>(
                        elf_data + ehdr->e_phoff +
                        (static_cast<std::uint64_t>(i) * static_cast<std::uint64_t>(ehdr->e_phentsize)));
                    if (ph->p_type == elf::PT_LOAD && ph->p_memsz > 0) {
                        const std::uint64_t off = ph->p_vaddr & (PAGE_SIZE - 1ULL);
                        const std::uint64_t aligned = (ph->p_memsz + off + (PAGE_SIZE - 1ULL)) & ~(PAGE_SIZE - 1ULL);
                        total += aligned;
                    }
                }
            }
        }
    }
    std::uint64_t stack_bytes = MIN_STACK_BYTES;
    if (manifest && manifest->stack_size > stack_bytes) {
        stack_bytes = (static_cast<std::uint64_t>(manifest->stack_size) + PAGE_SIZE - 1ULL) & ~(PAGE_SIZE - 1ULL);
    }
    total += stack_bytes;
    if (manifest && manifest->heap_policy == proc_env::HeapPolicy::Premapped && manifest->initial_heap_size > 0) {
        total += (manifest->initial_heap_size + PAGE_SIZE - 1ULL) & ~(PAGE_SIZE - 1ULL);
    }
    return total;
}

[[nodiscard]] bool mint_ep(sys::CPtr src,
                           CapRights rights,
                           std::uint64_t badge,
                           rt::OwnedCPtr& out) noexcept {
    auto slot = rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    rt::OwnedCPtr cap = std::move(slot.value());
    if (!kproto::cnode::mint(sys::CPTR_ROOT, cap.cptr(), src, rights, badge, 0).is_ok()) {
        return false;
    }
    out = std::move(cap);
    return true;
}

[[nodiscard]] bool copy_cap(sys::CPtr src, CapRights rights, rt::OwnedCPtr& out) noexcept {
    auto slot = rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    rt::OwnedCPtr cap = std::move(slot.value());
    if (!kproto::cnode::copy(sys::CPTR_ROOT, cap.cptr(), src, rights).is_ok()) {
        return false;
    }
    out = std::move(cap);
    return true;
}

[[nodiscard]] sys::CPtr registry_find(const char* name) noexcept {
    for (const auto& entry : g_p2.registry) {
        if (entry.valid && streq(entry.name, name)) {
            return entry.ep.cptr();
        }
    }
    return sys::CPTR_NULL;
}

void registry_put(const char* name, sys::CPtr src_ep) noexcept {
    if (!name || name[0] == '\0' || src_ep.is_null()) {
        return;
    }
    const CapRights copy_rights = CapRights::for_endpoint(
        SlotRights::DUPLICATE, CommRights::GRANT | CommRights::GRANT_REPLY);
    for (auto& entry : g_p2.registry) {
        if (entry.valid && streq(entry.name, name)) {
            rt::OwnedCPtr dup{};
            if (copy_cap(src_ep, copy_rights, dup)) {
                entry.ep = std::move(dup);
            }
            return;
        }
    }
    for (auto& entry : g_p2.registry) {
        if (!entry.valid) {
            rt::OwnedCPtr dup{};
            if (copy_cap(src_ep, copy_rights, dup)) {
                entry.ep = std::move(dup);
                copy_cstr(entry.name, name);
                entry.valid = true;
            }
            return;
        }
    }
}

[[nodiscard]] bool pick_temp_sched_slot(const Phase1Handoff& handoff,
                                        std::uint32_t& out_cpu,
                                        sched::Role& out_role) noexcept {
    static constexpr sched::Role AP_ORDER[] = {
        sched::Role::Workload,
        sched::Role::UxSeat,
        sched::Role::HostCore,
    };
    for (std::uint32_t c = 0; c < handoff.cpu_count; ++c) {
        if (c == handoff.bsp_cpu_id) {
            continue;
        }
        for (const sched::Role role : AP_ORDER) {
            if (!g_p2.role_occupied[c][static_cast<std::size_t>(role)]) {
                out_cpu = c;
                out_role = role;
                return true;
            }
        }
    }
    static constexpr sched::Role BSP_ORDER[] = {
        sched::Role::Workload,
        sched::Role::UxSeat,
    };
    for (const sched::Role role : BSP_ORDER) {
        if (!g_p2.role_occupied[handoff.bsp_cpu_id][static_cast<std::size_t>(role)]) {
            out_cpu = handoff.bsp_cpu_id;
            out_role = role;
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool pick_perm_sched_slot(const Phase1Handoff& handoff,
                                        SchedRoleSpec spec,
                                        std::uint32_t& out_cpu,
                                        sched::Role& out_role,
                                        bool& out_defer_bsp_host) noexcept {
    out_defer_bsp_host = false;
    sched::Role target = sched::Role::Workload;
    switch (spec) {
        case SchedRoleSpec::Host:
            target = sched::Role::HostCore;
            break;
        case SchedRoleSpec::UxSeat:
            target = sched::Role::UxSeat;
            break;
        case SchedRoleSpec::Workload:
            target = sched::Role::Workload;
            break;
        case SchedRoleSpec::None:
        default:
            return false;
    }
    const auto r_idx = static_cast<std::size_t>(target);
    for (std::uint32_t c = 0; c < handoff.cpu_count; ++c) {
        if (c == handoff.bsp_cpu_id) {
            continue;
        }
        if (!g_p2.role_occupied[c][r_idx]) {
            out_cpu = c;
            out_role = target;
            return true;
        }
    }
    if (target != sched::Role::HostCore && !g_p2.role_occupied[handoff.bsp_cpu_id][r_idx]) {
        out_cpu = handoff.bsp_cpu_id;
        out_role = target;
        return true;
    }
    if (target == sched::Role::HostCore && !g_p2.deferred_bsp_host_sched.is_valid()) {
        out_defer_bsp_host = true;
        out_cpu = handoff.bsp_cpu_id;
        out_role = sched::Role::HostCore;
        return true;
    }
    return false;
}

[[nodiscard]] bool wait_node_unready(sys::CPtr sched_node) noexcept {
    for (std::uint32_t i = 0; i < MAX_PARK_POLLS; ++i) {
        auto st = kproto::sched::get_state(sched_node);
        if (st.is_ok() && st.value().dispatch_state == SchedNodeDispatchState::Unready) {
            return true;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

[[nodiscard]] bool wait_for_ready(std::uint64_t expected_badge,
                                  rt::OwnedCPtr& out_pub_ep) noexcept {
    out_pub_ep.reset();
    while (true) {
        auto req_res = ipc::recv(g_p2.ready_recv_ep.cptr(), /*accept_cap=*/true, /*nonblock=*/false);
        if (!req_res.is_ok()) {
            return false;
        }
        ipc::IncomingMessage& req = req_res.value();
        if (req.badge != expected_badge) {
            const ReadyResp deny{.status = static_cast<std::int32_t>(OzError::PermissionDenied), .reserved = 0};
            (void)ipc::reply(ipc::pack(deny));
            continue;
        }
        const auto payload = req.unpack<ReadyReq>();
        const bool ok = (static_cast<Op>(payload.op) == Op::Ready) &&
                        (payload.status == static_cast<std::int32_t>(OzError::Success));
        if (ok && req.has_cap()) {
            out_pub_ep = std::move(req.received_cap);
        }
        const ReadyResp resp{
            .status = static_cast<std::int32_t>(ok ? OzError::Success : OzError::InvalidArgument),
            .reserved = 0,
        };
        (void)ipc::reply(ipc::pack(resp));
        return ok;
    }
}

void start_all_aps(const Phase1Handoff& handoff) noexcept {
    if (handoff.cpu_count <= 1) {
        return;
    }
    for (std::uint32_t c = 0; c < handoff.cpu_count; ++c) {
        if (c == handoff.bsp_cpu_id) {
            continue;
        }
        rt::OwnedCPtr ap_tcb{};
        rt::OwnedCPtr ap_base{};
        rt::OwnedCPtr ap_doorbell{};
        if (!g_p2.host_ram.retype(CapType::TCB, 0, ap_tcb) ||
            !g_p2.host_ram.retype(CapType::SchedNode, 0, ap_base) ||
            !g_p2.host_ram.retype(CapType::RecvNotification, 0, ap_doorbell)) {
            log_warn("Failed to allocate AP dispatcher objects");
            return;
        }
        if (!sched::client::start_ap_full(
                 handoff.sched_admin_ep.cptr(),
                 c,
                 ap_tcb.cptr(),
                 ap_base.cptr(),
                 ap_doorbell.cptr(),
                 0)
                 .is_ok()) {
            log_warn("StartAp failed for an AP core");
        }
    }

    const std::uint64_t expected_mask =
        (handoff.cpu_count >= 64) ? ~std::uint64_t{0} : ((std::uint64_t{1} << handoff.cpu_count) - 1ULL);
    for (std::uint64_t i = 0; i < MAX_AP_WAIT_SPINS; ++i) {
        const auto q = sched::client::query_cpu_count(handoff.sched_admin_ep.cptr());
        if (q.is_ok() && q.value().online_ap_mask == expected_mask) {
            log_str("[init] All AP cores online.\n\r");
            return;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    log_warn("Timed out waiting for all AP cores to come online");
}

void bootstrap_vmm(const Phase1Handoff& handoff,
                   const BootServiceEntry& entry,
                   const loader::TarFile& elf,
                   std::size_t entry_idx) noexcept {
    std::memset(&g_p2.child_manifest, 0, sizeof(g_p2.child_manifest));
    const bool has_mf = loader::parse_manifest(elf.data, elf.size, g_p2.child_manifest);
    const std::uint64_t spawn_bytes = estimate_spawn_ram(elf.data, elf.size, has_mf ? &g_p2.child_manifest : nullptr);
    if (!g_p2.host_ram.ensure_bytes(spawn_bytes)) {
        log_warn("Insufficient host RAM to spawn vmm");
        return;
    }

    rt::OwnedCPtr vmm_ctrl_recv{};
    if (!g_p2.host_ram.retype(CapType::RecvEndpoint, 0, vmm_ctrl_recv)) {
        log_warn("Failed to allocate vmm ctrl endpoint");
        return;
    }
    auto admin_slot = rt::RootCSpace::alloc();
    if (!admin_slot.is_ok() ||
        !kproto::ipc::create_send_endpoint(
             vmm_ctrl_recv.cptr(),
             admin_slot.value().cptr(),
             CapRights::for_endpoint(
                 SlotRights::DUPLICATE | SlotRights::REVOKE,
                 CommRights::GRANT | CommRights::GRANT_REPLY),
             vmm::badge::ADMIN_UNBADGED)
             .is_ok()) {
        log_warn("Failed to create vmm admin endpoint");
        return;
    }
    g_p2.vmm_admin_ep = std::move(admin_slot.value());

    const std::uint64_t quota = (entry.mem_quota != 0) ? entry.mem_quota : DEFAULT_SERVICE_QUOTA_BYTES;
    auto vmm_mem_res = memman::client::create_domain(handoff.memman_admin_ep.cptr(), quota);
    if (!vmm_mem_res.is_ok()) {
        log_warn("Failed to create memman domain for vmm");
        return;
    }
    memman::client::CreatedDomain vmm_mem_dom = std::move(vmm_mem_res.value());

    g_p2.child_caps[0] = {
        vmm::init_caps::CTRL_EP, vmm_ctrl_recv.cptr(), vmm::CTRL_EP_REQUIRED_RIGHTS, 0};
    g_p2.child_caps[1] = {
        vmm::init_caps::SELF_ALLOC_EP,
        vmm_mem_dom.alloc_ep.cptr(),
        vmm::MEMMAN_ALLOC_EP_REQUIRED_RIGHTS,
        0};

    loader::SpawnConfig cfg{};
    cfg.ram = g_p2.host_ram.current_ram.cptr();
    cfg.self_vspace = boot_env::self_vspace();
    cfg.staging_vaddr = SPAWN_STAGING_BASE_VADDR + (static_cast<std::uint64_t>(entry_idx) * 0x001000000000ULL);
    cfg.caps = g_p2.child_caps;
    cfg.cap_count = 2;
    cfg.grant_self_cnode = true;
    cfg.grant_self_tcb = true;
    cfg.grant_self_vspace = true;

    auto proc_res = loader::spawn_process(cfg, elf.data, elf.size);
    if (!proc_res.is_ok()) {
        log_warn("Failed to spawn vmm");
        return;
    }
    loader::SpawnedProcess vmm_proc = std::move(proc_res.value());
    vmm_ctrl_recv.reset();
    vmm_mem_dom.alloc_ep.reset();

    rt::OwnedCPtr temp_sched{};
    std::uint32_t temp_cpu = 0;
    sched::Role temp_role = sched::Role::Workload;
    if (!g_p2.host_ram.retype(CapType::SchedNode, 0, temp_sched) ||
        !pick_temp_sched_slot(handoff, temp_cpu, temp_role) ||
        !kproto::tcb::bind_sched_node(vmm_proc.tcb.cptr(), temp_sched.cptr()).is_ok() ||
        !sched::client::bind_role_node(
             handoff.sched_admin_ep.cptr(), temp_cpu, temp_role, temp_sched.cptr(), 0)
             .is_ok()) {
        log_warn("Failed to schedule vmm bootstrap");
        return;
    }

    const auto st_res = vmm::client::query_stats(g_p2.vmm_admin_ep.cptr());
    const bool unready_ok = wait_node_unready(temp_sched.cptr());
    (void)sched::client::unbind_role_node(handoff.sched_admin_ep.cptr(), temp_cpu, temp_role);
    (void)kproto::tcb::unbind_sched_node(vmm_proc.tcb.cptr());
    temp_sched.reset();
    vmm_proc.tcb.reset();
    vmm_proc.vspace.reset();
    vmm_proc.cspace.reset();

    if (!st_res.is_ok() || !unready_ok) {
        log_warn("vmm did not become ready");
        return;
    }

    // Hand over CAP_INITRD as an immutable, RAM-pinned VMO and delete init's raw slot.
    auto reg_res = vmm::client::register_initrd_vmo(
        g_p2.vmm_admin_ep.cptr(),
        boot_env::initrd_cap(),
        handoff.boot_info->initrd_offset,
        handoff.boot_info->initrd_size);
    if (!reg_res.is_ok()) {
        log_warn("Failed to register InitRD immutable VMO in vmm");
        return;
    }
    g_p2.initrd_vmo_id = reg_res.value().vmo_id;
    g_p2.initrd_frame_size = reg_res.value().frame_size_bytes;
    g_p2.initrd_data_offset = reg_res.value().data_offset;
    g_p2.initrd_data_size = reg_res.value().data_size;
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::initrd_cap());
    if (kproto::cnode::identify(sys::CPTR_ROOT, boot_env::initrd_cap()).is_ok()) {
        log_warn("CAP_INITRD slot remained occupied after delete");
    }

    g_p2.vmm_ready = true;
    log_service_event("Ready", "vmm (InitRd VMO registered & raw slot purged)");
}

[[nodiscard]] bool resolve_cap_token(const Phase1Handoff& handoff,
                                     const BootServiceEntry& entry,
                                     std::size_t entry_idx,
                                     const CapSpec& spec,
                                     sys::CPtr child_mem_alloc_ep,
                                     sys::CPtr child_vm_ep,
                                     std::size_t& out_cap_count) noexcept {
    if (out_cap_count >= MAX_CHILD_CAPS) {
        return false;
    }
    const char* tok = spec.src_token;
    const CapRights ep_client = CapRights::for_endpoint(
        SlotRights::DUPLICATE, CommRights::GRANT | CommRights::GRANT_REPLY);
    const auto caller_id = static_cast<std::uint32_t>(entry_idx + 1);

    auto add_minted = [&](sys::CPtr src, CapRights rights, std::uint64_t badge) noexcept -> bool {
        rt::OwnedCPtr minted{};
        if (!mint_ep(src, rights, badge, minted)) {
            return false;
        }
        const sys::CPtr cptr = minted.cptr();
        g_p2.minted_caps[out_cap_count] = std::move(minted);
        g_p2.child_caps[out_cap_count] = {spec.dest_name, cptr, rights, 0};
        ++out_cap_count;
        return true;
    };

    auto add_borrowed = [&](sys::CPtr src, CapRights rights) noexcept -> bool {
        if (src.is_null()) {
            return false;
        }
        g_p2.child_caps[out_cap_count] = {spec.dest_name, src, rights, 0};
        ++out_cap_count;
        return true;
    };

    if (streq(tok, "sched/ux_ctrl") || streq(tok, "sched/osman")) {
        return add_minted(handoff.sched_admin_ep.cptr(), ep_client, sched::badge::PERM_OSMAN);
    }
    if (streq(tok, "sched/query")) {
        return add_minted(handoff.sched_admin_ep.cptr(), ep_client, sched::badge::PERM_QUERY);
    }
    if (streq(tok, "sched/admin")) {
        return add_borrowed(handoff.sched_admin_ep.cptr(), ep_client);
    }
    if (streq(tok, "memman/admin") || streq(tok, "svc/memman")) {
        return add_minted(handoff.memman_admin_ep.cptr(), ep_client, memman::badge::PERM_ADMIN_ALL);
    }
    if (streq(tok, "memman/readonly") || streq(tok, "memman/query")) {
        return add_minted(handoff.memman_admin_ep.cptr(), ep_client, memman::badge::PERM_QUERY_STATS);
    }
    if (streq(tok, "memman/alloc") || streq(tok, "memman/self_alloc")) {
        return add_borrowed(child_mem_alloc_ep, memman::DOMAIN_ALLOC_EP_CLIENT_RIGHTS);
    }
    if (streq(tok, "hwman/devman")) {
        return add_minted(
            handoff.hwman_admin_ep.cptr(),
            ep_client,
            hwman::badge::make_badge(static_cast<std::uint32_t>(hwman::badge::PERM_DEVMAN), caller_id));
    }
    if (streq(tok, "hwman/osman")) {
        return add_minted(
            handoff.hwman_admin_ep.cptr(),
            ep_client,
            hwman::badge::make_badge(static_cast<std::uint32_t>(hwman::badge::PERM_OSMAN), caller_id));
    }
    if (streq(tok, "hwman/readonly")) {
        return add_minted(
            handoff.hwman_admin_ep.cptr(),
            ep_client,
            hwman::badge::make_badge(static_cast<std::uint32_t>(hwman::badge::PERM_READONLY), caller_id));
    }
    if (streq(tok, "hwman/admin")) {
        return add_minted(
            handoff.hwman_admin_ep.cptr(),
            ep_client,
            hwman::badge::make_badge(static_cast<std::uint32_t>(hwman::badge::PERM_ADMIN_ALL), caller_id));
    }
    if (streq(tok, "svc/hwman")) {
        std::uint64_t perms = hwman::badge::PERM_READONLY;
        if (streq(entry.name, "devman")) {
            perms = hwman::badge::PERM_DEVMAN;
        } else if (streq(entry.name, "osman")) {
            perms = hwman::badge::PERM_OSMAN;
        }
        return add_minted(
            handoff.hwman_admin_ep.cptr(),
            ep_client,
            hwman::badge::make_badge(static_cast<std::uint32_t>(perms), caller_id));
    }
    if (streq(tok, "svc/vmm") || streq(tok, "vmm/domain")) {
        return add_borrowed(child_vm_ep, vmm::DOMAIN_VM_EP_CLIENT_RIGHTS);
    }
    if (streq(tok, "vmm/admin")) {
        return g_p2.vmm_ready &&
               add_minted(g_p2.vmm_admin_ep.cptr(), ep_client, vmm::badge::PERM_ADMIN_ALL);
    }
    if (streq(tok, "vmm/readonly")) {
        return g_p2.vmm_ready &&
               add_minted(g_p2.vmm_admin_ep.cptr(), ep_client, vmm::badge::PERM_QUERY_STATS);
    }
    if (streq(tok, "vmo/initrd")) {
        return g_p2.vmm_ready &&
               add_minted(g_p2.vmm_admin_ep.cptr(), ep_client, vmm::badge::PERM_GRANT_INITRD_VIEW);
    }

    const sys::CPtr reg_ep = registry_find(tok);
    if (reg_ep.is_valid()) {
        return add_borrowed(reg_ep, ep_client);
    }
    return false;
}

void launch_generic_service(const Phase1Handoff& handoff,
                            const BootServiceEntry& entry,
                            const loader::TarFile& elf,
                            std::size_t entry_idx) noexcept {
    std::memset(&g_p2.child_manifest, 0, sizeof(g_p2.child_manifest));
    const bool has_mf = loader::parse_manifest(elf.data, elf.size, g_p2.child_manifest);
    const std::uint64_t spawn_bytes = estimate_spawn_ram(elf.data, elf.size, has_mf ? &g_p2.child_manifest : nullptr);
    if (!g_p2.host_ram.ensure_bytes(spawn_bytes)) {
        log_warn("Insufficient host RAM to spawn service");
        return;
    }

    bool needs_mem_dom = (entry.mem_quota > 0);
    bool needs_vmm_dom = false;
    bool needs_initrd_view = false;
    for (std::uint32_t i = 0; i < entry.cap_count; ++i) {
        const char* tok = entry.caps[i].src_token;
        if (streq(tok, "memman/alloc") || streq(tok, "memman/self_alloc")) {
            needs_mem_dom = true;
        } else if (streq(tok, "svc/vmm") || streq(tok, "vmm/domain")) {
            needs_mem_dom = true;
            if (g_p2.vmm_ready) {
                needs_vmm_dom = true;
            }
        } else if (streq(tok, "vmo/initrd")) {
            needs_mem_dom = true;
            if (g_p2.vmm_ready) {
                needs_vmm_dom = true;
                needs_initrd_view = true;
            }
        }
    }

    memman::client::CreatedDomain child_mem_dom{};
    if (needs_mem_dom) {
        const std::uint64_t quota = (entry.mem_quota != 0) ? entry.mem_quota : DEFAULT_SERVICE_QUOTA_BYTES;
        auto mem_res = memman::client::create_domain(handoff.memman_admin_ep.cptr(), quota);
        if (!mem_res.is_ok()) {
            log_warn("Failed to create memman domain for service");
            return;
        }
        child_mem_dom = std::move(mem_res.value());
    }

    vmm::client::CreatedDomain child_vmm_dom{};
    rt::OwnedCPtr child_vspace{};
    std::size_t argc = 0;

    if (needs_vmm_dom) {
        auto vd_res = vmm::client::create_domain(g_p2.vmm_admin_ep.cptr(), child_mem_dom.alloc_ep.cptr());
        if (!vd_res.is_ok()) {
            log_warn("Failed to create vmm domain for service");
            return;
        }
        child_vmm_dom = std::move(vd_res.value());

        if (!g_p2.host_ram.retype(CapType::VSpace, 4, child_vspace)) {
            log_warn("Failed to allocate child VSpace");
            return;
        }
        auto adopt_res = vmm::client::adopt_vspace(
            g_p2.vmm_admin_ep.cptr(), child_vmm_dom.domain_id, child_vspace.cptr());
        if (!adopt_res.is_ok()) {
            log_warn("Failed to adopt child VSpace into vmm");
            return;
        }
        format_hex_arg(g_p2.arg_bufs[argc], args::VMM_SELF_VSPACE, adopt_res.value());
        g_p2.arg_ptrs[argc] = g_p2.arg_bufs[argc];
        ++argc;
    }

    if (needs_initrd_view) {
        auto view_res = vmm::client::grant_vmo_view(
            g_p2.vmm_admin_ep.cptr(),
            g_p2.initrd_vmo_id,
            child_vmm_dom.domain_id,
            0,
            g_p2.initrd_frame_size,
            vmm::VmoRights::READ);
        if (!view_res.is_ok()) {
            log_warn("Failed to grant InitRd VMO view to service");
            return;
        }
        format_hex_arg(g_p2.arg_bufs[argc], args::INITRD_VIEW, view_res.value());
        g_p2.arg_ptrs[argc] = g_p2.arg_bufs[argc];
        ++argc;
        format_hex_arg(g_p2.arg_bufs[argc], args::INITRD_OFFSET, g_p2.initrd_data_offset);
        g_p2.arg_ptrs[argc] = g_p2.arg_bufs[argc];
        ++argc;
        format_hex_arg(g_p2.arg_bufs[argc], args::INITRD_SIZE, g_p2.initrd_data_size);
        g_p2.arg_ptrs[argc] = g_p2.arg_bufs[argc];
        ++argc;
        format_hex_arg(g_p2.arg_bufs[argc], args::INITRD_FRAME_SIZE, g_p2.initrd_frame_size);
        g_p2.arg_ptrs[argc] = g_p2.arg_bufs[argc];
        ++argc;
    }

    for (auto& m : g_p2.minted_caps) {
        m.reset();
    }
    std::size_t cap_count = 0;
    for (std::uint32_t i = 0; i < entry.cap_count; ++i) {
        if (!resolve_cap_token(
                handoff,
                entry,
                entry_idx,
                entry.caps[i],
                child_mem_dom.alloc_ep.cptr(),
                child_vmm_dom.vm_ep.cptr(),
                cap_count)) {
            log_warn("Failed to resolve capability token in boot.cfg");
            for (auto& m : g_p2.minted_caps) {
                m.reset();
            }
            return;
        }
    }

    rt::OwnedCPtr child_ready_send{};
    const std::uint64_t expected_badge = static_cast<std::uint64_t>(entry_idx) + 1ULL;
    if (entry.ready_sync) {
        auto rslot = rt::RootCSpace::alloc();
        const CapRights ready_src_rights = CapRights::for_endpoint(
            SlotRights::DUPLICATE, CommRights::GRANT | CommRights::GRANT_REPLY);
        const CapRights ready_child_rights = CapRights::for_endpoint(
            SlotRights::NONE, CommRights::GRANT | CommRights::GRANT_REPLY);
        if (!rslot.is_ok() ||
            !kproto::ipc::create_send_endpoint(
                 g_p2.ready_recv_ep.cptr(), rslot.value().cptr(), ready_src_rights, expected_badge)
                 .is_ok()) {
            log_warn("Failed to create ready_sync endpoint");
            for (auto& m : g_p2.minted_caps) {
                m.reset();
            }
            return;
        }
        child_ready_send = std::move(rslot.value());
        g_p2.child_caps[cap_count] = {
            init_caps::READY_EP, child_ready_send.cptr(), ready_child_rights, 0};
        ++cap_count;
    }

    loader::SpawnConfig cfg{};
    cfg.ram = g_p2.host_ram.current_ram.cptr();
    cfg.self_vspace = boot_env::self_vspace();
    cfg.existing_vspace = child_vspace.cptr();
    cfg.staging_vaddr = SPAWN_STAGING_BASE_VADDR + (static_cast<std::uint64_t>(entry_idx) * 0x001000000000ULL);
    cfg.caps = g_p2.child_caps;
    cfg.cap_count = cap_count;
    cfg.argv = (argc > 0) ? g_p2.arg_ptrs : nullptr;
    cfg.argc = argc;
    cfg.grant_self_cnode = true;
    cfg.grant_self_tcb = true;
    cfg.grant_self_vspace = !needs_vmm_dom;

    auto proc_res = loader::spawn_process(cfg, elf.data, elf.size);
    for (auto& m : g_p2.minted_caps) {
        m.reset();
    }
    child_ready_send.reset();
    child_vspace.reset();
    child_mem_dom.alloc_ep.reset();
    child_vmm_dom.vm_ep.reset();

    if (!proc_res.is_ok()) {
        log_warn_err("Failed to spawn service from boot.cfg", proc_res.error());
        log_service_event("Failed service", entry.name);
        return;
    }
    loader::SpawnedProcess proc = std::move(proc_res.value());

    rt::OwnedCPtr child_sched{};
    if (!g_p2.host_ram.retype(CapType::SchedNode, 0, child_sched) ||
        !kproto::tcb::bind_sched_node(proc.tcb.cptr(), child_sched.cptr()).is_ok()) {
        log_warn("Failed to bind SchedNode for service");
        return;
    }

    rt::OwnedCPtr pub_ep{};
    if (entry.sched_role == SchedRoleSpec::None) {
        std::uint32_t temp_cpu = 0;
        sched::Role temp_role = sched::Role::Workload;
        if (!pick_temp_sched_slot(handoff, temp_cpu, temp_role) ||
            !sched::client::bind_role_node(
                 handoff.sched_admin_ep.cptr(), temp_cpu, temp_role, child_sched.cptr(), 0)
                 .is_ok()) {
            log_warn("Failed to bind temporary sched slot for passive service");
            return;
        }
        if (entry.ready_sync) {
            if (!wait_for_ready(expected_badge, pub_ep)) {
                log_warn("Passive service reported failure during ready_sync");
            }
        }
        (void)wait_node_unready(child_sched.cptr());
        (void)sched::client::unbind_role_node(handoff.sched_admin_ep.cptr(), temp_cpu, temp_role);
        (void)kproto::tcb::unbind_sched_node(proc.tcb.cptr());
        child_sched.reset();
    } else {
        std::uint32_t perm_cpu = 0;
        sched::Role perm_role = sched::Role::Workload;
        bool defer_bsp_host = false;
        if (!pick_perm_sched_slot(handoff, entry.sched_role, perm_cpu, perm_role, defer_bsp_host)) {
            log_warn("No sched role slot available for service");
            return;
        }
        if (defer_bsp_host) {
            if (entry.ready_sync) {
                std::uint32_t temp_cpu = 0;
                sched::Role temp_role = sched::Role::Workload;
                if (!pick_temp_sched_slot(handoff, temp_cpu, temp_role) ||
                    !sched::client::bind_role_node(
                         handoff.sched_admin_ep.cptr(), temp_cpu, temp_role, child_sched.cptr(), 0)
                         .is_ok()) {
                    log_warn("Failed to temporarily run deferred HostCore service");
                    return;
                }
                if (!wait_for_ready(expected_badge, pub_ep)) {
                    log_warn("Deferred HostCore service failed ready_sync");
                }
                (void)sched::client::unbind_role_node(
                    handoff.sched_admin_ep.cptr(), temp_cpu, temp_role);
            }
            g_p2.deferred_bsp_host_sched = std::move(child_sched);
        } else {
            if (!sched::client::bind_role_node(
                     handoff.sched_admin_ep.cptr(), perm_cpu, perm_role, child_sched.cptr(), 0)
                     .is_ok()) {
                log_warn("Failed to bind permanent sched role for service");
                return;
            }
            g_p2.role_occupied[perm_cpu][static_cast<std::size_t>(perm_role)] = true;
            if (entry.ready_sync) {
                if (!wait_for_ready(expected_badge, pub_ep)) {
                    log_warn("Active service failed ready_sync");
                }
            }
            child_sched.reset();
        }
    }

    if (pub_ep.is_valid()) {
        char svc_key[MAX_NAME_LEN]{};
        format_svc_name(svc_key, entry.name);
        registry_put(svc_key, pub_ep.cptr());
        if (has_mf) {
            for (const auto& prov : g_p2.child_manifest.provides) {
                if (prov[0] != '\0') {
                    registry_put(prov, pub_ep.cptr());
                }
            }
        }
        pub_ep.reset();
    }

    proc.tcb.reset();
    proc.vspace.reset();
    proc.cspace.reset();
    log_service_event("Started", entry.name);
}

} // namespace

void run_phase2(Phase1Handoff& handoff) noexcept {
    g_p2.role_occupied[handoff.bsp_cpu_id][static_cast<std::size_t>(sched::Role::HostCore)] = true;

    // 1. Create memman host foundation domain and initial RAM chunk cursor.
    auto host_dom_res = memman::client::create_domain(
        handoff.memman_admin_ep.cptr(), HOST_DOMAIN_QUOTA_BYTES);
    if (!host_dom_res.is_ok()) {
        log_warn("Failed to create host foundation domain in memman");
        return;
    }
    g_p2.host_ram.alloc_ep = std::move(host_dom_res.value().alloc_ep);
    if (!g_p2.host_ram.ensure_bytes(memman::CHUNK_SIZE_BYTES)) {
        log_warn("Failed to allocate initial host RAM chunk");
        return;
    }

    // 2. Bring all AP cores online via sched.
    start_all_aps(handoff);

    // 3. Allocate shared ready_sync RecvEndpoint.
    if (!g_p2.host_ram.retype(CapType::RecvEndpoint, 0, g_p2.ready_recv_ep)) {
        log_warn("Failed to allocate ready_sync RecvEndpoint");
    }

    // 4. Locate and parse boot.cfg in InitRD.
    loader::TarFile cfg_file = loader::tar_find_file(handoff.initrd_ptr, handoff.initrd_size, "boot.cfg");
    if (!cfg_file.data) {
        cfg_file = loader::tar_find_file(handoff.initrd_ptr, handoff.initrd_size, "./boot.cfg");
    }
    if (!cfg_file.data) {
        log_warn("boot.cfg not found in InitRD; proceeding to teardown");
    } else {
        BootCfgParseError parse_err{};
        if (!parse_boot_cfg(
                 reinterpret_cast<const char*>(cfg_file.data),
                 cfg_file.size,
                 g_p2.boot_cfg,
                 &parse_err)) {
            log_warn(parse_err.reason ? parse_err.reason : "boot.cfg parse error");
        } else {
            for (std::size_t i = 0; i < g_p2.boot_cfg.service_count; ++i) {
                const BootServiceEntry& entry = g_p2.boot_cfg.services[i];
                const loader::TarFile elf =
                    find_elf_in_initrd(handoff.initrd_ptr, handoff.initrd_size, entry.binary);
                if (!elf.data) {
                    log_service_event("Missing ELF", entry.binary);
                    continue;
                }
                if (streq(entry.name, "vmm") && !g_p2.vmm_ready) {
                    bootstrap_vmm(handoff, entry, elf, i);
                } else {
                    launch_generic_service(handoff, entry, elf, i);
                }
            }
        }
    }

    // 5. Release all remaining management and registry capabilities before retiring.
    for (auto& reg : g_p2.registry) {
        reg.ep.reset();
        reg.valid = false;
    }
    g_p2.ready_recv_ep.reset();
    g_p2.vmm_admin_ep.reset();
    handoff.hwman_admin_ep.reset();
    handoff.memman_admin_ep.reset();
    g_p2.host_ram.reset();
    if (kproto::cnode::identify(sys::CPTR_ROOT, boot_env::initrd_cap()).is_ok()) {
        (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::initrd_cap());
    }

    log_str("[init] Cold boot complete. Unbinding HostCore and retiring.\n\r");

    // 6. Final sched handoff: transfer HostCore to deferred service or unbind self.
    if (g_p2.deferred_bsp_host_sched.is_valid()) {
        (void)sched::client::bind_role_node(
            handoff.sched_admin_ep.cptr(),
            handoff.bsp_cpu_id,
            sched::Role::HostCore,
            g_p2.deferred_bsp_host_sched.cptr(),
            0);
        g_p2.deferred_bsp_host_sched.reset();
    } else {
        (void)sched::client::unbind_role_node(
            handoff.sched_admin_ep.cptr(), handoff.bsp_cpu_id, sched::Role::HostCore);
    }
    handoff.sched_admin_ep.reset();
}

} // namespace oz::init
