#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

/* Force linker to include restore.o (which contains the
   fastboot_early_init constructor). Without this, the linker
   dead-strips the entire object file from static archives. */
extern void fastboot_early_init(void);
void *_fastboot_force_link_restore
    __attribute__((used)) = (void *)&fastboot_early_init;

/* Custom setjmp/longjmp without PTR_MANGLE (see setjmp_raw.S).
   glibc's setjmp XORs saved pointers with a per-process random cookie,
   which breaks cross-process restore. */
extern int  fastboot_setjmp(uint64_t *buf);
extern void fastboot_longjmp(uint64_t *buf, int val) __attribute__((noreturn));

/* Buffer for fastboot_setjmp — lives in BSS, captured with the data segment.
   After restore, BSS is mmap'd back at its original address, so this
   buffer becomes valid again and we can longjmp to it. */
#define FASTBOOT_JMP_BUF_SIZE 32  /* 8 * uint64_t on x86_64, more on aarch64 */
static uint64_t g_snapshot_env[FASTBOOT_JMP_BUF_SIZE];

/* --------------------------------------------------------------------------
   /proc/self/maps parsing
   -------------------------------------------------------------------------- */

static int parse_maps_line(const char *line,
                           uint64_t *start, uint64_t *end,
                           uint32_t *perms, char *pathname, size_t pathlen) {
    unsigned long s, e;
    char r, w, x, p;
    unsigned long offset;
    unsigned int dev_major, dev_minor;
    unsigned long inode;

    (void)pathlen;

    int n = sscanf(line, "%lx-%lx %c%c%c%c %lx %x:%x %lu %255s",
                   &s, &e, &r, &w, &x, &p,
                   &offset, &dev_major, &dev_minor, &inode, pathname);

    if (n < 10) return -1;
    if (n < 11) pathname[0] = '\0';

    *start = s;
    *end = e;
    *perms = 0;
    if (r == 'r') *perms |= PROT_READ;
    if (w == 'w') *perms |= PROT_WRITE;
    if (x == 'x') *perms |= PROT_EXEC;

    return 0;
}

static int read_maps(SnapshotRegion *regions, int max_regions) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;

    char line[512];
    char pathname[256];
    int count = 0;

    while (fgets(line, sizeof(line), f) && count < max_regions) {
        uint64_t start, end;
        uint32_t perms;
        pathname[0] = '\0';

        if (parse_maps_line(line, &start, &end, &perms, pathname, sizeof(pathname)) < 0)
            continue;

        /* Skip kernel-managed regions */
        if (strcmp(pathname, "[vdso]") == 0) continue;
        if (strcmp(pathname, "[vsyscall]") == 0) continue;
        if (strcmp(pathname, "[vvar]") == 0) continue;

        /* Skip file-backed read-only mappings (shared libs, binary code).
           These are already present from the ELF loader. */
        if (pathname[0] == '/' && !(perms & PROT_WRITE)) continue;

        /* Skip read-only anonymous mappings — nothing to restore */
        if (pathname[0] == '\0' && !(perms & PROT_WRITE)) continue;

        regions[count].addr = start;
        regions[count].size = end - start;
        regions[count].perms = perms;
        regions[count].offset = 0;  /* filled in below */
        count++;
    }

    fclose(f);
    return count;
}

/* --------------------------------------------------------------------------
   Process-level capture: dump all writable regions to a snapshot file.
   -------------------------------------------------------------------------- */

static int fastboot_capture_process(const char *path) {
    SnapshotRegion regions[256];
    int n_regions = read_maps(regions, 256);
    if (n_regions < 0) {
        fprintf(stderr, "fastboot_capture_process: read_maps failed\n");
        return -1;
    }

    /* Calculate data offsets and total size */
    uint64_t data_offset = sizeof(SnapshotHeader)
                         + (uint64_t)n_regions * sizeof(SnapshotRegion);
    uint64_t total_data = 0;

    for (int i = 0; i < n_regions; i++) {
        regions[i].offset = (uint32_t)total_data;
        total_data += regions[i].size;
    }

    /* Build header */
    SnapshotHeader header;
    memset(&header, 0, sizeof(header));
    header.magic = FASTBOOT_MAGIC;
    header.version = FASTBOOT_VERSION;
    header.flags = SNAPSHOT_FLAG_PROCESS;
    header.n_regions = (uint32_t)n_regions;
    header.n_relocations = 0;
    header.entry_point = (uint64_t)(uintptr_t)&g_snapshot_env;
    header.stack_pointer = 0;
    header.text_base = fastboot_get_text_base();
    header.data_offset = data_offset;
    header.data_size = total_data;
    header.uncompressed_size = total_data;

    /* Write snapshot file */
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "fastboot_capture_process: cannot open %s: %s\n",
                path, strerror(errno));
        return -1;
    }

    if (fwrite(&header, sizeof(header), 1, f) != 1) goto fail;
    if (fwrite(regions, sizeof(SnapshotRegion), n_regions, f) != (size_t)n_regions)
        goto fail;

    /* Write region data — read directly from live process memory */
    for (int i = 0; i < n_regions; i++) {
        if (fwrite((void *)(uintptr_t)regions[i].addr,
                   1, regions[i].size, f) != regions[i].size)
            goto fail;
    }

    fclose(f);

    fprintf(stderr, "fastboot_capture_process: wrote %d regions (%lu bytes) to %s\n",
            n_regions, (unsigned long)total_data, path);
    return 0;

fail:
    fprintf(stderr, "fastboot_capture_process: write error: %s\n", strerror(errno));
    fclose(f);
    return -1;
}

/* --------------------------------------------------------------------------
   snapshotHere: setjmp + capture.
   Returns 0 on first call (after capture), 1 on restore.
   -------------------------------------------------------------------------- */

int fastboot_snapshot_here(const char *path) {
    if (fastboot_setjmp(g_snapshot_env) == 0) {
        /* First call: capture process state */
        int ret = fastboot_capture_process(path);
        if (ret != 0) return -1;
        return 0;  /* captured successfully */
    } else {
        /* Restored from snapshot — execution resumes here */
        return 1;
    }
}

/* Legacy per-expression capture (still used by frozen) */
int fastboot_capture(const char *path, void *root,
                     uint64_t ip, uint64_t sp) {
    (void)path; (void)root; (void)ip; (void)sp;
    fprintf(stderr, "fastboot_capture: legacy stub (use freeze.c instead)\n");
    return -1;
}
