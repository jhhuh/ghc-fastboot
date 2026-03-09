#define _GNU_SOURCE
#include "Rts.h"
#include "rts/storage/Block.h"
#include "rts/storage/GC.h"
#include "fastboot.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* --------------------------------------------------------------------------
   Read symbol table from snapshot (variable-length entries)
   -------------------------------------------------------------------------- */

typedef struct {
    uint64_t snap_addr;
    char    *name;
} LoadedSymbol;

static LoadedSymbol *read_symbol_table(FILE *f, uint64_t offset,
                                       uint32_t n_symbols) {
    if (n_symbols == 0) return NULL;

    LoadedSymbol *syms = calloc(n_symbols, sizeof(LoadedSymbol));
    fseek(f, offset, SEEK_SET);

    for (uint32_t i = 0; i < n_symbols; i++) {
        SymbolEntry entry;
        if (fread(&entry, sizeof(SymbolEntry), 1, f) != 1) {
            free(syms);
            return NULL;
        }
        syms[i].snap_addr = entry.snap_addr;

        /* Read name */
        size_t name_total = entry.name_len + 1;
        syms[i].name = malloc(name_total);
        if (fread(syms[i].name, 1, name_total, f) != name_total) {
            for (uint32_t j = 0; j <= i; j++) free(syms[j].name);
            free(syms);
            return NULL;
        }

        /* Skip padding to 8-byte boundary */
        size_t entry_size = sizeof(SymbolEntry) + name_total;
        size_t padded = (entry_size + 7) & ~(size_t)7;
        size_t pad = padded - entry_size;
        if (pad > 0) fseek(f, pad, SEEK_CUR);
    }

    return syms;
}

static void free_symbols(LoadedSymbol *syms, uint32_t n) {
    if (!syms) return;
    for (uint32_t i = 0; i < n; i++) free(syms[i].name);
    free(syms);
}

/* --------------------------------------------------------------------------
   Apply v2 relocations
   -------------------------------------------------------------------------- */

static int apply_v2_relocations(void *closure_data,
                                RelocationEntry *relocs, uint32_t n_relocs,
                                uintptr_t load_base,
                                uint64_t target_va,
                                int64_t code_delta,
                                LoadedSymbol *syms, uint32_t n_symbols,
                                int hash_matches) {
    for (uint32_t i = 0; i < n_relocs; i++) {
        RelocationEntry *r = &relocs[i];
        uint64_t *slot = (uint64_t *)((uint8_t *)closure_data + r->offset);

        switch (r->type) {
        case RELOC_INTERNAL:
        {
            if (load_base == target_va) {
                /* Mapped at target_va — pointer already correct, skip */
            } else if (target_va != 0) {
                /* Fixed VA mode but different address: single add */
                *slot = (uint64_t)((int64_t)*slot + (int64_t)(load_base - target_va));
            } else {
                /* Legacy buffer-relative mode */
                uintptr_t raw = (uintptr_t)*slot;
                uintptr_t tag = raw & TAG_MASK;
                uintptr_t off = raw & ~(uintptr_t)TAG_MASK;
                *slot = (uint64_t)(load_base + off + tag);
            }
            break;
        }

        case RELOC_CODE_PTR:
        case RELOC_STATIC:
        {
            if (code_delta == 0) {
                /* Same text base — pointer already correct, skip */
            } else if (hash_matches) {
                /* Same binary, different base — single add.
                   Tag bits preserved: code_delta is page-aligned. */
                *slot = (uint64_t)((int64_t)*slot + code_delta);
            } else {
                /* Different binary — resolve via symbol table */
                if (r->symbol_idx >= n_symbols) {
                    fprintf(stderr, "fastboot_thaw: reloc %u: bad symbol_idx %u\n",
                            i, r->symbol_idx);
                    return -1;
                }
                const char *name = syms[r->symbol_idx].name;
                void *resolved = dlsym(RTLD_DEFAULT, name);
                if (!resolved) {
                    fprintf(stderr, "fastboot_thaw: cannot resolve symbol '%s'\n",
                            name);
                    return -1;
                }
                uintptr_t tag = (uintptr_t)*slot & TAG_MASK;
                *slot = (uint64_t)((uintptr_t)resolved | tag);
            }
            break;
        }

        default:
            fprintf(stderr, "fastboot_thaw: unknown reloc type %u\n", r->type);
            return -1;
        }
    }
    return 0;
}

