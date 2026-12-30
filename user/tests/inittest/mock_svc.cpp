#include "test_protocol.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/hwman/protocol.hpp>
#include <oz/init/protocol.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/ipc.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/loader/tar.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/proc_env/proc_env.hpp>
#include <oz/rt/root_cspace.hpp>
#include <oz/sched/protocol.hpp>
#include <oz/vmm/protocol.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

OZ_PROC_CNODE_AND_MANIFEST(12, (oz::proc_env::Manifest{
    .initial_heap_size = 0,
    .magic = oz::proc_env::Manifest::MAGIC,
    .version = oz::proc_env::Manifest::VERSION,
    .stack_size = 16384,
    .root_cnode_size_bits = 12,
    .heap_policy = oz::proc_env::HeapPolicy::None,
    .reserved = {},
    .provides = {},
    .required = {"init/ready_ep", "memman/alloc"},
}));

namespace {

constexpr std::uint64_t INITRD_MAP_VADDR = 0x200000000000ULL;

std::uint32_t g_role_tag = 0;
std::uint32_t g_check_mask = 0;
oz::rt::OwnedCPtr g_ep_ram{};
oz::rt::OwnedCPtr g_ctrl_recv{};

[[nodiscard]] std::uint32_t run_tier2_checks(int argc, const char* const* argv) noexcept {
    std::uint32_t mask = 0;
    const oz::sys::CPtr hwman_ep = oz::proc_env::find("svc/hwman");
    const oz::sys::CPtr vmm_ep = oz::proc_env::find("svc/vmm");
    const oz::sys::CPtr initrd_ep = oz::proc_env::find("vmo/initrd");

    if (hwman_ep.is_valid()) {
        if (oz::hwman::client::query_summary(hwman_ep).is_ok()) {
            mask |= oz::inittest::CHK_HWMAN_SUMMARY;
        }
        oz::hwman::AcquireFailureDetail det{};
        const auto pt = oz::hwman::client::acquire_group(
            hwman_ep, 0, oz::hwman::LeasePurpose::Passthrough, &det);
        if (!pt.is_ok() && pt.error() == oz::OzError::PermissionDenied) {
            mask |= oz::inittest::CHK_HWMAN_ATTEN;
        }
    }

    if (initrd_ep.is_valid()) {
        if (oz::vmm::client::query_initrd_info(initrd_ep).is_ok()) {
            mask |= oz::inittest::CHK_INITRD_INFO;
        }
    }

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

    if (vmm_ep.is_valid() && args_ok && frame_size > 0) {
        const auto rw_res = oz::vmm::client::map_vmo(
            vmm_ep, self_vs, INITRD_MAP_VADDR, view_id, 0, frame_size,
            oz::vmm::VmoRights::READ | oz::vmm::VmoRights::WRITE);
        if (!rw_res.is_ok() && rw_res.error() == oz::OzError::PermissionDenied) {
            mask |= oz::inittest::CHK_INITRD_RW_DENIED;
        }
        const auto ro_res = oz::vmm::client::map_vmo(
            vmm_ep, self_vs, INITRD_MAP_VADDR, view_id, 0, frame_size,
            oz::vmm::VmoRights::READ);
        if (ro_res.is_ok()) {
            mask |= oz::inittest::CHK_INITRD_RO_MAP;
            const auto* ptr = reinterpret_cast<const std::uint8_t*>(INITRD_MAP_VADDR + data_off);
            const oz::loader::TarFile cfg =
                oz::loader::tar_find_file(ptr, static_cast<std::size_t>(data_size), "boot.cfg");
            if (cfg.data != nullptr && cfg.size > 0) {
                mask |= oz::inittest::CHK_INITRD_BOOT_CFG;
            }
            (void)oz::vmm::client::unmap_range(vmm_ep, self_vs, INITRD_MAP_VADDR, frame_size);
        }
    }
    return mask;
}

[[nodiscard]] std::uint32_t run_osman_checks() noexcept {
    std::uint32_t mask = 0;
    const oz::sys::CPtr sched_ep = oz::proc_env::find("sched/ux_ctrl");
    const oz::sys::CPtr mem_ep = oz::proc_env::find("svc/memman");
    const oz::sys::CPtr hw_ep = oz::proc_env::find("svc/hwman");
    const oz::sys::CPtr vmm_ep = oz::proc_env::find("vmm/admin");
    const oz::sys::CPtr t2_ep = oz::proc_env::find("svc/mock_tier2");

    if (sched_ep.is_valid()) {
        const auto q = oz::sched::client::query_cpu_count(sched_ep);
        if (q.is_ok()) {
            mask |= oz::inittest::CHK_SCHED_QUERY;
            const auto deny = oz::sched::client::unbind_role_node(
                sched_ep, q.value().bsp_cpu_id, oz::sched::Role::HostCore);
            if (!deny.is_ok() && deny.error() == oz::OzError::PermissionDenied) {
                mask |= oz::inittest::CHK_SCHED_ATTEN;
            }
        }
    }
    if (mem_ep.is_valid() && oz::memman::client::query_pool_stats(mem_ep).is_ok()) {
        mask |= oz::inittest::CHK_MEMMAN_STATS;
    }
    if (vmm_ep.is_valid() && oz::vmm::client::query_stats(vmm_ep).is_ok()) {
        mask |= oz::inittest::CHK_VMM_STATS;
    }
    if (hw_ep.is_valid()) {
        if (oz::hwman::client::query_summary(hw_ep).is_ok()) {
            mask |= oz::inittest::CHK_OSMAN_HWMAN_SUM;
        }
        const auto io_deny = oz::hwman::client::acquire_ioport_range(hw_ep, 0x80, 1);
        if (!io_deny.is_ok() && io_deny.error() == oz::OzError::PermissionDenied) {
            mask |= oz::inittest::CHK_OSMAN_HWMAN_ATTEN;
        }
    }
    if (t2_ep.is_valid()) {
        const auto p = oz::inittest::ping(t2_ep);
        if (p.is_ok() &&
            p.value().role_tag == oz::inittest::ROLE_TIER2 &&
            p.value().check_mask == oz::inittest::TIER2_ALL_CHECKS) {
            mask |= oz::inittest::CHK_PEER_TIER2_PING;
        }
    }
    return mask;
}

} // namespace

