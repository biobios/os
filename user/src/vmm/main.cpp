#include "vmm.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/proc_env/proc_env.hpp>
#include <oz/vmm/protocol.hpp>
#include <cstddef>
#include <cstdint>
#include <new>

OZ_PROC_CNODE_AND_MANIFEST(12, (oz::proc_env::Manifest{
    .initial_heap_size = 0,
    .magic = oz::proc_env::Manifest::MAGIC,
    .version = oz::proc_env::Manifest::VERSION,
    .stack_size = 16384,
    .root_cnode_size_bits = 12,
    .heap_policy = oz::proc_env::HeapPolicy::None,
    .reserved = {},
    .provides = {"svc/vmm"},
    .required = {"vmm/ctrl_ep"},
}));

namespace {

oz::vmm::VmmServer* g_vmm = nullptr;
alignas(oz::vmm::VmmServer) std::byte g_vmm_storage[sizeof(oz::vmm::VmmServer)]{};

void log_fatal(const char* msg) noexcept {
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, "[vmm][FATAL] ");
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, msg);
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, "\n\r");
}

[[noreturn]] void fatal_spin(const char* msg) noexcept {
    log_fatal(msg);
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}

bool validate_cap_type_and_rights(oz::sys::CPtr cap,
                                  oz::CapType expected_type,
                                  oz::CapRights required_rights) noexcept {
    if (cap.is_null()) {
        return false;
    }
    auto id_res = oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, cap);
    if (!id_res.is_ok()) {
        return false;
    }
    if (static_cast<oz::CapType>(id_res.value().type) != expected_type) {
        return false;
    }
    return required_rights.is_subset_of(oz::CapRights::from_raw(id_res.value().rights));
}

} // namespace

extern "C" int oz_main(int /*argc*/, const char* const* /*argv*/) {
    const oz::sys::CPtr ctrl_ep = oz::proc_env::find(oz::vmm::init_caps::CTRL_EP);
    if (!validate_cap_type_and_rights(
            ctrl_ep, oz::CapType::RecvEndpoint, oz::vmm::CTRL_EP_REQUIRED_RIGHTS)) {
        fatal_spin("missing or under-privileged vmm/ctrl_ep capability");
    }

    const oz::sys::CPtr self_vspace = oz::proc_env::find(oz::proc_env::names::SELF_VSPACE);
    if (!validate_cap_type_and_rights(
            self_vspace,
            oz::CapType::VSpace,
            oz::CapRights::for_pagetable(
                oz::SlotRights::NONE,
                oz::CommRights::NONE,
                oz::ObjectRights::PageTable::MAP | oz::ObjectRights::PageTable::UNMAP))) {
        fatal_spin("missing or under-privileged self_vspace capability");
    }

    const oz::sys::CPtr self_ram = oz::proc_env::find(oz::vmm::init_caps::SELF_RAM);
    const oz::sys::CPtr self_alloc_ep = oz::proc_env::find(oz::vmm::init_caps::SELF_ALLOC_EP);
    if (self_ram.is_null() && self_alloc_ep.is_null()) {
        fatal_spin("missing both vmm/self_ram and vmm/self_alloc_ep capabilities");
    }
    if (self_ram.is_valid() &&
        !validate_cap_type_and_rights(
            self_ram,
            oz::CapType::Ram,
            oz::CapRights::for_ram(
                oz::SlotRights::NONE,
                oz::CommRights::NONE,
                oz::ObjectRights::Ram::RETYPE))) {
        fatal_spin("invalid vmm/self_ram capability");
    }
    if (self_alloc_ep.is_valid() &&
        !validate_cap_type_and_rights(
            self_alloc_ep,
            oz::CapType::SendEndpoint,
            oz::vmm::MEMMAN_ALLOC_EP_REQUIRED_RIGHTS)) {
        fatal_spin("invalid vmm/self_alloc_ep capability");
    }

    g_vmm = new (g_vmm_storage) oz::vmm::VmmServer(ctrl_ep, self_vspace, self_ram, self_alloc_ep);
    if (!g_vmm->init()) {
        fatal_spin("failed to initialize ScratchZeroer");
    }

    auto handler = [](oz::ipc::IncomingMessage& req) noexcept -> oz::ipc::ReplyMessage {
        return g_vmm->handle_request(req);
    };
    auto on_reply_error = [](oz::OzError err, const oz::sys::Message& msg) noexcept -> oz::sys::Message {
        return g_vmm->handle_reply_error(err, msg);
    };

    while (true) {
        (void)oz::ipc::ServerLoop(ctrl_ep, /*accept_cap=*/true).run(handler, on_reply_error);
        __asm__ volatile("pause" ::: "memory");
    }
}
