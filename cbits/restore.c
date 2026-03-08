#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

/* Custom setjmp/longjmp without PTR_MANGLE (see setjmp_raw.S) */
extern void fastboot_longjmp(uint64_t *buf, int val) __attribute__((noreturn));
#include <sys/stat.h>

/* --------------------------------------------------------------------------
   Per-expression snapshot restore (used by thaw.c, kept for compatibility)
   -------------------------------------------------------------------------- */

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
        return -1;  /* no embedded snapshot */
    }

    lseek(fd, (off_t)footer.snapshot_offset, SEEK_SET);

    SnapshotHeader header;
    if (read(fd, &header, sizeof(header)) != sizeof(header)) {
        close(fd);
        return -1;
    }

    if (header.magic != FASTBOOT_MAGIC) {
        close(fd);
        return -1;
    }

    *out_ip = header.entry_point;
    *out_sp = header.stack_pointer;

    close(fd);
    return 0;
}

/* --------------------------------------------------------------------------
   Process-level snapshot restore

   This is the core of Task 12. The flow:
   1. Read snapshot from file (or embedded in binary)
   2. Allocate a temporary stack (we can't be on the original stack
      when we MAP_FIXED over it)
   3. Switch to temp stack
   4. mmap all saved regions at their original addresses (MAP_FIXED)
   5. longjmp to the saved jmp_buf (now valid because BSS was restored)
   -------------------------------------------------------------------------- */

/* Data passed from the constructor to the restore function running
   on the temporary stack. Allocated with mmap so it survives stack switch. */
typedef struct {
    SnapshotHeader header;
    SnapshotRegion *regions;
    uint8_t        *data;       /* all region data concatenated */
} RestoreContext;

/* This function runs on the temporary stack. It must not return. */
static void __attribute__((noreturn, used))
do_restore(RestoreContext *ctx) {
    /* Restore all memory regions at their original virtual addresses */
    for (uint32_t i = 0; i < ctx->header.n_regions; i++) {
        void *target = (void *)(uintptr_t)ctx->regions[i].addr;
        uint64_t size = ctx->regions[i].size;
        uint8_t *src = ctx->data + ctx->regions[i].offset;

        /* Create a writable mapping at the target address.
           MAP_FIXED replaces whatever was there. */
        void *mapped = mmap(target, size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                            -1, 0);
        if (mapped == MAP_FAILED) {
            const char msg[] = "fastboot: MAP_FIXED failed during restore\n";
            write(2, msg, sizeof(msg) - 1);
            _exit(1);
        }

        /* Copy saved data */
        memcpy(target, src, size);

        /* Restore original permissions */
        if (ctx->regions[i].perms != (PROT_READ | PROT_WRITE)) {
            mprotect(target, size, ctx->regions[i].perms);
        }
    }

    /* The original BSS segment is now restored. The global g_snapshot_env
       (in capture.c, at the address stored in header.entry_point) is valid.
       longjmp to resume at the snapshot point. */
    uint64_t *env = (uint64_t *)(uintptr_t)ctx->header.entry_point;
    fastboot_longjmp(env, 1);
    __builtin_unreachable();
}

/* Read a process-level snapshot from an fd and restore it.
   This function does not return on success. */
