#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

int fastboot_restore(const char *path,
                     uint64_t *out_ip, uint64_t *out_sp) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;

    SnapshotHeader header;
    if (read(fd, &header, sizeof(header)) != sizeof(header)) {
        close(fd);
        return -1;
    }

    if (header.magic != FASTBOOT_MAGIC) {
        fprintf(stderr, "fastboot_restore: bad magic\n");
        close(fd);
        return -1;
    }

    // TODO: read regions, mmap them, apply relocations
    *out_ip = header.entry_point;
    *out_sp = header.stack_pointer;

    close(fd);
    return 0;
}

int fastboot_restore_embedded(uint64_t *out_ip, uint64_t *out_sp) {
    int fd = open("/proc/self/exe", O_RDONLY);
    if (fd < 0) return -1;

    off_t file_size = lseek(fd, 0, SEEK_END);
    if (file_size < (off_t)sizeof(EmbedFooter)) {
        close(fd);
        return -1;
    }

    lseek(fd, file_size - sizeof(EmbedFooter), SEEK_SET);
    EmbedFooter footer;
    if (read(fd, &footer, sizeof(footer)) != sizeof(footer)) {
        close(fd);
        return -1;
    }

    if (footer.magic != FASTBOOT_MAGIC) {
        close(fd);
        return -1;  // no embedded snapshot
    }

    /* Seek to the embedded snapshot and read its header */
    lseek(fd, (off_t)footer.snapshot_offset, SEEK_SET);

    SnapshotHeader header;
    if (read(fd, &header, sizeof(header)) != sizeof(header)) {
        fprintf(stderr, "fastboot_restore_embedded: failed to read snapshot header\n");
        close(fd);
        return -1;
    }

    if (header.magic != FASTBOOT_MAGIC) {
        fprintf(stderr, "fastboot_restore_embedded: bad snapshot magic\n");
        close(fd);
        return -1;
    }

    /* TODO: read regions, mmap them, apply relocations */
    *out_ip = header.entry_point;
    *out_sp = header.stack_pointer;

    close(fd);
    return 0;
}
