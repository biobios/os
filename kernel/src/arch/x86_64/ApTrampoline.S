// Relocatable x86_64 AP startup trampoline (16-bit Real -> 32-bit Protected -> 64-bit Long Mode).
// Placed in .rodata and copied to a 4 KiB page below 1 MiB (e.g. 0x8000).
// Contains ZERO link-time relocations inside [ap_trampoline_start, ap_trampoline_end).
// Mailbox layout starts at offset 0x800 from trampoline physical base (P):
//   0x800 (u32): trampoline_phys (P)
//   0x804 (u32): cr3_phys (&s_ap_trampoline_pml4 physical)
//   0x808 (u64): master_cr3_phys (getMasterPML4() physical)
//   0x810 (u64): kernel_stack_top (16-byte aligned)
//   0x818 (u64): entry_addr (&ap_high_entry)
//   0x820 (u32): cpu_id
//   0x824 (u32): ap_entered (AP writes 1 upon entering 64-bit mode)
//   0x828 (6B+2B): gdtr { limit=31, base=P+0x830 }
//   0x830 (32B): temp_gdt[4] (0x08=32-bit code, 0x10=flat data, 0x18=64-bit code)
//   0x850 (6B+2B): pm32_far_ptr { P + (pm32 - start), 0x08 }
//   0x858 (6B+2B): lm64_far_ptr { P + (lm64 - start), 0x18 }

.section .rodata
.align 16

.global ap_trampoline_start
.global ap_trampoline_pm32
.global ap_trampoline_lm64
.global ap_trampoline_end

.code16
ap_trampoline_start:
    cli
    cld
    movw %cs, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss

    // Load trampoline physical base P (also used as base register in 32-bit and 64-bit modes)
    movl 0x800, %ebx

    // Load temporary GDT (descriptor holds absolute 32-bit linear base P + 0x830)
    lgdtl 0x828

    // Enable Protected Mode (CR0.PE = 1)
    movl %cr0, %eax
    orl $0x1, %eax
    movl %eax, %cr0

    // Far jump to 32-bit Protected Mode entry
    ljmpl *0x850

.align 16
.code32
ap_trampoline_pm32:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    xorw %ax, %ax
    movw %ax, %fs
    movw %ax, %gs

    // Enable PAE (CR4.PAE = bit 5)
    movl %cr4, %eax
    orl $(1 << 5), %eax
    movl %eax, %cr4

    // Load temporary trampoline PML4 (identity low 4 GiB + higher-half kernel)
    movl 0x804(%ebx), %eax
    movl %eax, %cr3

    // Enable IA32_EFER.LME (bit 8) and IA32_EFER.NXE (bit 11) BEFORE enabling paging
    movl $0xC0000080, %ecx
    rdmsr
    orl $((1 << 8) | (1 << 11)), %eax
    wrmsr

    // Enable Paging (CR0.PG = bit 31) -> enters IA-32e compatibility mode
    movl %cr0, %eax
    orl $(1 << 31), %eax
    movl %eax, %cr0

    // Far jump to 64-bit Long Mode entry
    ljmpl *0x858(%ebx)

.align 16
.code64
ap_trampoline_lm64:
    movl %ebx, %ebx             // Zero-extend %ebx -> %rbx = trampoline physical base P
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    xorw %ax, %ax
    movw %ax, %fs
    movw %ax, %gs

    // Notify BSP that SIPI successfully entered 64-bit Long Mode
    movl $1, 0x824(%rbx)

    // Switch to AP's higher-half 16-byte aligned kernel stack and jump to ap_high_entry
    movq 0x810(%rbx), %rsp
    movl 0x820(%rbx), %edi      // arg0 = cpu_id
    movq 0x808(%rbx), %rsi      // arg1 = master_cr3_phys
    movq 0x818(%rbx), %rax      // &ap_high_entry
    xorl %ebp, %ebp
    jmp *%rax

ap_trampoline_end:

.section .text
.align 16
.code64
.global ap_high_entry
ap_high_entry:
    // Immediately switch to master PML4 (drops low 4 GiB identity map)
    movq %rsi, %cr3
    xorl %ebp, %ebp
    call ap_main                // System V ABI: pushes retaddr -> RSP % 16 == 8
1:  cli
    hlt
    jmp 1b
