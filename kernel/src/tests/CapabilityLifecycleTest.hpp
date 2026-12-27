#pragma once

#include "tests/lifecycle/LifecycleTestSupport.hpp"
#include "tests/lifecycle/CapLayoutAndCdtTest.hpp"
#include "tests/lifecycle/CapSlotAndMoveTest.hpp"
#include "tests/lifecycle/CapBindingAndRaiiTest.hpp"
#include "tests/lifecycle/MemoryAndIpcLifecycleTest.hpp"
#include "tests/lifecycle/HardwareAndIrqLifecycleTest.hpp"
#include "tests/lifecycle/SchedNodeLifecycleTest.hpp"
#include "tests/lifecycle/FineGrainedLockingTest.hpp"
#include "tests/lifecycle/SmpSyncAndTlbShootdownTest.hpp"

namespace oz {

inline int test_capability_lifecycle_algorithms(RamObject& boot_ram) {
    // Slice 32 pages (128KB) from boot_ram for isolated lifecycle tests
    RefPtr<RamObject> test_ram_ref = boot_ram.slice(32);
    if (!test_ram_ref) {
        report_lifecycle_test_failure({"bootstrap", __FILE__, __LINE__, "boot_ram.slice(32) != nullptr"});
        return 1;
    }
    RamObject* test_ram = test_ram_ref.get();
    CapSlot test_ram_slot = CapSlot::create<RamData>(
        boot_ram.children_root_ptr(),
        CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
        std::move(test_ram_ref));
    if (test_ram_slot.type() != CapType::Ram) {
        report_lifecycle_test_failure({"bootstrap", __FILE__, __LINE__, "test_ram_slot.type() == CapType::Ram"});
        test_ram_slot.reset();
        return 2;
    }
    if (!test_ram_slot.has_slot_right(SlotRights::DUPLICATE)) {
        report_lifecycle_test_failure({"bootstrap", __FILE__, __LINE__, "test_ram_slot.has_slot_right(SlotRights::DUPLICATE)"});
        test_ram_slot.reset();
        return 3;
    }

    auto run_suite = [&](int suite_idx, auto&& fn) -> int {
        test_ram->reset();
        LifecycleTestResult res = fn();
        if (!res.ok()) {
            report_lifecycle_test_failure(res);
            test_ram_slot.reset();
            return suite_idx;
        }
        return 0;
    };

    if (int rc = run_suite(1, [&] { return test_cap_layout_and_cdt_invariants(boot_ram, test_ram); }); rc != 0) return rc;
    if (int rc = run_suite(2, [&] { return test_cap_slot_and_cdt_move_semantics(test_ram); }); rc != 0) return rc;
    if (int rc = run_suite(3, [&] { return test_cap_binding_and_raii_hooks(test_ram); }); rc != 0) return rc;
    if (int rc = run_suite(4, [&] { return test_ipc_and_memory_lifecycle(test_ram); }); rc != 0) return rc;
    if (int rc = run_suite(5, [&] { return test_irq_and_hardware_lifecycle(test_ram); }); rc != 0) return rc;
    if (int rc = run_suite(6, [&] { return test_sched_node_lifecycle(test_ram); }); rc != 0) return rc;
    if (int rc = run_suite(7, [&] { return test_fine_grained_locking_0140(test_ram); }); rc != 0) return rc;
    if (int rc = run_suite(8, [&] { return test_smp_sync_and_tlb_shootdown_0141(boot_ram, test_ram); }); rc != 0) return rc;

    // Reclaim test_ram slice cleanly
    test_ram_slot.reset();
    return 0;
}

} // namespace oz
