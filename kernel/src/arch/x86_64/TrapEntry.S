.section .text

.set USER_DS_SEL,      0x23
.set USER_CS_SEL,      0x2B
.set TRAP_NUM_SYSCALL, 0x100

.global syscall_entry
syscall_entry:
    swapgs                                  // GS_BASE = &CpuLocal (FMASK clears TF/IF/DF/NT)
    movq %rsp, %gs:0                        // CpuLocal::scratch_user_rsp = user_rsp
    movq %gs:16, %rsp                       // rsp = &current->trap_frame + 1 (offset 176)

    // Hardware interrupt-compatible frame (offset 176 -> 120)
    pushq $USER_DS_SEL                      // ss         (168)
    pushq %gs:0                             // rsp        (160)
    pushq %r11                              // rflags     (152)
    pushq $USER_CS_SEL                      // cs         (144)
    pushq %rcx                              // rip        (136)
    pushq $0                                // error_code (128)
    pushq $TRAP_NUM_SYSCALL                 // trap_num   (120)

    // All 15 general purpose registers (offset 120 -> 0)
    pushq %rax                              // 112
    pushq %rbx                              // 104
    pushq %rcx                              //  96
    pushq %rdx                              //  88
    pushq %rsi                              //  80
    pushq %rdi                              //  72
    pushq %rbp                              //  64
    pushq %r8                               //  56
    pushq %r9                               //  48
    pushq %r10                              //  40
    pushq %r11                              //  32
    pushq %r12                              //  24
    pushq %r13                              //  16
    pushq %r14                              //   8
    pushq %r15                              //   0

    cld                                     // System V ABI requires DF=0
    movq %rsp, %rdi                         // arg0 = TrapFrame* (&current->trap_frame)
    movq %gs:8, %rsp                        // Switch to per-CPU single kernel stack top
    xorl %ebp, %ebp                         // End stack backtrace
    call handleSyscallTrap                  // [[noreturn]]
1:  cli
    hlt
    jmp 1b

.global trap_fatal_ist_entry
trap_fatal_ist_entry:
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    cld
    movq %rsp, %rdi                         // arg0 = TrapFrame*

    // Verify GS_BASE (0xC0000101) is canonical higher-half before entering C++
    movl $0xC0000101, %ecx
    rdmsr
    testl %edx, %edx
    js .L_ist_gs_ok
    swapgs
.L_ist_gs_ok:
    andq $-16, %rsp                         // Keep dedicated IST stack, align 16B
    xorl %ebp, %ebp
    call handleTrap                         // [[noreturn]]
1:  cli
    hlt
    jmp 1b

.global trap_common_entry
trap_common_entry:
    // Entry stack: (%rsp) = trap_num (120), 8(%rsp) = error_code (128),
    //              16(%rsp) = rip (136), 24(%rsp) = cs (144)
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    cld                                     // Exceptions/IRQs do not clear DF
    movq %rsp, %rdi                         // arg0 = TrapFrame*
    testb $3, 144(%rdi)                     // cs & 3 == 3?
    jz 2f
    swapgs                                  // Came from CPL == 3
    movq %gs:8, %rsp                        // User trap: switch to single kernel stack top
    jmp 3f
2:
    // Ring 0 trap: ensure GS_BASE points to kernel per-CPU area (defense in depth)
    movl $0xC0000101, %ecx
    rdmsr
    testl %edx, %edx
    js .L_common_gs_ok
    swapgs
.L_common_gs_ok:
    andq $-16, %rsp                         // Ring 0 trap: align current stack to 16 bytes
3:
    xorl %ebp, %ebp
    call handleTrap                         // [[noreturn]]
4:  cli
    hlt
    jmp 4b

.global restore_trap_frame_and_iretq
// rdi = TrapFrame* tf
restore_trap_frame_and_iretq:
    movq %rdi, %rsp                         // %rsp = &next->trap_frame (offset 0)
    swapgs                                  // GS_BASE = user_gs_base, KERNEL_GS_BASE = &CpuLocal
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp                          // skip trap_num (120) & error_code (128) -> rip (136)
    iretq

.global restore_kernel_trap_frame_and_iretq
// rdi = TrapFrame* tf (Ring 0 return; does NOT swapgs)
restore_kernel_trap_frame_and_iretq:
    movq %rdi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp
    iretq

.global reset_kernel_stack_and_jump
// rdi = kernel_stack_top (16-byte aligned), rsi = void (*fn)()
reset_kernel_stack_and_jump:
    movq %rdi, %rsp                         // RSP % 16 == 0
    xorl %ebp, %ebp
    call *%rsi                              // call pushes retaddr so fn sees RSP % 16 == 8
1:  cli
    hlt
    jmp 1b

// 256 IDT stubs
.altmacro

.macro TRAP_STUB_NOERR vec
.global trap_stub_\vec
trap_stub_\vec:
    pushq $0
    pushq $\vec
    jmp trap_common_entry
.endm

.macro TRAP_STUB_ERR vec
.global trap_stub_\vec
trap_stub_\vec:
    pushq $\vec
    jmp trap_common_entry
.endm

.macro TRAP_STUB_IST_NOERR vec
.global trap_stub_\vec
trap_stub_\vec:
    pushq $0
    pushq $\vec
    jmp trap_fatal_ist_entry
.endm

.macro TRAP_STUB_IST_ERR vec
.global trap_stub_\vec
trap_stub_\vec:
    pushq $\vec
    jmp trap_fatal_ist_entry
.endm

.macro GEN_TRAP_STUB vec
    .if (\vec == 8)
        TRAP_STUB_IST_ERR \vec
    .else
        .if (\vec == 2) || (\vec == 18)
            TRAP_STUB_IST_NOERR \vec
        .else
            .if (\vec == 10) || (\vec == 11) || (\vec == 12) || (\vec == 13) || (\vec == 14) || (\vec == 17) || (\vec == 21)
                TRAP_STUB_ERR \vec
            .else
                TRAP_STUB_NOERR \vec
            .endif
        .endif
    .endif
.endm

.macro GEN_STUB_PTR vec
    .quad trap_stub_\vec
.endm

.set v, 0
.rept 256
    GEN_TRAP_STUB %v
    .set v, v + 1
.endr

.section .rodata
.align 8
.global trap_stub_table
trap_stub_table:
.set v, 0
.rept 256
    GEN_STUB_PTR %v
    .set v, v + 1
.endr
