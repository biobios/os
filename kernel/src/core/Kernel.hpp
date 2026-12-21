#pragma once

#include "boot/BootStructures.hpp"
#include "core/sched/Scheduler.hpp"
#include "memory/AddressSpace.hpp"
#include "memory/FrameManager.hpp"
#include "memory/PageTable.hpp"

namespace oz {

PageTable* getMasterPML4();

class Kernel {
public:
    static Kernel& instance();

    explicit Kernel(oz_boot::PlatformInfo* platformInfo);
    void run();

    KernelAddressSpace& getKernelSpace() { return kernel_space; }
    x86_64::FrameManager& getFrameManager() { return fm; }
    Scheduler& getScheduler() { return scheduler; }

private:
    void initSyscallAndStubs();

    x86_64::FrameManager fm;
    KernelAddressSpace kernel_space;
    Scheduler scheduler;
    oz_boot::PlatformInfo* platform_info_;
};

}  // namespace oz
