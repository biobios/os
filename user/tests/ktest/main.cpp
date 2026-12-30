#include "ktest_helpers.hpp"
#include <oz/boot_env/boot_env.hpp>

namespace oz::ktest::boot_env_test {
void capture_startup_snapshot(const BootInfo* boot_info) noexcept;
} // namespace oz::ktest::boot_env_test

extern "C" int oz_boot_main(const oz::BootInfo* boot_info) {
    // Capture oz_boot_env startup invariants before ktest touches RootCSpace / g_slot_allocator.
    oz::ktest::boot_env_test::capture_startup_snapshot(boot_info);

    oz::g_slot_allocator.reset();
    oz::ktest::restore_ktest_root_cspace();

    oz::sys_debug_print("\n\r========================================================\n\r");
    oz::sys_debug_print(" [OZ_OS] Standalone Kernel Test Runner (ktest)\n\r");
    oz::sys_debug_print("========================================================\n\r");

    std::size_t ran = oz::test::run_registered_suites(KTEST_FILTER);
    if (ran == 0) {
        TEST_REPORT("KTEST", "At least one test suite matched filter", false);
    }

    oz::test::print_summary("KTEST");
    oz::test::exit_qemu();
    return 0;
}
