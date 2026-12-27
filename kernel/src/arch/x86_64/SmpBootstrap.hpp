#pragma once

#include "memory/Address.hpp"

namespace oz {

namespace x86_64 {
class FrameManager;
}  // namespace x86_64

void boot_application_processors(const void* rsdp_virt,
                                 x86_64::FrameManager& fm,
                                 PhysFrame trampoline_phys);

}  // namespace oz
