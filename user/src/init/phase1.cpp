#include "phase1.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/boot_env/boot_env.hpp>
#include <oz/hwman/protocol.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/cpu.hpp>
#include <oz/kproto/ipc.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/sched.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/loader/loader.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/rt/heap.hpp>
#include <oz/rt/root_cspace.hpp>
#include <oz/sched/protocol.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::init {
namespace {

constexpr std::uint64_t INITRD_VADDR = 0x500000000000ULL;
constexpr std::uint64_t STAGING_MEMMAN_VADDR = 0x550000000000ULL;
constexpr std::uint64_t STAGING_HWMAN_VADDR = 0x551000000000ULL;
constexpr std::uint64_t STAGING_SCHED_VADDR = 0x552000000000ULL;

constexpr std::uint64_t PAGE_SIZE = 4096ULL;
constexpr std::uint64_t BOOTSTRAP_RAM_PAGES = 1024ULL; // 4 MiB per Tier-1 server
constexpr std::uint64_t BOOT_OBJ_RAM_PAGES = 512ULL;   // 2 MiB for EPs/CNodes/TCBs/SchedNodes
constexpr std::size_t PREWARM_HEAP_BYTES = 60000;
constexpr std::uint32_t MAX_PARK_TRIES = 16;

constexpr std::uint8_t RAM_CNODE_BITS = 6;
constexpr std::uint8_t CPU_CNODE_BITS = 6;
constexpr std::uint32_t CNODE_CAPACITY_6 = 1U << RAM_CNODE_BITS;

// Static .bss staging to stay well inside the kernel's 8 KiB initial root-task stack.
loader::InitialCap g_init_caps[16]{};

void log_str(const char* s) noexcept {
    (void)kproto::cnode::write_str(sys::CPTR_ROOT, s);
}

void log_err(const char* s) noexcept {
    log_str("[init][FATAL] ");
    log_str(s);
    log_str("\n\r");
}

[[nodiscard]] loader::TarFile find_tier1_elf(const std::uint8_t* initrd_ptr,
                                               std::size_t initrd_size,
                                               const char* name,
                                               const char* bin_name) noexcept {
    loader::TarFile f = loader::tar_find_file(initrd_ptr, initrd_size, name);
    if (f.data != nullptr) {
        return f;
    }
    return loader::tar_find_file(initrd_ptr, initrd_size, bin_name);
}

[[nodiscard]] bool slice_from_root_ram(std::uint64_t pages, rt::OwnedCPtr& out) noexcept {
    auto slot = rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    rt::OwnedCPtr cap = std::move(slot.value());
    if (!kproto::ram::slice(boot_env::ram_cap(), cap.cptr(), pages).is_ok()) {
        return false;
    }
    out = std::move(cap);
    return true;
}

[[nodiscard]] bool retype_from(sys::CPtr ram,
                               CapType type,
                               std::uint64_t arg,
                               rt::OwnedCPtr& out) noexcept {
    auto slot = rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    rt::OwnedCPtr cap = std::move(slot.value());
    if (!kproto::ram::retype(ram, type, arg, cap.cptr()).is_ok()) {
        return false;
    }
    out = std::move(cap);
    return true;
}

[[nodiscard]] bool create_admin_ep(sys::CPtr recv_ep,
                                   CapRights rights,
                                   std::uint64_t badge,
                                   rt::OwnedCPtr& out) noexcept {
    auto slot = rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    rt::OwnedCPtr cap = std::move(slot.value());
    if (!kproto::ipc::create_send_endpoint(recv_ep, cap.cptr(), rights, badge).is_ok()) {
        return false;
    }
    out = std::move(cap);
    return true;
}

[[nodiscard]] bool park_passive_server(const loader::SpawnedProcess& proc,
                                       sys::CPtr temp_sched) noexcept {
    if (!kproto::tcb::bind_sched_node(proc.tcb.cptr(), temp_sched).is_ok()) {
        return false;
    }
    bool parked = false;
    for (std::uint32_t i = 0; i < MAX_PARK_TRIES; ++i) {
        if (!kproto::sched::switch_to(boot_env::root_sched_node_cap(), temp_sched, 100000).is_ok()) {
            break;
        }
        auto st = kproto::sched::get_state(temp_sched);
        if (st.is_ok() && st.value().dispatch_state == SchedNodeDispatchState::Unready) {
            parked = true;
            break;
        }
    }
    (void)kproto::tcb::unbind_sched_node(proc.tcb.cptr());
    return parked;
}

[[nodiscard]] bool is_valid_cap(sys::CPtr cap, CapType expected_type) noexcept {
    auto id = kproto::cnode::identify(sys::CPTR_ROOT, cap);
    return id.is_ok() && static_cast<CapType>(id.value().type) == expected_type;
}

[[nodiscard]] bool is_slot_empty(sys::CPtr cap) noexcept {
    return !kproto::cnode::identify(sys::CPTR_ROOT, cap).is_ok();
}

void purge_root_caps(const BootInfo* boot_info) noexcept {
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::cpu_control_cap());
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::ram_cap());
    for (std::uint32_t i = 0; i < boot_info->ram_cap_count; ++i) {
        const std::uint32_t slot = boot_info->ram_cap_start + i;
        if (slot >= CAP_CPU_CONTROL) {
            break;
        }
        (void)kproto::cnode::delete_slot(
            sys::CPTR_ROOT, rt::RootCSpace::encode_root_slot(slot));
    }
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::device_control_cap());
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::root_ioport_cap());
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::root_ioport_high_cap());
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::framebuffer_cap());
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::boot_info_cap());
}

