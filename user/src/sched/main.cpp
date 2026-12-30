#include "control.hpp"
#include "dispatcher.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/cpu.hpp>
#include <oz/kproto/notif.hpp>
#include <oz/kproto/sched.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/proc_env/proc_env.hpp>
#include <oz/rt/root_cspace.hpp>
#include <oz/sched/protocol.hpp>
#include <cstddef>
#include <cstdint>

OZ_PROC_CNODE_AND_MANIFEST(10, (oz::proc_env::Manifest{
    .initial_heap_size = 0,
    .magic = oz::proc_env::Manifest::MAGIC,
    .version = oz::proc_env::Manifest::VERSION,
    .stack_size = 16384,
    .root_cnode_size_bits = 10,
    .heap_policy = oz::proc_env::HeapPolicy::None,
    .reserved = {},
    .provides = {"svc/sched"},
    .required = {
        "sched/ctrl_ep",
        "sched/root_sched",
        "sched/bsp_doorbell",
        "sched/ctrl_worker_tcb",
        "sched/ctrl_worker_sched",
    },
}));

namespace {

alignas(16) std::uint8_t g_ctrl_worker_stack[oz::sched::CTRL_WORKER_STACK_SIZE]{};

void log_fatal(const char* msg) noexcept {
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, "[sched][FATAL] ");
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, msg);
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, "\n\r");
}

[[noreturn]] void fatal_spin(const char* msg) noexcept {
    log_fatal(msg);
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}

void format_cpu_cap_name(std::uint32_t idx, char (&out)[32]) noexcept {
    const char* prefix = oz::sched::init_caps::CPU_CORE_PREFIX;
    std::size_t pos = 0;
    while (prefix[pos] != '\0' && pos < sizeof(out) - 1) {
        out[pos] = prefix[pos];
        ++pos;
    }

    char digits[12]{};
    std::size_t dlen = 0;
    if (idx == 0) {
        digits[dlen++] = '0';
    } else {
        std::uint32_t val = idx;
        while (val > 0 && dlen < sizeof(digits)) {
            digits[dlen++] = static_cast<char>('0' + (val % 10));
            val /= 10;
        }
    }
    while (dlen > 0 && pos < sizeof(out) - 1) {
        out[pos++] = digits[--dlen];
    }
    out[pos] = '\0';
}

bool discover_cpu_cores(bool& out_found_bsp) noexcept {
    out_found_bsp = false;
    oz::sched::g_cpu_count = 0;
    oz::sched::g_bsp_cpu_id = 0;

    auto register_core = [&](oz::sys::CPtr core_cptr) noexcept {
        if (core_cptr.is_null()) {
            return;
        }
        auto info_res = oz::kproto::cpu::get_core_info(core_cptr);
        if (!info_res.is_ok()) {
            return;
        }
        const oz::kproto::cpu::CpuCoreInfo& info = info_res.value();
        if (info.cpu_id >= oz::sched::MAX_CPUS) {
            return;
        }
        oz::sched::CpuContext& ctx = oz::sched::g_cpus[info.cpu_id];
        if (!ctx.has_core_cap) {
            ++oz::sched::g_cpu_count;
        }
        ctx.cpu_core_cptr = core_cptr;
        ctx.has_core_cap = true;
        ctx.cpu_id = info.cpu_id;
        ctx.apic_id = info.apic_id;
        if (info.is_bsp()) {
            oz::sched::g_bsp_cpu_id = info.cpu_id;
            out_found_bsp = true;
        }
    };

    if (const auto* cpu_cnode_entry = oz::proc_env::find_entry(oz::sched::init_caps::CPU_CNODE)) {
        const std::uint8_t sub_depth =
            (cpu_cnode_entry->flags != 0) ? static_cast<std::uint8_t>(cpu_cnode_entry->flags) : 6;
        if (sub_depth < 1 || sub_depth > oz::MAX_CNODE_SIZE_BITS) {
            return false;
        }
        const oz::sys::CPtr cnode_cptr = oz::proc_env::find(oz::sched::init_caps::CPU_CNODE);
        const std::uint32_t max_slots =
            (sub_depth >= 6) ? oz::sched::MAX_CPUS : (std::uint32_t{1} << sub_depth);
        const std::uint8_t root_bits = oz::rt::RootCSpace::root_size_bits();
        for (std::uint32_t slot = 0; slot < max_slots; ++slot) {
            const oz::sys::CPtr core_cptr{
                oz::compose_cptr(cnode_cptr.raw, slot, sub_depth, root_bits)};
            register_core(core_cptr);
        }
    } else {
        for (std::uint32_t i = 0; i < oz::sched::MAX_CPUS; ++i) {
            char name[32]{};
            format_cpu_cap_name(i, name);
            const oz::sys::CPtr core_cptr = oz::proc_env::find(name);
            if (core_cptr.is_valid()) {
                register_core(core_cptr);
            }
        }
    }

    return oz::sched::g_cpu_count > 0;
}

} // namespace

