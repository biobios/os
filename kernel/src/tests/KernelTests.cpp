#include "tests/KernelTests.hpp"

#ifdef OZ_DEBUG
#include "tests/CapabilityLifecycleTest.hpp"
#include "tests/CartesianTreeTest.hpp"
#include "tests/CNodeTest.hpp"
#include "tests/SmpStressTest.hpp"
#include "utils/utils.hpp"
#endif

namespace oz {

void run_kernel_self_tests([[maybe_unused]] RamObject& boot_ram) {
#ifdef OZ_DEBUG
    int test_res = test_cartesian_tree_algorithms();
    if (test_res == 0) {
        dprint("[Kernel] Cartesian Tree self-tests PASSED!\n\r");
    } else {
        dprint("[Kernel] Cartesian Tree self-tests FAILED at step ");
        dprint_dec(test_res);
        dprint("\n\r");
        kernel_panic("Kernel: Cartesian Tree self-tests failed");
    }

    int cap_test_res = test_capability_lifecycle_algorithms(boot_ram);
    if (cap_test_res == 0) {
        dprint("[Kernel] Capability Lifecycle self-tests PASSED!\n\r");
    } else {
        dprint("[Kernel] Capability Lifecycle self-tests FAILED at step ");
        dprint_dec(cap_test_res);
        dprint("\n\r");
        kernel_panic("Kernel: Capability Lifecycle self-tests failed");
    }

    int cnode_test_res = test_cnode_and_slotref_algorithms();
    if (cnode_test_res == 0) {
        dprint("[Kernel] CNode & cptr addressing self-tests PASSED!\n\r");
    } else {
        dprint("[Kernel] CNode & cptr addressing self-tests FAILED at step ");
        dprint_dec(cnode_test_res);
        dprint("\n\r");
        kernel_panic("Kernel: CNode & cptr addressing self-tests failed");
    }

    int smp_test_res = test_smp_stress_0142(boot_ram);
    if (smp_test_res == 0) {
        dprint("[Kernel] SMP stress self-tests PASSED!\n\r");
    } else {
        dprint("[Kernel] SMP stress self-tests FAILED at step ");
        dprint_dec(smp_test_res);
        dprint("\n\r");
        kernel_panic("Kernel: SMP stress self-tests failed");
    }
#endif
}

} // namespace oz
