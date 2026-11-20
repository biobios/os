#pragma once
#include <cstdint>

namespace oz {

// ユーザースレッドとカーネルのスタックを切り替えるためのコンテキスト
struct SyscallContext {
    std::uint64_t user_rsp;
    std::uint64_t kernel_rsp;
};

// システムコール突入時のユーザレジスタ退避フレーム (%rbp 基準)
struct SyscallFrame {
    std::uint64_t rdi; // 0(%rbp)
    std::uint64_t rsi; // 8(%rbp)
    std::uint64_t rdx; // 16(%rbp)
    std::uint64_t r10; // 24(%rbp)
    std::uint64_t r8;  // 32(%rbp)
    std::uint64_t r9;  // 40(%rbp)
    std::uint64_t r11; // 48(%rbp)
    std::uint64_t rcx; // 56(%rbp)
    std::uint64_t rbp; // 64(%rbp)
    std::uint64_t rsp; // 72(%rbp)
};

void initSyscall();
void setSyscallKernelStack(std::uint64_t rsp);

extern SyscallContext g_syscall_context;

} // namespace oz
