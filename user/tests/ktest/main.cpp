#include "ktest_helpers.hpp"

extern "C" void _start() {
    oz::g_slot_allocator.reset();
    oz::init_default_heap_provider(nullptr);
    oz::sys_debug_print("\n\r========================================================\n\r");
    oz::sys_debug_print(" [OZ_OS] Standalone Kernel Test Runner (ktest)\n\r");
    oz::sys_debug_print("========================================================\n\r");

    std::size_t ran = oz::test::run_registered_suites(KTEST_FILTER);
    if (ran == 0) {
        TEST_REPORT("KTEST", "At least one test suite matched filter", false);
    }

    oz::test::print_summary("KTEST");
    oz::test::exit_qemu();
}
