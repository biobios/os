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

    .init_array : ALIGN(8) {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        __init_array_end = .;
    }

    .data : {
        *(.data .data.*)
    }
    
    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    }
}
