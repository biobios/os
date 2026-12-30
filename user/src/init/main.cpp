#include "phase1.hpp"
#include "phase2.hpp"
#include <oz/boot_env/boot_env.hpp>
#include <oz/kproto/cnode.hpp>

namespace {

oz::init::Phase1Handoff g_handoff{};

} // namespace

extern "C" int oz_boot_main(const oz::BootInfo* boot_info) {
    (void)oz::kproto::cnode::write_str(
        oz::sys::CPTR_ROOT, "[init] Starting two-phase Tier-1 bootstrap.\n\r");

    if (!oz::init::run_phase1(boot_info, g_handoff)) {
        (void)oz::kproto::cnode::write_str(
            oz::sys::CPTR_ROOT, "[init][FATAL] Phase 1 genesis failed.\n\r");
        oz::boot_env::halt();
    }

    oz::init::run_phase2(g_handoff);
    oz::boot_env::halt();
}
