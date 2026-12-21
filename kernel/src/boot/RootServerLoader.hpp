#pragma once

#include <cstddef>
#include <cstdint>

#include "boot/BootStructures.hpp"

namespace oz::x86_64 {
class FrameManager;
} // namespace oz::x86_64

namespace oz {

class RamObject;
class Scheduler;
class Thread;

const oz_boot::BootModuleInfo* find_boot_module(const oz_boot::PlatformInfo* platform_info,
                                                const char* name);

Thread* load_process_from_elf_buffer(RamObject& boot_ram,
                                     const std::uint8_t* file_buf,
                                     std::size_t file_size);

Thread* load_root_server_from_initrd(RamObject& boot_ram,
                                     const oz_boot::BootModuleInfo* initrd_file);

void setup_root_server_caps(Thread* init_thread,
                            RamObject& boot_ram,
                            const oz_boot::BootModuleInfo* initrd_file,
                            x86_64::FrameManager& fm,
                            Scheduler& scheduler,
                            const oz_boot::PlatformInfo* platform_info);

} // namespace oz
