/* Place fastboot section after .bss in its own LOAD segment.
   This ensures objcopy --update-section can expand it without
   overlapping .bss or other data sections.
   SUBALIGN(4096) ensures internal alignment for mmap/mremap. */
SECTIONS {
  fastboot ALIGN(CONSTANT(MAXPAGESIZE)) : SUBALIGN(4096) { *(fastboot) }
} INSERT AFTER .bss;