static int restore_process_from_fd(int fd, off_t snapshot_start,
                                   off_t file_size) {
    /* mmap the entire binary file. We can't mmap just the snapshot section
       because mmap's offset must be page-aligned and the snapshot is
       appended at an arbitrary offset. The kernel lazily pages in only
       the pages we actually touch. */
    uint8_t *file_map = mmap(NULL, (size_t)file_size, PROT_READ,
                             MAP_PRIVATE, fd, 0);
    if (file_map == MAP_FAILED) return -1;
    close(fd);

    uint8_t *snap = file_map + snapshot_start;

    /* Parse header from mmap'd view */
    SnapshotHeader *header = (SnapshotHeader *)snap;
    if (header->magic != FASTBOOT_MAGIC)
        return -1;
    if (!(header->flags & SNAPSHOT_FLAG_PROCESS))
        return -1;

    uint32_t n_regions = header->n_regions;
    if (n_regions == 0 || n_regions > 256)
        return -1;

    /* Pointers into the mmap'd view */
    SnapshotRegion *regions = (SnapshotRegion *)(snap + sizeof(SnapshotHeader));
    uint8_t *data = snap + header->data_offset;

    /* Build context on mmap'd anonymous memory (survives stack switch) */
    size_t ctx_alloc = sizeof(RestoreContext);
    void *ctx_mem = mmap(NULL, ctx_alloc,
                         PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ctx_mem == MAP_FAILED) return -1;

    RestoreContext *ctx = (RestoreContext *)ctx_mem;
    ctx->header = *header;
    ctx->regions = regions;
    ctx->data = data;

    /* Allocate a temporary stack. We need to be off the original stack
       before we MAP_FIXED over it. */
    size_t temp_stack_size = 64 * 1024;
    void *temp_stack = mmap(NULL, temp_stack_size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (temp_stack == MAP_FAILED) {
        munmap(ctx_mem, ctx_alloc);
        return -1;
    }

    /* Stack grows downward — top is at base + size */
    void *temp_stack_top = (uint8_t *)temp_stack + temp_stack_size;

    /* Switch to temp stack and call do_restore.
       We pass ctx as the first argument (rdi on x86_64). */
#if defined(__x86_64__)
    __asm__ volatile (
        "mov %0, %%rsp\n\t"
        "mov %1, %%rdi\n\t"
        "call do_restore\n\t"
        : : "r"(temp_stack_top), "r"(ctx) : "memory"
    );
#elif defined(__aarch64__)
    __asm__ volatile (
        "mov sp, %0\n\t"
        "mov x0, %1\n\t"
        "bl do_restore\n\t"
        : : "r"(temp_stack_top), "r"(ctx) : "memory"
    );
#else
#error "Unsupported architecture for process-level snapshot"
#endif

    __builtin_unreachable();
}

/* --------------------------------------------------------------------------
   GCC constructor: runs before main() / hs_init().
   Checks for an embedded process-level snapshot and restores it.
   -------------------------------------------------------------------------- */

__attribute__((constructor(101)))
void fastboot_early_init(void) {
    /* Check for embedded snapshot in /proc/self/exe */
    int fd = open("/proc/self/exe", O_RDONLY);
    if (fd < 0) return;

    off_t file_size = lseek(fd, 0, SEEK_END);
    if (file_size < (off_t)sizeof(EmbedFooter)) {
        close(fd);
        return;
    }

    EmbedFooter footer;
    if (pread(fd, &footer, sizeof(footer),
              file_size - sizeof(EmbedFooter)) != sizeof(EmbedFooter)) {
        close(fd);
        return;
    }

    if (footer.magic != FASTBOOT_MAGIC) {
        close(fd);
        return;  /* no embedded snapshot */
    }

    /* Read the snapshot header to check if it's a process snapshot */
    SnapshotHeader header;
    if (pread(fd, &header, sizeof(header),
              (off_t)footer.snapshot_offset) != sizeof(header)) {
        close(fd);
        return;
    }

    if (header.magic != FASTBOOT_MAGIC ||
        !(header.flags & SNAPSHOT_FLAG_PROCESS)) {
        close(fd);
        return;  /* not a process snapshot, let normal startup proceed */
    }

    /* This is a process-level snapshot — restore it.
       This call does not return on success. */
    restore_process_from_fd(fd, (off_t)footer.snapshot_offset, file_size);

    /* If we get here, restore failed */
    close(fd);
    fprintf(stderr, "fastboot: process snapshot restore failed, "
                    "falling back to normal startup\n");
}
