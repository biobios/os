#include "domains.hpp"
#include "pool.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/proc_env/proc_env.hpp>
#include <oz/rt/root_cspace.hpp>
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
    .provides = {"svc/memman"},
    .required = {"memman/ctrl_ep"},
}));

namespace {

oz::memman::RamPool g_pool{};
oz::memman::DomainManager* g_mgr = nullptr;
alignas(oz::memman::DomainManager) std::byte g_mgr_storage[sizeof(oz::memman::DomainManager)]{};

void log_fatal(const char* msg) noexcept {
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, "[memman][FATAL] ");
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, msg);
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, "\n\r");
}

[[noreturn]] void fatal_spin(const char* msg) noexcept {
    log_fatal(msg);
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}

void format_ram_cap_name(std::uint32_t idx, char (&out)[32]) noexcept {
    const char* prefix = oz::memman::init_caps::RAM_PREFIX;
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

bool validate_ctrl_ep(oz::sys::CPtr ep) noexcept {
    if (ep.is_null()) {
        return false;
    }
    auto id_res = oz::kproto::cnode::identify(oz::sys::CPTR_ROOT, ep);
    if (!id_res.is_ok()) {
        return false;
    }
    const oz::CapInfo& id = id_res.value();
    if (static_cast<oz::CapType>(id.type) != oz::CapType::RecvEndpoint) {
        return false;
    }
    return oz::memman::CTRL_EP_REQUIRED_RIGHTS.is_subset_of(oz::CapRights::from_raw(id.rights));
}

void discover_root_rams() noexcept {
    if (const auto* ram_cnode_entry = oz::proc_env::find_entry(oz::memman::init_caps::RAM_CNODE)) {
        const std::uint8_t sub_depth =
            (ram_cnode_entry->flags != 0) ? static_cast<std::uint8_t>(ram_cnode_entry->flags) : 6;
        if (sub_depth >= 1 && sub_depth <= oz::MAX_CNODE_SIZE_BITS) {
            const oz::sys::CPtr cnode_cptr = oz::proc_env::find(oz::memman::init_caps::RAM_CNODE);
            const std::uint32_t max_slots =
                (sub_depth >= 6)
                    ? static_cast<std::uint32_t>(oz::memman::MAX_ROOT_RAMS)
                    : (std::uint32_t{1} << sub_depth);
            const std::uint8_t root_bits = oz::rt::RootCSpace::root_size_bits();
            for (std::uint32_t slot = 0; slot < max_slots; ++slot) {
                const oz::sys::CPtr ram_cptr{
                    oz::compose_cptr(cnode_cptr.raw, slot, sub_depth, root_bits)};
                (void)g_pool.register_root_ram(ram_cptr);
            }
        }
    }

    for (std::size_t i = 0; i < oz::memman::MAX_ROOT_RAMS; ++i) {
        char name[32]{};
        format_ram_cap_name(static_cast<std::uint32_t>(i), name);
        const oz::sys::CPtr ram_cptr = oz::proc_env::find(name);
        if (ram_cptr.is_valid()) {
            (void)g_pool.register_root_ram(ram_cptr);
        }
    }
}

} // namespace

extern "C" int oz_main(int /*argc*/, const char* const* /*argv*/) {
    const oz::sys::CPtr ctrl_ep = oz::proc_env::find(oz::memman::init_caps::CTRL_EP);
    if (!validate_ctrl_ep(ctrl_ep)) {
        fatal_spin("missing or under-privileged memman/ctrl_ep capability");
    }

    discover_root_rams();
    if (g_pool.root_count() == 0) {
        fatal_spin("no eligible root RamObject capabilities discovered");
    }

    g_mgr = new (g_mgr_storage) oz::memman::DomainManager(ctrl_ep, &g_pool);

    auto handler = [](oz::ipc::IncomingMessage& req) noexcept -> oz::ipc::ReplyMessage {
        return g_mgr->handle_request(req);
    };
    auto on_reply_error = [](oz::OzError err, const oz::sys::Message& msg) noexcept -> oz::sys::Message {
        return g_mgr->handle_reply_error(err, msg);
    };

    while (true) {
        (void)oz::ipc::ServerLoop(ctrl_ep, /*accept_cap=*/false).run(handler, on_reply_error);
        __asm__ volatile("pause" ::: "memory");
    }
}