extern "C" int oz_main(int /*argc*/, const char* const* /*argv*/) {
    const oz::sys::CPtr self_cnode = oz::proc_env::find(oz::proc_env::names::SELF_CNODE);
    const oz::sys::CPtr self_vspace = oz::proc_env::find(oz::proc_env::names::SELF_VSPACE);
    const oz::sys::CPtr ctrl_ep = oz::proc_env::find(oz::sched::init_caps::CTRL_EP);
    const oz::sys::CPtr root_sched = oz::proc_env::find(oz::sched::init_caps::ROOT_SCHED);
    const oz::sys::CPtr bsp_doorbell = oz::proc_env::find(oz::sched::init_caps::BSP_DOORBELL);
    const oz::sys::CPtr ctrl_worker_tcb = oz::proc_env::find(oz::sched::init_caps::CTRL_WORKER_TCB);
    const oz::sys::CPtr ctrl_worker_sched =
        oz::proc_env::find(oz::sched::init_caps::CTRL_WORKER_SCHED);
    const oz::sys::CPtr init_host_sched = oz::proc_env::find(oz::sched::init_caps::INIT_HOST_SCHED);

    if (self_cnode.is_null() || self_vspace.is_null() || ctrl_ep.is_null() ||
        root_sched.is_null() || bsp_doorbell.is_null() || ctrl_worker_tcb.is_null() ||
        ctrl_worker_sched.is_null()) {
        fatal_spin("missing required initial capabilities");
    }

    bool found_bsp = false;
    if (!discover_cpu_cores(found_bsp)) {
        fatal_spin("no CpuCore capabilities discovered");
    }
    if (!found_bsp) {
        oz::sched::g_bsp_cpu_id = 0;
        oz::sched::CpuContext& fallback_bsp = oz::sched::g_cpus[0];
        if (!fallback_bsp.has_core_cap) {
            fatal_spin("BSP CpuCore capability missing");
        }
    }

    const std::uint32_t bsp_id = oz::sched::g_bsp_cpu_id;
    oz::sched::CpuContext& bsp = oz::sched::g_cpus[bsp_id];

    // Create send capability for BSP doorbell notification.
    auto bsp_send_slot = oz::rt::RootCSpace::alloc();
    if (!bsp_send_slot.is_ok()) {
        fatal_spin("out of slots for BSP doorbell sender");
    }
    oz::rt::OwnedCPtr bsp_doorbell_send = std::move(bsp_send_slot.value());
    const oz::CapRights send_rights =
        oz::CapRights::for_send_notification(oz::SlotRights::DUPLICATE, oz::CommRights::GRANT);
    if (!oz::kproto::notif::create_send_notification(
             bsp_doorbell, bsp_doorbell_send.cptr(), send_rights)
             .is_ok()) {
        fatal_spin("failed to create BSP doorbell sender");
    }

    bsp.base_sched_cptr = root_sched;
    bsp.doorbell_recv_cptr = bsp_doorbell;
    bsp.doorbell_send_cptr = bsp_doorbell_send.release();
    bsp.started.store(true, std::impl::memory_order_release);

    // Initialize passive control IPC worker on static stack.
    oz::sched::set_ctrl_endpoint(ctrl_ep);
    const std::uint64_t worker_sp =
        reinterpret_cast<std::uint64_t>(&g_ctrl_worker_stack[oz::sched::CTRL_WORKER_STACK_SIZE]) - 8;
    if (!oz::kproto::tcb::set_cspace(ctrl_worker_tcb, self_cnode).is_ok() ||
        !oz::kproto::tcb::set_vspace(ctrl_worker_tcb, self_vspace).is_ok() ||
        !oz::kproto::tcb::set_context(
             ctrl_worker_tcb,
             reinterpret_cast<std::uint64_t>(&oz::sched::ctrl_worker_trampoline),
             worker_sp)
             .is_ok()) {
        fatal_spin("failed to configure ctrl_worker TCB");
    }

    if (!oz::kproto::tcb::bind_sched_node(ctrl_worker_tcb, ctrl_worker_sched).is_ok()) {
        fatal_spin("failed to bind bootstrap ctrl_worker_sched");
    }
    if (!oz::kproto::sched::switch_to(root_sched, ctrl_worker_sched, 50000).is_ok()) {
        fatal_spin("failed to bootstrap ctrl_worker");
    }
    auto worker_st = oz::kproto::sched::get_state(ctrl_worker_sched);
    if (!worker_st.is_ok() ||
        worker_st.value().dispatch_state != oz::SchedNodeDispatchState::Unready) {
        fatal_spin("ctrl_worker did not enter passive Recv state");
    }
    (void)oz::kproto::tcb::unbind_sched_node(ctrl_worker_tcb);
    (void)oz::rt::RootCSpace::delete_cptr(ctrl_worker_sched);

    // Pre-register init Phase 2's HostCore SchedNode when provided.
    if (init_host_sched.is_valid()) {
        if (!oz::kproto::sched::bind_notification(
                 init_host_sched, bsp.doorbell_send_cptr, oz::sched::DOORBELL_BIT_HOST_CORE)
                 .is_ok()) {
            fatal_spin("failed to bind doorbell on init_host_sched");
        }
        auto& host_slot = bsp.roles[static_cast<std::size_t>(oz::sched::Role::HostCore)];
        host_slot.time_limit_us.store(
            oz::sched::DEFAULT_HOST_CORE_LIMIT_US, std::impl::memory_order_relaxed);
        host_slot.published_cptr.store(init_host_sched.raw, std::impl::memory_order_release);
        host_slot.published_gen.fetch_add(1, std::impl::memory_order_release);
    }

    oz::sched::run_cpu_dispatch_loop(bsp_id);
}
