#include "boot_env_internal.hpp"
#include <oz/boot_env/boot_env.hpp>
#include <oz/rt/cxx_rt.hpp>
#include <oz/rt/root_cspace.hpp>

extern "C" {

__attribute__((weak)) int oz_boot_main(const oz::BootInfo* /*boot_info*/) {
    return 0;
}

[[noreturn]] void _oz_boot_start_main() {
    (void)oz::rt::RootCSpace::init(oz::boot_env::ROOT_CNODE_SIZE_BITS);
    oz::boot_env::reserve_kernel_slots();
    oz::boot_env::detail::capture_boot_info();
    oz::boot_env::reserve_kernel_slots();
    oz::rt::run_init_array();
    const int rc = oz_boot_main(oz::boot_env::boot_info());
    (void)rc;
    oz::boot_env::halt();
}

__attribute__((weak, naked)) void _start() {
    __asm__ volatile(
        "andq $-16, %%rsp\n"
        "call _oz_boot_start_main\n"
        "1:\n"
        "pause\n"
        "jmp 1b\n"
        ::: "memory"
    );
}

} // extern "C"
