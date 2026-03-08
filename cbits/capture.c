#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

// Parse one line of /proc/self/maps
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

// Read /proc/self/maps and collect interesting regions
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

        // Skip non-interesting regions
        if (strcmp(pathname, "[vdso]") == 0) continue;
        if (strcmp(pathname, "[vsyscall]") == 0) continue;
        if (strcmp(pathname, "[vvar]") == 0) continue;
        // Skip file-backed read-only mappings (shared libraries, binary code)
        if (pathname[0] == '/' && !(perms & PROT_WRITE)) continue;

        regions[count].addr = start;
        regions[count].size = end - start;
        regions[count].perms = perms;
        regions[count].offset = 0;  // filled in later
        count++;
    }

    fclose(f);
    return count;
}

int fastboot_capture(const char *path, void *root,
                     uint64_t ip, uint64_t sp) {
    SnapshotRegion regions[256];
    int n_regions = read_maps(regions, 256);
    if (n_regions < 0) return -1;

    // TODO: filter with SOFT_DIRTY
    // TODO: serialize regions to file
    // TODO: compress with zstd
    // TODO: write header

    (void)path; (void)root; (void)ip; (void)sp;
    fprintf(stderr, "fastboot_capture: found %d writable regions\n", n_regions);
    return 0;
}