/* --------------------------------------------------------------------------
   mblock_address_space: the RTS pre-reserves a 1TB VA range at startup.
   HEAP_ALLOCED(p) is just a range check: begin <= p < end.
   We mmap within this range so the GC recognizes our closures.
   -------------------------------------------------------------------------- */

/* mblock_address_range declared in fastboot.h (guarded by RTS_H) */

/* --------------------------------------------------------------------------
   Initialize bdescr entries for manually-mmap'd megablocks.
   Bdescr(p) computes the bdescr address from pointer arithmetic,
   expecting them at the start of each megablock.
   -------------------------------------------------------------------------- */

/* Initialize bdescr for every block within every megablock.
   The GC uses Bdescr(p) which routes to the megablock containing p.
   Each block's bdescr must have valid flags/gen so the GC doesn't crash.
   We treat each megablock as a separate large object linked into
   oldest_gen->large_objects for simplicity. */
static void init_manual_bdescrs(void *mblock_base, StgWord n_mblocks,
                                StgWord total_data_size) {
    (void)total_data_size;
    for (StgWord m = 0; m < n_mblocks; m++) {
        void *mblock = (char *)mblock_base + m * MBLOCK_SIZE;
        StgWord n_blks = (m == 0) ? BLOCKS_PER_MBLOCK : (MBLOCK_SIZE / BLOCK_SIZE);
        StgPtr data_start = (m == 0) ? FIRST_BLOCK(mblock) : (StgPtr)mblock;

        /* Zero the entire bdescr array for this megablock */
        memset(mblock, 0, (m == 0) ? FIRST_BLOCK_OFF : (n_blks * BDESCR_SIZE));

        /* Initialize the head bdescr (block 0) — represents the whole megablock */
        bdescr *head = Bdescr(data_start);
        head->start = data_start;
        head->free = (StgPtr)((char *)data_start + n_blks * BLOCK_SIZE);
        head->blocks = n_blks;
        head->flags = BF_LARGE | BF_PINNED;
        head->gen_no = oldest_gen->no;
        head->gen = oldest_gen;

        /* Initialize remaining bdescrs in this megablock to point at head.
           GC may call Bdescr(p) for any p in any block — needs valid data. */
        for (StgWord b = 1; b < n_blks; b++) {
            StgPtr blk = (StgPtr)((char *)data_start + b * BLOCK_SIZE);
            bdescr *bd = Bdescr(blk);
            bd->start = data_start;    /* same start as head */
            bd->blocks = 0;            /* signals "part of a larger group" */
            bd->flags = BF_LARGE | BF_PINNED;
            bd->gen_no = oldest_gen->no;
            bd->gen = oldest_gen;
        }

        /* Link each megablock as a separate large object */
        dbl_link_onto(head, &oldest_gen->large_objects);
    }
}

/* --------------------------------------------------------------------------
   Common: GC setup + tag root pointer
   -------------------------------------------------------------------------- */

static StgClosure *finalize_thaw(void *mblock_base, StgWord n_mblocks,
                                 StgPtr dest, StgWord data_size,
                                 int64_t code_delta, int64_t va_delta) {
    init_manual_bdescrs(mblock_base, n_mblocks, data_size);

    StgWord n_blocks = (data_size + BLOCK_SIZE - 1) / BLOCK_SIZE;
    StgWord size_w = (data_size + sizeof(StgWord) - 1) / sizeof(StgWord);
    oldest_gen->n_large_blocks += n_blocks;
    oldest_gen->n_large_words += size_w;
    getStablePtr((StgPtr)dest);

    fprintf(stderr, "fastboot_thaw: %lu bytes at %p (heap %lx-%lx), "
            "code_delta=%ld, va_delta=%ld\n",
            (unsigned long)data_size, (void *)dest,
            (unsigned long)mblock_address_space.begin,
            (unsigned long)mblock_address_space.end,
            (long)code_delta, (long)va_delta);

    /* Tag the root pointer */
    StgClosure *root = (StgClosure *)dest;
    const StgInfoTable *rinfo = get_itbl(root);
    StgWord rtag = 0;
    if (rinfo->type >= CONSTR && rinfo->type <= CONSTR_NOCAF) {
        StgHalfWord con_tag = GET_TAG(root);
        rtag = ((StgWord)con_tag < TAG_MASK) ? con_tag + 1 : TAG_MASK;
    }
    return (StgClosure *)((uintptr_t)root + rtag);
}

/* --------------------------------------------------------------------------
   Embedded thaw: mremap from ELF section to target_va (zero copy)
   The ELF loader already mapped the fastboot section into our address space.
   mremap(MREMAP_FIXED) moves page table entries — no page faults, no I/O.
   -------------------------------------------------------------------------- */

