ENTRY(init)

KERNEL_PHYS_BASE = 0x00100000;
KERNEL_VIRT_BASE = 0xFFFFFFFF80100000;
OFFSET = KERNEL_VIRT_BASE - KERNEL_PHYS_BASE;

PHDRS
{
    text   PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data   PT_LOAD FLAGS(6);
}

SECTIONS
{
    . = KERNEL_VIRT_BASE;

    __kernel_virt_start = .;
    __kernel_phys_start = . - OFFSET;

    .boot ALIGN(4K) : AT(ADDR(.boot) - OFFSET)
    {
        __boot_start = .;
        *(.boot .boot.*)
        . = ALIGN(4K);
        __boot_end = .;
    } :text

    .text ALIGN(4K) : AT(ADDR(.text) - OFFSET)
    {
        __text_start = .;
        *(.text .text.*)
        . = ALIGN(4K);
        __text_end = .;
    } :text

    .rodata ALIGN(4K) : AT(ADDR(.rodata) - OFFSET)
    {
        __rodata_start = .;
        *(.rodata .rodata.*)
        . = ALIGN(4K);
        __rodata_end = .;
    } :rodata

    .data ALIGN(4K) : AT(ADDR(.data) - OFFSET)
    {
        __data_start = .;
        *(.data .data.*)
        . = ALIGN(4K);
        __data_end = .;
    } :data

    .bss ALIGN(4K) : AT(ADDR(.bss) - OFFSET)
    {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(4K);
        __bss_end = .;
    } :data

    __kernel_virt_end = .;
    __kernel_phys_end = . - OFFSET;

    /DISCARD/ :
    {
        *(.comment)
        *(.eh_frame)
        *(.note.*)
        *(.init_array .init_array.*)
    }
}
