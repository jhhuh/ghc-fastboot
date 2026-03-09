#define _GNU_SOURCE
#include <link.h>

#include "fastboot.h"
#include <stdint.h>
#include <stdio.h>

/* --------------------------------------------------------------------------
   get_text_base — find the main executable's load address via dl_iterate_phdr.
   The main executable is identified by an empty dlpi_name.
   -------------------------------------------------------------------------- */

static int phdr_callback(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    uint64_t *result = (uint64_t *)data;

    // The main executable has an empty name
    if (info->dlpi_name == NULL || info->dlpi_name[0] == '\0') {
        *result = (uint64_t)info->dlpi_addr;
        return 1;  // stop iteration
    }
    return 0;
}

uint64_t fastboot_get_text_base(void) {
    uint64_t base = 0;
    dl_iterate_phdr(phdr_callback, &base);
    return base;
}

/* --------------------------------------------------------------------------
   apply_relocations — adjust code/data pointers by code_delta.

   All pointers into the binary (info tables, static closures) are offset
   from the binary's load base. Since ASLR shifts the entire binary by the
   same amount, a single delta suffices for both .text and .data pointers.
   -------------------------------------------------------------------------- */

void fastboot_apply_relocations(void *snapshot_base,
                                RelocationEntryV1 *relocs, uint32_t n_relocs,
                                int64_t code_delta) {
    if (code_delta == 0) return;

    for (uint32_t i = 0; i < n_relocs; i++) {
        if (relocs[i].type == RELOC_CODE_PTR) {
            uint64_t *ptr = (uint64_t *)((uint8_t *)snapshot_base + relocs[i].offset);
            *ptr = (uint64_t)((int64_t)*ptr + code_delta);
        }
    }
}