/* Linker-generated symbol at the start of the fastboot ELF section */
extern char _fastboot_section_anchor[] __attribute__((weak));

static StgClosure *thaw_from_section(void) {
    uint64_t t0 = now_ns(), t1, t2, t3, t4, t5;

    if (!_fastboot_section_anchor) return NULL;

    /* Check if section contains valid snapshot data */
    SnapshotHeaderV2 *header = (SnapshotHeaderV2 *)_fastboot_section_anchor;
    if (header->magic != FASTBOOT_MAGIC || header->version != FASTBOOT_VERSION_V2)
        return NULL;

    StgWord data_size = header->closure_data_size;
    StgWord total_needed = data_size + FIRST_BLOCK_OFF;
    StgWord n_mblocks = (total_needed + MBLOCK_SIZE - 1) / MBLOCK_SIZE;
    void *mblock_base = (void *)(header->target_va - FIRST_BLOCK_OFF);
    StgPtr dest = FIRST_BLOCK(mblock_base);

    /* Source: closure data within the ELF-loaded section */
    void *src = _fastboot_section_anchor + header->closure_data_offset;
    size_t remap_size = (data_size + 4095) & ~(size_t)4095;

    t1 = now_ns();

    /* mmap anonymous over entire target region (for bdescr area) */
    void *mapped = mmap(mblock_base, n_mblocks * MBLOCK_SIZE,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                        -1, 0);
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "fastboot_thaw: mmap anon at %p failed: %s\n",
                mblock_base, strerror(errno));
        return NULL;
    }

    t2 = now_ns();

    /* mremap: move ELF-loaded pages to target_va.
       MREMAP_DONTUNMAP keeps source mapped (avoids SIGSEGV if linker
       references the section later). The moved pages are already resident. */
    void *remapped = mremap(src, remap_size, remap_size,
                            MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP,
                            dest);
    if (remapped == MAP_FAILED) {
        fprintf(stderr, "fastboot_thaw: mremap %p -> %p (%zu) failed: %s\n",
                src, (void *)dest, remap_size, strerror(errno));
        /* Fall back to memcpy if mremap fails (e.g. kernel < 5.7) */
        memcpy(dest, src, data_size);
    }

    /* Make writable (mremap preserves original protection, section may be RW already) */
    mprotect(dest, remap_size, PROT_READ | PROT_WRITE);

    t3 = now_ns();

    /* Same binary → code_delta=0, fixed VA → va_delta=0, zero relocations */
    uint64_t runtime_text_base = fastboot_get_text_base();
    int64_t code_delta = (header->snap_text_base != 0)
        ? (int64_t)(runtime_text_base - header->snap_text_base) : 0;
    int64_t va_delta = (int64_t)((uintptr_t)dest - header->target_va);

    if ((va_delta != 0 || code_delta != 0) && header->n_relocations > 0) {
        /* Relocations from in-memory section data (no file I/O) */
        RelocationEntry *relocs = (RelocationEntry *)
            (_fastboot_section_anchor + header->reloc_table_offset);
        int rc = apply_v2_relocations(dest, relocs, header->n_relocations,
                                      (uintptr_t)dest, header->target_va,
                                      code_delta, NULL, 0, /*hash_matches=*/1);
        if (rc != 0) {
            munmap(mapped, n_mblocks * MBLOCK_SIZE);
            return NULL;
        }
    }

    t4 = now_ns();

    StgClosure *result = finalize_thaw(mblock_base, n_mblocks, dest, data_size,
                                       code_delta, va_delta);

    t5 = now_ns();

    fprintf(stderr, "fastboot_thaw: section mremap %p -> %p, "
            "code_delta=%ld, va_delta=%ld\n"
            "  setup=%.3fms mmap=%.3fms mremap+prot=%.3fms reloc=%.3fms bdescr=%.3fms total=%.3fms\n",
            src, (void *)dest, (long)code_delta, (long)va_delta,
            (t1-t0)/1e6, (t2-t1)/1e6, (t3-t2)/1e6, (t4-t3)/1e6, (t5-t4)/1e6, (t5-t0)/1e6);

    return result;
}

/* --------------------------------------------------------------------------
   Find embedded snapshot via EmbedFooter at end of /proc/self/exe.
   -------------------------------------------------------------------------- */

