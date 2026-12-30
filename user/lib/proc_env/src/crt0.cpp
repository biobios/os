#include "proc_env_internal.hpp"
#include <oz/proc_env/proc_env.hpp>
#include <oz/rt/cxx_rt.hpp>
#include <oz/rt/root_cspace.hpp>

extern "C" {

__attribute__((weak)) int oz_main(int /*argc*/, const char* const* /*argv*/) {
    return 0;
}

[[noreturn]] void _oz_proc_start_main(const oz::proc_env::StartupInfo* info) {
    const std::uint8_t bits = (info && info->is_valid())
        ? info->root_cnode_size_bits
        : oz::rt::RootCSpace::default_config().static_size_bits;

    (void)oz::rt::RootCSpace::init(bits);
    if (info && info->is_valid()) {
        for (std::uint32_t i = 0; i < info->num_caps; ++i) {
            oz::rt::RootCSpace::reserve_slot(info->caps[i].root_slot);
        }
    }

    oz::proc_env::detail::init_env(info);
    oz::proc_env::detail::init_heap(info);
    oz::rt::run_init_array();

    const int rc = oz_main(static_cast<int>(oz::proc_env::argc()),
                           oz::proc_env::detail::argv_ptr());
    oz::proc_env::exit(rc);
}

__attribute__((weak, naked)) void _start() {
    __asm__ volatile(
        "movq (%%rsp), %%rdi\n"
        "andq $-16, %%rsp\n"
        "call _oz_proc_start_main\n"
        "1:\n"
        "pause\n"
        "jmp 1b\n"
        ::: "memory"
    );
}

} // extern "C"