[[nodiscard]] bool verify_root_caps_purged(const BootInfo* boot_info) noexcept {
    bool clean = is_slot_empty(boot_env::cpu_control_cap()) &&
                 is_slot_empty(boot_env::ram_cap()) &&
                 is_slot_empty(boot_env::device_control_cap()) &&
                 is_slot_empty(boot_env::root_ioport_cap()) &&
                 is_slot_empty(boot_env::root_ioport_high_cap()) &&
                 is_slot_empty(boot_env::framebuffer_cap()) &&
                 is_slot_empty(boot_env::boot_info_cap()) &&
                 is_slot_empty(boot_env::root_sched_node_cap());
    for (std::uint32_t i = 0; clean && i < boot_info->ram_cap_count; ++i) {
        const std::uint32_t slot = boot_info->ram_cap_start + i;
        if (slot >= CAP_CPU_CONTROL) {
            break;
        }
        if (!is_slot_empty(rt::RootCSpace::encode_root_slot(slot))) {
            clean = false;
        }
    }
    return clean;
}

} // namespace

bool run_phase1(const BootInfo* boot_info, Phase1Handoff& out) noexcept {
    out = Phase1Handoff{};
    if (!boot_info || boot_info->initrd_size == 0) {
        log_err("BootInfo missing or initrd_size is zero");
        return false;
    }
    out.boot_info = boot_info;

    // 1. Map InitRD read-only (uses CAP_RAM for page tables before CAP_RAM is drained).
    const std::uint64_t total_initrd_bytes = boot_info->initrd_offset + boot_info->initrd_size;
    if (total_initrd_bytes < boot_info->initrd_size ||
        total_initrd_bytes > ~std::uint64_t{0} - (PAGE_SIZE - 1ULL)) {
        log_err("InitRD size overflow");
        return false;
    }
    const auto initrd_pages = static_cast<std::size_t>((total_initrd_bytes + PAGE_SIZE - 1ULL) / PAGE_SIZE);
    if (!boot_env::map_frame(
             INITRD_VADDR, boot_env::initrd_cap(), initrd_pages, MapFrameFlags::NONE)
             .is_ok()) {
        log_err("Failed to map InitRD");
        return false;
    }
    out.initrd_ptr = reinterpret_cast<const std::uint8_t*>(INITRD_VADDR + boot_info->initrd_offset);
    out.initrd_size = static_cast<std::size_t>(boot_info->initrd_size);

    // 2. Pre-warm malloc while CAP_RAM is still held so Phase 2 oz_loader calls never hit CAP_RAM.
    void* warm = malloc(PREWARM_HEAP_BYTES);
    if (!warm) {
        log_err("Failed to pre-warm malloc heap");
        return false;
    }
    static_cast<volatile std::uint8_t*>(warm)[0] = 0;
    __asm__ volatile("" ::"r"(warm) : "memory");
    free(warm);

    // 3. Locate Tier-1 server ELFs in InitRD.
    const loader::TarFile mem_elf = find_tier1_elf(out.initrd_ptr, out.initrd_size, "memman", "bin/memman");
    const loader::TarFile hw_elf = find_tier1_elf(out.initrd_ptr, out.initrd_size, "hwman", "bin/hwman");
    const loader::TarFile sched_elf = find_tier1_elf(out.initrd_ptr, out.initrd_size, "sched", "bin/sched");
    if (!mem_elf.data || !hw_elf.data || !sched_elf.data) {
        log_err("Missing memman, hwman, or sched ELF in InitRD");
        return false;
    }

    // 4. Slice isolated bootstrap RAMs and clean surplus_ram from CAP_RAM.
    rt::OwnedCPtr memman_ram{};
    rt::OwnedCPtr hwman_ram{};
    rt::OwnedCPtr sched_ram{};
    rt::OwnedCPtr boot_obj_ram{};
    rt::OwnedCPtr surplus_ram{};
    if (!slice_from_root_ram(BOOTSTRAP_RAM_PAGES, memman_ram) ||
        !slice_from_root_ram(BOOTSTRAP_RAM_PAGES, hwman_ram) ||
        !slice_from_root_ram(BOOTSTRAP_RAM_PAGES, sched_ram) ||
        !slice_from_root_ram(BOOT_OBJ_RAM_PAGES, boot_obj_ram) ||
        !slice_from_root_ram(0, surplus_ram)) {
        log_err("Failed to slice bootstrap RAM blocks from CAP_RAM");
        return false;
    }

    const std::uint8_t root_bits = rt::RootCSpace::root_size_bits();
    const CapRights cnode_lookup_rights = CapRights::for_cnode(
        SlotRights::DUPLICATE, CommRights::GRANT, ObjectRights::CNode::LOOKUP);

    // 5. Spawn and park Tier-1 memman (passive Call-Chain server).
    rt::OwnedCPtr mem_ctrl_recv{};
    rt::OwnedCPtr ram_cnode{};
    rt::OwnedCPtr temp_sched{};
    if (!retype_from(boot_obj_ram.cptr(), CapType::RecvEndpoint, 0, mem_ctrl_recv) ||
        !retype_from(boot_obj_ram.cptr(), CapType::CNode, RAM_CNODE_BITS, ram_cnode) ||
        !retype_from(boot_obj_ram.cptr(), CapType::SchedNode, 0, temp_sched)) {
        log_err("Failed to allocate memman bootstrap objects");
        return false;
    }
    const CapRights admin_ep_rights = CapRights::for_endpoint(
        SlotRights::DUPLICATE | SlotRights::REVOKE,
        CommRights::GRANT | CommRights::GRANT_REPLY);
    if (!create_admin_ep(
            mem_ctrl_recv.cptr(), admin_ep_rights, memman::badge::ADMIN_UNBADGED, out.memman_admin_ep)) {
        log_err("Failed to create memman admin endpoint");
        return false;
    }

    std::uint32_t ram_dst_idx = 0;
    for (std::uint32_t i = 0; i < boot_info->ram_cap_count && ram_dst_idx < CNODE_CAPACITY_6; ++i) {
        const std::uint32_t slot = boot_info->ram_cap_start + i;
        if (slot >= CAP_CPU_CONTROL) {
            break;
        }
        const sys::CPtr src = rt::RootCSpace::encode_root_slot(slot);
        if (!is_valid_cap(src, CapType::Ram)) {
            continue;
        }
        const sys::CPtr dst{compose_cptr(ram_cnode.cptr().raw, ram_dst_idx, RAM_CNODE_BITS, root_bits)};
        if (kproto::cnode::copy(sys::CPTR_ROOT, dst, src, memman::ROOT_RAM_REQUIRED_RIGHTS).is_ok()) {
            ++ram_dst_idx;
        }
    }

    std::size_t cap_count = 0;
    g_init_caps[cap_count++] = {
        memman::init_caps::CTRL_EP, mem_ctrl_recv.cptr(), memman::CTRL_EP_REQUIRED_RIGHTS, 0};
    g_init_caps[cap_count++] = {
        memman::init_caps::RAM_CNODE, ram_cnode.cptr(), cnode_lookup_rights, RAM_CNODE_BITS};
    g_init_caps[cap_count++] = {
        "memman/ram/0", surplus_ram.cptr(), memman::ROOT_RAM_REQUIRED_RIGHTS, 0};

    loader::SpawnConfig mem_cfg{};
    mem_cfg.ram = memman_ram.cptr();
    mem_cfg.self_vspace = boot_env::self_vspace();
    mem_cfg.staging_vaddr = STAGING_MEMMAN_VADDR;
    mem_cfg.caps = g_init_caps;
    mem_cfg.cap_count = cap_count;
    mem_cfg.grant_self_cnode = true;
    mem_cfg.grant_self_tcb = true;
    mem_cfg.grant_self_vspace = false;

    auto mem_proc_res = loader::spawn_process(mem_cfg, mem_elf.data, mem_elf.size);
    if (!mem_proc_res.is_ok() || !park_passive_server(mem_proc_res.value(), temp_sched.cptr())) {
        log_err("Failed to spawn or park Tier-1 memman");
        return false;
    }
    mem_proc_res.value().tcb.reset();
    mem_proc_res.value().vspace.reset();
    mem_proc_res.value().cspace.reset();
    mem_ctrl_recv.reset();
    ram_cnode.reset();
    surplus_ram.reset();
    memman_ram.reset();

    // 6. Create attenuated CpuCore CNodes for hwman and sched, retaining bsp_core for handoff.
    const auto cpu_cnt_res = kproto::cpu::get_cpu_count(boot_env::cpu_control_cap());
    if (!cpu_cnt_res.is_ok() || cpu_cnt_res.value().online_count == 0) {
        log_err("Failed to query online CPU count");
        return false;
    }
    out.cpu_count = cpu_cnt_res.value().online_count;
    if (out.cpu_count > sched::MAX_CPUS) {
        out.cpu_count = sched::MAX_CPUS;
    }
    out.bsp_cpu_id = cpu_cnt_res.value().bsp_cpu_id;

    rt::OwnedCPtr hw_cpu_cnode{};
    rt::OwnedCPtr sched_cpu_cnode{};
    rt::OwnedCPtr bsp_core{};
    if (!retype_from(boot_obj_ram.cptr(), CapType::CNode, CPU_CNODE_BITS, hw_cpu_cnode) ||
        !retype_from(boot_obj_ram.cptr(), CapType::CNode, CPU_CNODE_BITS, sched_cpu_cnode)) {
        log_err("Failed to allocate CpuCore CNodes");
        return false;
    }

    const CapRights sched_core_rights = CapRights::for_cpu_core(
        SlotRights::DUPLICATE,
        CommRights::GRANT,
        ObjectRights::CpuCore::READ_INFO | ObjectRights::CpuCore::BIND_BASE_SCHED);

    for (std::uint32_t c = 0; c < out.cpu_count; ++c) {
        auto core_slot = rt::RootCSpace::alloc();
        if (!core_slot.is_ok()) {
            log_err("Out of slots allocating CpuCore");
            return false;
        }
        rt::OwnedCPtr raw_core = std::move(core_slot.value());
        if (!kproto::cpu::create_core(boot_env::cpu_control_cap(), c, raw_core.cptr()).is_ok()) {
            log_err("Failed to create CpuCore cap");
            return false;
        }
        const sys::CPtr sched_dst{
            compose_cptr(sched_cpu_cnode.cptr().raw, c, CPU_CNODE_BITS, root_bits)};
        const sys::CPtr hw_dst{
            compose_cptr(hw_cpu_cnode.cptr().raw, c, CPU_CNODE_BITS, root_bits)};
        if (!kproto::cnode::copy(sys::CPTR_ROOT, sched_dst, raw_core.cptr(), sched_core_rights).is_ok() ||
            !kproto::cnode::copy(
                 sys::CPTR_ROOT, hw_dst, raw_core.cptr(), hwman::CPU_CORE_REQUIRED_RIGHTS)
                 .is_ok()) {
            log_err("Failed to populate CpuCore CNodes");
            return false;
        }
        if (c == out.bsp_cpu_id) {
            bsp_core = std::move(raw_core);
        }
    }
    if (!bsp_core.is_valid()) {
        log_err("BSP CpuCore capability missing");
        return false;
    }

    // 7. Spawn and park Tier-1 hwman (passive Call-Chain server).
    rt::OwnedCPtr hw_ctrl_recv{};
    if (!retype_from(boot_obj_ram.cptr(), CapType::RecvEndpoint, 0, hw_ctrl_recv) ||
        !create_admin_ep(
            hw_ctrl_recv.cptr(), admin_ep_rights, hwman::badge::ADMIN_UNBADGED, out.hwman_admin_ep)) {
        log_err("Failed to allocate hwman control endpoint");
        return false;
    }

    cap_count = 0;
    g_init_caps[cap_count++] = {
        hwman::init_caps::CTRL_EP, hw_ctrl_recv.cptr(), hwman::CTRL_EP_REQUIRED_RIGHTS, 0};
    g_init_caps[cap_count++] = {
        hwman::init_caps::DEVICE_CONTROL,
        boot_env::device_control_cap(),
        hwman::DEVICE_CONTROL_REQUIRED_RIGHTS,
        0};
    g_init_caps[cap_count++] = {
        hwman::init_caps::CPU_CNODE, hw_cpu_cnode.cptr(), cnode_lookup_rights, CPU_CNODE_BITS};
    if (is_valid_cap(boot_env::root_ioport_cap(), CapType::IOPort)) {
        g_init_caps[cap_count++] = {
            hwman::init_caps::IOPORT_LOW,
            boot_env::root_ioport_cap(),
            hwman::IOPORT_REQUIRED_RIGHTS,
            0};
    }
    if (is_valid_cap(boot_env::root_ioport_high_cap(), CapType::IOPort)) {
        g_init_caps[cap_count++] = {
            hwman::init_caps::IOPORT_HIGH,
            boot_env::root_ioport_high_cap(),
            hwman::IOPORT_REQUIRED_RIGHTS,
            0};
    }
    if (boot_info->fb_phys_addr != 0 && boot_info->fb_size != 0 &&
        is_valid_cap(boot_env::framebuffer_cap(), CapType::Frame)) {
        g_init_caps[cap_count++] = {
            hwman::init_caps::FRAMEBUFFER,
            boot_env::framebuffer_cap(),
            hwman::FB_REQUIRED_RIGHTS,
            hwman::pack_fb_dimensions(
                static_cast<std::uint16_t>(boot_info->fb_width),
                static_cast<std::uint16_t>(boot_info->fb_height))};
    }

    loader::SpawnConfig hw_cfg{};
    hw_cfg.ram = hwman_ram.cptr();
    hw_cfg.self_vspace = boot_env::self_vspace();
    hw_cfg.staging_vaddr = STAGING_HWMAN_VADDR;
    hw_cfg.caps = g_init_caps;
    hw_cfg.cap_count = cap_count;
    hw_cfg.grant_self_cnode = true;
    hw_cfg.grant_self_tcb = true;
    hw_cfg.grant_self_vspace = false;

    auto hw_proc_res = loader::spawn_process(hw_cfg, hw_elf.data, hw_elf.size);
    if (!hw_proc_res.is_ok() || !park_passive_server(hw_proc_res.value(), temp_sched.cptr())) {
        log_err("Failed to spawn or park Tier-1 hwman");
        return false;
    }
    hw_proc_res.value().tcb.reset();
    hw_proc_res.value().vspace.reset();
    hw_proc_res.value().cspace.reset();
    hw_ctrl_recv.reset();
    hw_cpu_cnode.reset();
    temp_sched.reset();
    hwman_ram.reset();

    // 8. Spawn Tier-1 sched (Issue 0152 / stest contract).
    rt::OwnedCPtr sched_ctrl_recv{};
    rt::OwnedCPtr bsp_doorbell{};
    rt::OwnedCPtr ctrl_worker_tcb{};
    rt::OwnedCPtr ctrl_worker_sched{};
    rt::OwnedCPtr sched_base{};
    if (!retype_from(boot_obj_ram.cptr(), CapType::RecvEndpoint, 0, sched_ctrl_recv) ||
        !retype_from(boot_obj_ram.cptr(), CapType::RecvNotification, 0, bsp_doorbell) ||
        !retype_from(boot_obj_ram.cptr(), CapType::TCB, 0, ctrl_worker_tcb) ||
        !retype_from(boot_obj_ram.cptr(), CapType::SchedNode, 0, ctrl_worker_sched) ||
        !retype_from(boot_obj_ram.cptr(), CapType::SchedNode, 0, sched_base)) {
        log_err("Failed to allocate sched bootstrap objects");
        return false;
    }
    if (!create_admin_ep(
            sched_ctrl_recv.cptr(), admin_ep_rights, sched::badge::ADMIN_UNBADGED, out.sched_admin_ep)) {
        log_err("Failed to create sched admin endpoint");
        return false;
    }

    cap_count = 0;
    g_init_caps[cap_count++] = {
        sched::init_caps::CTRL_EP,
        sched_ctrl_recv.cptr(),
        CapRights::for_recv_endpoint(
            SlotRights::NONE, CommRights::GRANT_REPLY, ObjectRights::RecvEndpoint::RECV),
        0};
    g_init_caps[cap_count++] = {
        sched::init_caps::ROOT_SCHED,
        sched_base.cptr(),
        CapRights::for_sched_node(
            SlotRights::DUPLICATE,
            CommRights::GRANT,
            ObjectRights::SchedNode::USE | ObjectRights::SchedNode::READ_STATE),
        0};
    g_init_caps[cap_count++] = {
        sched::init_caps::BSP_DOORBELL,
        bsp_doorbell.cptr(),
        CapRights::for_recv_notification(
            SlotRights::DUPLICATE,
            CommRights::GRANT,
            ObjectRights::RecvNotification::WAIT | ObjectRights::RecvNotification::CREATE_SEND),
        0};
    g_init_caps[cap_count++] = {
        sched::init_caps::CTRL_WORKER_TCB,
        ctrl_worker_tcb.cptr(),
        CapRights::for_tcb(
            SlotRights::DUPLICATE,
            CommRights::GRANT,
            ObjectRights::Tcb::CONFIGURE | ObjectRights::Tcb::SET_CONTEXT |
                ObjectRights::Tcb::BIND_SCHED_NODE),
        0};
    g_init_caps[cap_count++] = {
        sched::init_caps::CTRL_WORKER_SCHED,
        ctrl_worker_sched.cptr(),
        CapRights::for_sched_node(
            SlotRights::DUPLICATE,
            CommRights::GRANT,
            ObjectRights::SchedNode::USE | ObjectRights::SchedNode::READ_STATE),
        0};
    g_init_caps[cap_count++] = {
        sched::init_caps::INIT_HOST_SCHED,
        boot_env::root_sched_node_cap(),
        CapRights::for_sched_node(
            SlotRights::DUPLICATE | SlotRights::REVOKE,
            CommRights::GRANT,
            ObjectRights::SchedNode::USE | ObjectRights::SchedNode::BIND_NOTIF |
                ObjectRights::SchedNode::READ_STATE),
        0};
    g_init_caps[cap_count++] = {
        sched::init_caps::CPU_CNODE, sched_cpu_cnode.cptr(), cnode_lookup_rights, CPU_CNODE_BITS};

    loader::SpawnConfig sched_cfg{};
    sched_cfg.ram = sched_ram.cptr();
    sched_cfg.self_vspace = boot_env::self_vspace();
    sched_cfg.staging_vaddr = STAGING_SCHED_VADDR;
    sched_cfg.caps = g_init_caps;
    sched_cfg.cap_count = cap_count;
    sched_cfg.grant_self_cnode = true;
    sched_cfg.grant_self_tcb = true;
    sched_cfg.grant_self_vspace = true;

    auto sched_proc_res = loader::spawn_process(sched_cfg, sched_elf.data, sched_elf.size);
    if (!sched_proc_res.is_ok()) {
        log_err("Failed to spawn Tier-1 sched");
        return false;
    }
    if (!kproto::tcb::bind_sched_node(sched_proc_res.value().tcb.cptr(), sched_base.cptr()).is_ok()) {
        log_err("Failed to bind sched TCB to BSP base SchedNode");
        return false;
    }

    sched_ctrl_recv.reset();
    bsp_doorbell.reset();
    ctrl_worker_tcb.reset();
    ctrl_worker_sched.reset();
    sched_cpu_cnode.reset();
    sched_ram.reset();
    boot_obj_ram.reset();
    sched_proc_res.value().cspace.reset();
    sched_proc_res.value().vspace.reset();

    // 9. Purge all transferred root capabilities BEFORE switching into Phase 2.
    purge_root_caps(boot_info);

    // 10. Rebind-and-Switch: CPU 0 runs sched, which immediately dispatches init Phase 2 on HostCore.
    const auto handoff_res = kproto::cpu::bind_base_sched(bsp_core.cptr(), sched_base.cptr());

    // Phase 2 begins here as a normal task under sched.
    bsp_core.reset();
    sched_base.reset();
    sched_proc_res.value().tcb.reset();
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, boot_env::root_sched_node_cap());

    if (!handoff_res.is_ok()) {
        log_err("CpuCoreOp::BindBaseSched failed");
        return false;
    }
    if (!verify_root_caps_purged(boot_info)) {
        log_err("Root capability purge verification failed");
        return false;
    }

    log_str("[init] Phase 1 -> Phase 2 handoff complete; all root caps purged.\n\r");
    return true;
}

} // namespace oz::init