static int find_embedded_snapshot(int fd, uint64_t *out_offset) {
    off_t file_size = lseek(fd, 0, SEEK_END);
    if (file_size < (off_t)sizeof(EmbedFooter)) return -1;

    EmbedFooter footer;
    lseek(fd, file_size - (off_t)sizeof(EmbedFooter), SEEK_SET);
    if (read(fd, &footer, sizeof(footer)) != sizeof(footer)) return -1;
    if (footer.magic != FASTBOOT_MAGIC) return -1;

    *out_offset = footer.snapshot_offset;
    return 0;
}

/* Thaw from an fd at a given snapshot offset (works for both embedded and file) */
static StgClosure *thaw_from_fd(int fd, uint64_t snap_offset) {
    SnapshotHeaderV2 header;
    lseek(fd, snap_offset, SEEK_SET);
    if (read(fd, &header, sizeof(header)) != sizeof(header)) return NULL;
    if (header.magic != FASTBOOT_MAGIC || header.version != FASTBOOT_VERSION_V2) return NULL;

    StgWord data_size = header.closure_data_size;
    StgWord total_needed = data_size + FIRST_BLOCK_OFF;
    StgWord n_mblocks = (total_needed + MBLOCK_SIZE - 1) / MBLOCK_SIZE;
    void *mblock_base = (void *)(header.target_va - FIRST_BLOCK_OFF);
    StgPtr dest = FIRST_BLOCK(mblock_base);

    /* mmap anonymous over entire region (for bdescr area) */
    void *mapped = mmap(mblock_base, n_mblocks * MBLOCK_SIZE,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                        -1, 0);
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "fastboot_thaw: mmap anon at %p failed: %s\n",
                mblock_base, strerror(errno));
        return NULL;
    }

    /* mmap closure data (CoW, lazy page-in) */
    uint64_t file_data_off = snap_offset + header.closure_data_offset;
    void *file_mapped = mmap(dest, data_size,
                             PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_FIXED,
                             fd, file_data_off);
    if (file_mapped == MAP_FAILED) {
        fprintf(stderr, "fastboot_thaw: mmap data at %p failed: %s\n",
                (void *)dest, strerror(errno));
        munmap(mapped, n_mblocks * MBLOCK_SIZE);
        return NULL;
    }

    /* Apply relocations if needed */
    uint64_t runtime_text_base = fastboot_get_text_base();
    int64_t code_delta = (header.snap_text_base != 0)
        ? (int64_t)(runtime_text_base - header.snap_text_base) : 0;
    int64_t va_delta = (int64_t)((uintptr_t)dest - header.target_va);

    if ((va_delta != 0 || code_delta != 0) && header.n_relocations > 0) {
        RelocationEntry *relocs = malloc(header.n_relocations * sizeof(RelocationEntry));
        lseek(fd, snap_offset + header.reloc_table_offset, SEEK_SET);
        ssize_t expected = (ssize_t)(header.n_relocations * sizeof(RelocationEntry));
        if (read(fd, relocs, expected) != expected) {
            free(relocs);
            munmap(mapped, n_mblocks * MBLOCK_SIZE);
            return NULL;
        }
        int rc = apply_v2_relocations(dest, relocs, header.n_relocations,
                                      (uintptr_t)dest, header.target_va,
                                      code_delta, NULL, 0, /*hash_matches=*/1);
        free(relocs);
        if (rc != 0) {
            munmap(mapped, n_mblocks * MBLOCK_SIZE);
            return NULL;
        }
    }

    return finalize_thaw(mblock_base, n_mblocks, dest, data_size,
                         code_delta, va_delta);
}

/* --------------------------------------------------------------------------
   File thaw: mmap from snapshot file into RTS heap range
   -------------------------------------------------------------------------- */

StgClosure *fastboot_thaw_closure(Capability *cap, const char *path) {
    (void)cap;
    StgClosure *result;

    /* Try ELF section first (zero page faults — data already in memory) */
    result = thaw_from_section();
    if (result) return result;

    /* Try EmbedFooter at end of /proc/self/exe */
    int fd = open("/proc/self/exe", O_RDONLY);
    if (fd >= 0) {
        uint64_t embed_off;
        if (find_embedded_snapshot(fd, &embed_off) == 0) {
            result = thaw_from_fd(fd, embed_off);
            close(fd);
            return result;
        }
        close(fd);
    }

    /* Fall back to standalone snapshot file */
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "fastboot_thaw: cannot open %s: %s\n",
                path, strerror(errno));
        return NULL;
    }
    result = thaw_from_fd(fd, 0);
    close(fd);
    return result;
}