extern "C" int oz_main(int argc, const char* const* argv) {
    const oz::sys::CPtr ready_ep = oz::proc_env::find(oz::init::init_caps::READY_EP);
    const oz::sys::CPtr mem_alloc_ep = oz::proc_env::find("memman/alloc");
    if (ready_ep.is_null() || mem_alloc_ep.is_null()) {
        return 1;
    }

    if (oz::proc_env::has("sched/ux_ctrl")) {
        g_role_tag = oz::inittest::ROLE_OSMAN;
        g_check_mask = run_osman_checks();
    } else if (oz::proc_env::has("svc/hwman") && oz::proc_env::has("vmo/initrd")) {
        g_role_tag = oz::inittest::ROLE_TIER2;
        g_check_mask = run_tier2_checks(argc, argv);
    } else {
        (void)oz::init::client::signal_ready(ready_ep, oz::sys::CPTR_NULL, oz::OzError::InvalidArgument);
        return 1;
    }

    auto chunk_res = oz::memman::client::alloc_chunk(mem_alloc_ep, oz::memman::CHUNK_SIZE_BYTES);
    if (!chunk_res.is_ok()) {
        (void)oz::init::client::signal_ready(ready_ep, oz::sys::CPTR_NULL, chunk_res.error());
        return 1;
    }
    g_ep_ram = std::move(chunk_res.value().ram_cap);

    auto recv_slot = oz::rt::RootCSpace::alloc();
    auto send_slot = oz::rt::RootCSpace::alloc();
    if (!recv_slot.is_ok() || !send_slot.is_ok() ||
        !oz::kproto::ram::retype(
             g_ep_ram.cptr(), oz::CapType::RecvEndpoint, 0, recv_slot.value().cptr())
             .is_ok() ||
        !oz::kproto::ipc::create_send_endpoint(
             recv_slot.value().cptr(),
             send_slot.value().cptr(),
             oz::CapRights::for_endpoint(
                 oz::SlotRights::DUPLICATE,
                 oz::CommRights::GRANT | oz::CommRights::GRANT_REPLY),
             0)
             .is_ok()) {
        (void)oz::init::client::signal_ready(ready_ep, oz::sys::CPTR_NULL, oz::OzError::SystemError);
        return 1;
    }
    g_ctrl_recv = std::move(recv_slot.value());
    oz::rt::OwnedCPtr pub_send = std::move(send_slot.value());

    (void)oz::init::client::signal_ready(ready_ep, pub_send.cptr(), oz::OzError::Success);
    pub_send.reset();

    auto handler = [](oz::ipc::IncomingMessage& req) noexcept -> oz::ipc::ReplyMessage {
        const auto op = static_cast<oz::inittest::Op>(req.data[0] & 0xFFFFFFFFULL);
        if (op == oz::inittest::Op::Ping) {
            const oz::inittest::PingResp resp{
                .status = static_cast<std::int32_t>(oz::OzError::Success),
                .role_tag = g_role_tag,
                .check_mask = g_check_mask,
                .reserved = 0,
            };
            return oz::ipc::ReplyMessage::from_payload(resp);
        }
        const oz::inittest::PingResp err{
            .status = static_cast<std::int32_t>(oz::OzError::InvalidArgument),
            .role_tag = 0,
            .check_mask = 0,
            .reserved = 0,
        };
        return oz::ipc::ReplyMessage::from_payload(err);
    };

    while (true) {
        (void)oz::ipc::ServerLoop(g_ctrl_recv.cptr(), /*accept_cap=*/false).run(handler);
        __asm__ volatile("pause" ::: "memory");
    }
}
