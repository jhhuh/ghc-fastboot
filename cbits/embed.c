#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <limits.h>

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

/* --------------------------------------------------------------------------
   Self-embed: capture snapshot and embed into the running binary.
   Used by snapshotPoint for automatic one-step setup.

   Linux won't let us write to a running executable (ETXTBSY), so we:
   1. Resolve /proc/self/exe to the real path
   2. Write exe + snapshot to a temp file in the same directory
   3. rename() the temp over the original (atomic on same filesystem)
   -------------------------------------------------------------------------- */

int fastboot_embed_self(const char *snapshot_path) {
    /* Resolve the real path of the running binary */
    char exe_path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len < 0) {
        perror("fastboot_embed_self: readlink /proc/self/exe");
        return -1;
    }
    exe_path[len] = '\0';

    /* Create temp file in the same directory (for atomic rename) */
    char tmp_path[PATH_MAX];
    snprintf(tmp_path, sizeof(tmp_path), "%s.fastboot.tmp", exe_path);

    /* Preserve original file permissions */
    struct stat st;
    if (stat(exe_path, &st) < 0) {
        perror("fastboot_embed_self: stat");
        return -1;
    }

    /* Use fastboot_embed to create the combined file,
       but we need to output to tmp_path, not exe_path.fastboot.
       Re-implement the core logic here to control the output path. */
    FILE *exe = fopen(exe_path, "rb");
    if (!exe) {
        perror("fastboot_embed_self: open executable");
        return -1;
    }

    fseek(exe, 0, SEEK_END);
    long exe_size = ftell(exe);
    fseek(exe, 0, SEEK_SET);

    FILE *snap = fopen(snapshot_path, "rb");
    if (!snap) {
        perror("fastboot_embed_self: open snapshot");
        fclose(exe);
        return -1;
    }

    fseek(snap, 0, SEEK_END);
    long snap_size = ftell(snap);
    fseek(snap, 0, SEEK_SET);

    FILE *out = fopen(tmp_path, "wb");
    if (!out) {
        perror("fastboot_embed_self: create temp file");
        fclose(exe); fclose(snap);
        return -1;
    }

    /* Copy executable */
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), exe)) > 0) {
        if (fwrite(buf, 1, n, out) != n) goto fail;
    }
    fclose(exe);

    /* Page-align snapshot offset */
    long page_size = sysconf(_SC_PAGESIZE);
    long snapshot_offset = (exe_size + page_size - 1) & ~(page_size - 1);

    /* Padding */
    if (snapshot_offset > exe_size) {
        long pad = snapshot_offset - exe_size;
        char zeros[4096];
        memset(zeros, 0, sizeof(zeros));
        while (pad > 0) {
            size_t chunk = (size_t)(pad < (long)sizeof(zeros) ? pad : (long)sizeof(zeros));
            if (fwrite(zeros, 1, chunk, out) != chunk) goto fail;
            pad -= (long)chunk;
        }
    }

    /* Append snapshot */
    while ((n = fread(buf, 1, sizeof(buf), snap)) > 0) {
        if (fwrite(buf, 1, n, out) != n) goto fail;
    }
    fclose(snap);

    /* Append footer */
    EmbedFooter footer;
    footer.snapshot_offset = (uint64_t)snapshot_offset;
    footer.snapshot_size   = (uint64_t)snap_size;
    footer.magic           = FASTBOOT_MAGIC;
    if (fwrite(&footer, sizeof(footer), 1, out) != 1) goto fail;

    fclose(out);

    /* Restore original permissions */
    chmod(tmp_path, st.st_mode);

    /* Atomic rename over the original */
    if (rename(tmp_path, exe_path) < 0) {
        perror("fastboot_embed_self: rename");
        unlink(tmp_path);
        return -1;
    }

    fprintf(stderr, "fastboot: snapshot embedded into %s (%ld + %ld bytes)\n",
            exe_path, exe_size, snap_size);

    return 0;

fail:
    perror("fastboot_embed_self: write error");
    fclose(out);
    unlink(tmp_path);
    return -1;
}
