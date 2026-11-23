#include "syscall.hpp"
#include "cspace_allocator.hpp"
#include "heap_provider.hpp"
#include "../src/common/ipc/StartupInfo.hpp"

extern "C" {
    void* __dso_handle = nullptr;
    int __cxa_atexit(void (*)(void*), void*, void*) { return 0; }
    int __cxa_guard_acquire(long long* g) { return !*(char*)g; }
    void __cxa_guard_release(long long* g) { *(char*)g = 1; }
    void __cxa_guard_abort(long long*) {}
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
    oz::init_default_heap_provider(info);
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
