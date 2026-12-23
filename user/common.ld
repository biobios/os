ENTRY(_start)

SECTIONS {
    . = 0x400000; /* Load address, common for x86_64 executables */
    
    .text : {
        *(.text .text.*)
    }
    
    .rodata : {
        *(.rodata .rodata.*)
    }
    
    .oz_manifest : {
        KEEP(*(.oz_manifest))
    }

    .ktest_suites : ALIGN(16) {
        __ktest_suites_start = .;
        KEEP(*(.ktest_suites))
        KEEP(*(.ktest_suites.*))
        __ktest_suites_end = .;
    }

    .data : {
        *(.data .data.*)
    }
    
    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    }
}
