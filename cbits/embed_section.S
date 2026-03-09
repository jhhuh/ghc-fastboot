/* Loadable ELF section for embedded snapshot data.
   BFD linker places this in a PT_LOAD segment.
   Post-build: objcopy --update-section to replace with real data.
   The linker generates __start_fastboot / __stop_fastboot symbols. */
    .section fastboot, "aw", @progbits
    .balign 4096
    .globl _fastboot_section_anchor
_fastboot_section_anchor:
    /* Placeholder: 128 bytes zeros = invalid header (magic != FASTBOOT_MAGIC) */
    .fill 128, 1, 0
    .balign 4096
