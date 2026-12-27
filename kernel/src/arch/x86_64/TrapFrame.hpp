#pragma once
#include <cstdint>
#include <cstddef>
#include "hardware/x86_64.hpp"

namespace oz {

inline constexpr std::uint64_t TRAP_NUM_SYSCALL   = 0x100;
inline constexpr std::uint64_t USER_RFLAGS_MASK   = 0x0000000000250DD5ULL;
inline constexpr std::uint64_t USER_RFLAGS_FIXED  = 0x202ULL;
inline constexpr std::uint64_t USER_CS_SELECTOR   = oz::x86_64::USER_CS | 3;
inline constexpr std::uint64_t USER_DS_SELECTOR   = oz::x86_64::USER_DS | 3;

#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wpadded"
struct alignas(16) TrapFrame {
    // offset   0..119: General purpose registers (reverse of push order)
    std::uint64_t r15;        //   0
    std::uint64_t r14;        //   8
    std::uint64_t r13;        //  16 (future 64-bit recv_cptr)
    std::uint64_t r12;        //  24 (future 64-bit send_cptr)
    std::uint64_t r11;        //  32 (user rflags on syscall)
    std::uint64_t r10;        //  40
    std::uint64_t r9;         //  48
    std::uint64_t r8;         //  56
    std::uint64_t rbp;        //  64
    std::uint64_t rdi;        //  72
    std::uint64_t rsi;        //  80
    std::uint64_t rdx;        //  88
    std::uint64_t rcx;        //  96 (user rip on syscall)
    std::uint64_t rbx;        // 104
    std::uint64_t rax;        // 112

    // offset 120..135: Trap number and error code
    std::uint64_t trap_num;   // 120
    std::uint64_t error_code; // 128

    // offset 136..175: CPU hardware interrupt frame (iretq target)
    std::uint64_t rip;        // 136
    std::uint64_t cs;         // 144
    std::uint64_t rflags;     // 152
    std::uint64_t rsp;        // 160
    std::uint64_t ss;         // 168
};
#pragma GCC diagnostic pop

static_assert(sizeof(TrapFrame) == 176);
static_assert(alignof(TrapFrame) == 16 && (sizeof(TrapFrame) % 16) == 0);
static_assert(__builtin_offsetof(TrapFrame, r15) == 0);
static_assert(__builtin_offsetof(TrapFrame, rax) == 112);
static_assert(__builtin_offsetof(TrapFrame, trap_num) == 120);
static_assert(__builtin_offsetof(TrapFrame, error_code) == 128);
static_assert(__builtin_offsetof(TrapFrame, rip) == 136);
static_assert(__builtin_offsetof(TrapFrame, cs) == 144);
static_assert(__builtin_offsetof(TrapFrame, rflags) == 152);
static_assert(__builtin_offsetof(TrapFrame, rsp) == 160);
static_assert(__builtin_offsetof(TrapFrame, ss) == 168);

static_assert(USER_CS_SELECTOR == 0x2B);
static_assert(USER_DS_SELECTOR == 0x23);

extern "C" void* const trap_stub_table[256];
extern "C" void syscall_entry();
extern "C" [[noreturn]] void restore_trap_frame_and_iretq(TrapFrame* tf);
extern "C" [[noreturn]] void restore_kernel_trap_frame_and_iretq(TrapFrame* tf);
extern "C" [[noreturn]] void reset_kernel_stack_and_jump(std::uint64_t kernel_stack_top, void (*fn)());

extern "C" [[noreturn]] void handleSyscallTrap(TrapFrame* tf);
extern "C" [[noreturn]] void handleTrap(TrapFrame* tf);

} // namespace oz
