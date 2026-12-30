#include "registry.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/hwman/protocol.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/kproto/cnode.hpp>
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
    .provides = {"svc/hwman"},
    .required = {"hwman/ctrl_ep", "hwman/device_control"},
}));

namespace {

oz::hwman::HardwareRegistry* g_reg = nullptr;
alignas(oz::hwman::HardwareRegistry)
    std::byte g_reg_storage[sizeof(oz::hwman::HardwareRegistry)]{};

void log_fatal(const char* msg) noexcept {
    (void)oz::kproto::cnode::write_str(oz::sys::CPTR_ROOT, "[hwman][FATAL] ");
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
    const char* prefix = oz::hwman::init_caps::CPU_CORE_PREFIX;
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
    return oz::hwman::CTRL_EP_REQUIRED_RIGHTS.is_subset_of(oz::CapRights::from_raw(id.rights));
}

bool discover_cpu_cores(oz::hwman::HardwareRegistry& reg) noexcept {
    if (const auto* cpu_cnode_entry = oz::proc_env::find_entry(oz::hwman::init_caps::CPU_CNODE)) {
        const std::uint8_t sub_depth =
            (cpu_cnode_entry->flags != 0) ? static_cast<std::uint8_t>(cpu_cnode_entry->flags) : 6;
        if (sub_depth >= 1 && sub_depth <= oz::MAX_CNODE_SIZE_BITS) {
            const oz::sys::CPtr cnode_cptr = oz::proc_env::find(oz::hwman::init_caps::CPU_CNODE);
            const std::uint32_t max_slots =
                (sub_depth >= 6)
                    ? static_cast<std::uint32_t>(oz::hwman::MAX_CPUS)
                    : (std::uint32_t{1} << sub_depth);
            const std::uint8_t root_bits = oz::rt::RootCSpace::root_size_bits();
            for (std::uint32_t slot = 0; slot < max_slots; ++slot) {
                const oz::sys::CPtr core_cptr{
                    oz::compose_cptr(cnode_cptr.raw, slot, sub_depth, root_bits)};
                (void)reg.register_cpu_core(core_cptr);
            }
        }
    }

    for (std::size_t i = 0; i < oz::hwman::MAX_CPUS; ++i) {
        char name[32]{};
        format_cpu_cap_name(static_cast<std::uint32_t>(i), name);
        const oz::sys::CPtr core_cptr = oz::proc_env::find(name);
        if (core_cptr.is_valid()) {
            (void)reg.register_cpu_core(core_cptr);
        }
    }

    return reg.cpu_count() > 0;
}

} // namespace

extern "C" int oz_main(int /*argc*/, const char* const* /*argv*/) {
    const oz::sys::CPtr ctrl_ep = oz::proc_env::find(oz::hwman::init_caps::CTRL_EP);
    if (!validate_ctrl_ep(ctrl_ep)) {
        fatal_spin("missing or under-privileged hwman/ctrl_ep capability");
    }

    g_reg = new (g_reg_storage) oz::hwman::HardwareRegistry();

    const oz::sys::CPtr dev_ctrl = oz::proc_env::find(oz::hwman::init_caps::DEVICE_CONTROL);
    if (!g_reg->init_device_control(dev_ctrl)) {
        fatal_spin("missing or invalid hwman/device_control capability");
    }

    if (!discover_cpu_cores(*g_reg)) {
        fatal_spin("no valid CpuCore capabilities discovered");
    }

    if (const oz::sys::CPtr io_low = oz::proc_env::find(oz::hwman::init_caps::IOPORT_LOW);
        io_low.is_valid() && !g_reg->register_ioport_low(io_low)) {
        fatal_spin("invalid hwman/ioport_low capability");
    }
    if (const oz::sys::CPtr io_high = oz::proc_env::find(oz::hwman::init_caps::IOPORT_HIGH);
        io_high.is_valid() && !g_reg->register_ioport_high(io_high)) {
        fatal_spin("invalid hwman/ioport_high capability");
    }
    if (const auto* fb_entry = oz::proc_env::find_entry(oz::hwman::init_caps::FRAMEBUFFER)) {
        const oz::sys::CPtr fb_cap = oz::proc_env::find(oz::hwman::init_caps::FRAMEBUFFER);
        if (!g_reg->register_framebuffer(fb_cap, fb_entry->flags)) {
            fatal_spin("invalid hwman/framebuffer capability");
        }
    }

    auto handler = [](oz::ipc::IncomingMessage& req) noexcept -> oz::ipc::ReplyMessage {
        return g_reg->handle_request(req);
    };
    auto on_reply_error = [](oz::OzError err, const oz::sys::Message& msg) noexcept -> oz::sys::Message {
        return g_reg->handle_reply_error(err, msg);
    };

    while (true) {
        (void)oz::ipc::ServerLoop(ctrl_ep, /*accept_cap=*/false).run(handler, on_reply_error);
        __asm__ volatile("pause" ::: "memory");
    }
}
