#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

int fastboot_embed(const char *exe_path, const char *snapshot_path) {
    FILE *exe = fopen(exe_path, "rb");
    if (!exe) {
        perror("fastboot_embed: open executable");
        return -1;
    }

    fseek(exe, 0, SEEK_END);
    long exe_size = ftell(exe);
    fseek(exe, 0, SEEK_SET);

    FILE *snap = fopen(snapshot_path, "rb");
    if (!snap) {
        perror("fastboot_embed: open snapshot");
        fclose(exe);
        return -1;
    }

    fseek(snap, 0, SEEK_END);
    long snap_size = ftell(snap);
    fseek(snap, 0, SEEK_SET);

    char out_path[4096];
    snprintf(out_path, sizeof(out_path), "%s.fastboot", exe_path);

    FILE *out = fopen(out_path, "wb");
    if (!out) {
        perror("fastboot_embed: create output");
        fclose(exe);
        fclose(snap);
        return -1;
    }

    /* Copy executable */
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), exe)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            perror("fastboot_embed: write exe data");
            fclose(exe); fclose(snap); fclose(out);
            return -1;
        }
    }
    fclose(exe);

    /* Page-align the snapshot offset so that mmap offsets within the
       snapshot remain page-aligned in the combined file. */
    long page_size = sysconf(_SC_PAGESIZE);
    long snapshot_offset = (exe_size + page_size - 1) & ~(page_size - 1);

    /* Write padding zeros to reach the page-aligned offset */
    if (snapshot_offset > exe_size) {
        long pad = snapshot_offset - exe_size;
        char zeros[4096];
        memset(zeros, 0, sizeof(zeros));
        while (pad > 0) {
            size_t chunk = (size_t)(pad < (long)sizeof(zeros) ? pad : (long)sizeof(zeros));
            if (fwrite(zeros, 1, chunk, out) != chunk) {
                perror("fastboot_embed: write padding");
                fclose(snap); fclose(out);
                return -1;
            }
            pad -= (long)chunk;
        }
    }

    /* Append snapshot */
    while ((n = fread(buf, 1, sizeof(buf), snap)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            perror("fastboot_embed: write snapshot data");
            fclose(snap); fclose(out);
            return -1;
        }
    }
    fclose(snap);

    /* Append footer */
    EmbedFooter footer;
    footer.snapshot_offset = (uint64_t)snapshot_offset;
    footer.snapshot_size   = (uint64_t)snap_size;
    footer.magic           = FASTBOOT_MAGIC;
    if (fwrite(&footer, sizeof(footer), 1, out) != 1) {
        perror("fastboot_embed: write footer");
        fclose(out);
        return -1;
    }

    fclose(out);

    /* Make output executable */
    chmod(out_path, 0755);

    fprintf(stderr, "fastboot_embed: %s + %s -> %s (%ld + %ld + %zu bytes)\n",
            exe_path, snapshot_path, out_path,
            exe_size, snap_size, sizeof(EmbedFooter));

    return 0;
}
