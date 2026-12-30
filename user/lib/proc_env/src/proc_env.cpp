#include "proc_env_internal.hpp"
#include <oz/proc_env/proc_env.hpp>
#include <oz/kproto/notif.hpp>
#include <oz/kproto/tcb.hpp>

namespace oz::proc_env {
namespace {

const StartupInfo* g_info = nullptr;
std::uint32_t g_argc = 0;
const char* g_argv[StartupInfo::MAX_ARGS + 1]{};

} // namespace

namespace detail {

void init_env(const StartupInfo* info) noexcept {
    g_argc = 0;
    for (auto& ptr : g_argv) {
        ptr = nullptr;
    }

    if (!info || !info->is_valid()) {
        g_info = nullptr;
        return;
    }

    g_info = info;
    g_argc = info->argc;
    for (std::uint32_t i = 0; i < g_argc; ++i) {
        g_argv[i] = info->get_arg(i);
    }
    g_argv[g_argc] = nullptr;
}

const char* const* argv_ptr() noexcept {
    return g_argv;
}

} // namespace detail

const StartupInfo* startup_info() noexcept {
    return g_info;
}

const CapEntry* find_entry(const char* name) noexcept {
    if (!g_info || !name) {
        return nullptr;
    }
    return g_info->find_entry(name);
}

sys::CPtr find(const char* name) noexcept {
    const CapEntry* entry = find_entry(name);
    if (!entry) {
        return sys::CPTR_NULL;
    }
    return rt::RootCSpace::encode_root_slot(entry->root_slot);
}

bool has(const char* name) noexcept {
    return find_entry(name) != nullptr;
}

std::uint32_t argc() noexcept {
    return g_argc;
}

const char* argv(std::size_t index) noexcept {
    if (index >= g_argc) {
        return nullptr;
    }
    return g_argv[index];
}

[[noreturn]] void exit(int status) noexcept {
    if (const sys::CPtr exit_notif = find(names::EXIT_NOTIF); exit_notif.is_valid()) {
        const std::uint64_t code = EXIT_NOTIF_EXITED_BIT |
                                   static_cast<std::uint64_t>(static_cast<std::uint32_t>(status));
        (void)kproto::notif::signal(exit_notif, code, 0);
    }

    const sys::CPtr self_tcb = find(names::SELF_TCB);
    while (true) {
        if (self_tcb.is_valid()) {
            (void)kproto::tcb::unbind_sched_node(self_tcb);
        }
        __asm__ volatile("pause" ::: "memory");
    }
}

} // namespace oz::proc_env
