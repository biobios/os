#include "syscall.hpp"
#include "cspace_allocator.hpp"
#include "legacy/legacy_heap_backend.hpp"
#include "startup_info.hpp"

extern "C" {
    void sys_exit(int status);

    // Provide a weak default implementation of oz_main so that processes
    // defining their own _start do not fail linking.
    __attribute__((weak)) void oz_main(const oz::ProcessStartupInfo* info) {
        (void)info;
    }
}

extern "C" void _start_main(const oz::ProcessStartupInfo* info) {
    oz::g_slot_allocator.reset();
    if (info && info->magic == oz::ProcessStartupInfo::MAGIC) {
        for (std::size_t i = 0; i < info->num_caps; ++i) {
            oz::g_slot_allocator.reserve_slot(info->caps[i].slot);
        }
    }
    oz::LocalNamespace::init(info);
    oz::init_legacy_heap_backend(info);
    oz_main(info);
    sys_exit(0);
}

extern "C" __attribute__((weak, naked)) void _start() {
    __asm__ volatile (
        "movq (%%rsp), %%rdi\n"
        "andq $-16, %%rsp\n"
        "call _start_main\n"
        "movq $0, %%rdi\n"
        "call sys_exit\n"
        ::: "memory"
    );
}
