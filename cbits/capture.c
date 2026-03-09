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
        regions[count].file_offset = 0;  /* filled in below */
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

    /* Calculate page-aligned file offsets for each region.
       Each region's data must start at a page-aligned offset in the file
       so we can mmap it directly at restore time (zero memcpy). */
    long page_size = sysconf(_SC_PAGESIZE);
    uint64_t metadata_size = sizeof(SnapshotHeader)
                           + (uint64_t)n_regions * sizeof(SnapshotRegion);
    uint64_t file_pos = metadata_size;
    uint64_t total_data = 0;

    for (int i = 0; i < n_regions; i++) {
        /* Align to page boundary */
        file_pos = (file_pos + (uint64_t)page_size - 1)
                 & ~((uint64_t)page_size - 1);
        regions[i].file_offset = file_pos;
        file_pos += regions[i].size;
        total_data += regions[i].size;
    }

    /* Build header */
    SnapshotHeader header;
    memset(&header, 0, sizeof(header));
    header.magic = FASTBOOT_MAGIC;
    header.version = FASTBOOT_VERSION_V1;
    header.flags = SNAPSHOT_FLAG_PROCESS;
    header.n_regions = (uint32_t)n_regions;
    header.n_relocations = 0;
    header.entry_point = (uint64_t)(uintptr_t)&g_snapshot_env;
    header.stack_pointer = 0;
    header.text_base = fastboot_get_text_base();
    header.data_offset = regions[0].file_offset;
    header.data_size = total_data;
    header.uncompressed_size = total_data;

    /* Write snapshot file */
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "fastboot_capture_process: cannot open %s: %s\n",
                path, strerror(errno));
        return -1;
    }

    if (write(fd, &header, sizeof(header)) != sizeof(header)) goto fail_fd;
    if (write(fd, regions, (size_t)n_regions * sizeof(SnapshotRegion))
        != (ssize_t)((size_t)n_regions * sizeof(SnapshotRegion))) goto fail_fd;

    /* Write each region's data at its page-aligned offset */
    for (int i = 0; i < n_regions; i++) {
        /* Seek to the page-aligned offset (pwrite would also work) */
        if (lseek(fd, (off_t)regions[i].file_offset, SEEK_SET) < 0)
            goto fail_fd;
        /* Write region data directly from live process memory */
        ssize_t written = write(fd, (void *)(uintptr_t)regions[i].addr,
                                regions[i].size);
        if (written != (ssize_t)regions[i].size) goto fail_fd;
    }

    close(fd);

    fprintf(stderr, "fastboot_capture_process: wrote %d regions (%lu bytes) to %s\n",
            n_regions, (unsigned long)total_data, path);
    return 0;

fail_fd:
    fprintf(stderr, "fastboot_capture_process: write error: %s\n", strerror(errno));
    close(fd);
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

/* --------------------------------------------------------------------------
   snapshotPoint: transparent snapshot point.

   Like Debug.Trace — insert anywhere, no visible effect on the program.
   First run (no snapshot):  capture process state to <exe>.fastboot.snap,
                             then _exit(0).
   Later runs (with embedded or sidecar snapshot): constructor already
   restored before hs_init() → this function is a no-op.

   The snapshot file can be embedded into the binary at build time:
     fastboot-embed <exe> <exe>.fastboot.snap
   -------------------------------------------------------------------------- */

void fastboot_snapshot_point(void) {
    /* Resolve the binary name (without directory) */
    char exe_path[4096];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len < 0) {
        fprintf(stderr, "fastboot: cannot resolve /proc/self/exe\n");
        return;
    }
    exe_path[len] = '\0';

    /* Extract basename */
    const char *basename = exe_path;
    for (const char *p = exe_path; *p; p++)
        if (*p == '/') basename = p + 1;

    /* Snapshot path: ./<basename>.fastboot.snap (current directory) */
    char snap_path[4096];
    snprintf(snap_path, sizeof(snap_path), "%s.fastboot.snap", basename);

    if (fastboot_setjmp(g_snapshot_env) == 0) {
        /* First call: capture process state */
        int ret = fastboot_capture_process(snap_path);
        if (ret != 0) {
            fprintf(stderr, "fastboot: snapshot capture failed\n");
            return;
        }

        fprintf(stderr, "fastboot: snapshot saved to %s\n"
                        "fastboot: embed with: fastboot-embed %s %s\n",
                        snap_path, exe_path, snap_path);
        _exit(0);
    }
    /* Restored from snapshot — continue as if nothing happened */
}

/* Legacy per-expression capture (still used by frozen) */
int fastboot_capture(const char *path, void *root,
                     uint64_t ip, uint64_t sp) {
    (void)path; (void)root; (void)ip; (void)sp;
    fprintf(stderr, "fastboot_capture: legacy stub (use freeze.c instead)\n");
    return -1;
}
