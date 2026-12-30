extern "C" [[gnu::naked, noreturn]] void oz_smp_worker_trampoline() {
    __asm__ volatile(
        "pop %rax\n\t"
        "pop %rdi\n\t"
        "call *%rax\n\t"
        "1:\n\t"
        "pause\n\t"
        "jmp 1b\n\t"
    );
}
