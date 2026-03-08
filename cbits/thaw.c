#include "Rts.h"
#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#define SNAPSHOT_VA_BASE 0x420000000000ULL

/* --------------------------------------------------------------------------
   Restore a closure graph from a snapshot file.
   Returns the root closure pointer (first closure in the buffer), or NULL.
   -------------------------------------------------------------------------- */

StgClosure *fastboot_thaw_closure(Capability *cap, const char *path) {
    (void)cap;

    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "fastboot_thaw: cannot open %s\n", path);
        return NULL;
    }

    /* Read header */
    SnapshotHeader header;
    if (fread(&header, sizeof(header), 1, f) != 1) goto fail;
    if (header.magic != FASTBOOT_MAGIC) {
        fprintf(stderr, "fastboot_thaw: bad magic in %s\n", path);
        goto fail;
    }

    /* Read region (just one for now) */
    SnapshotRegion region;
    if (fread(&region, sizeof(region), 1, f) != 1) goto fail;

    /* Read relocation table */
    RelocationEntry *relocs = NULL;
    if (header.n_relocations > 0) {
        relocs = malloc(header.n_relocations * sizeof(RelocationEntry));
        if (fread(relocs, sizeof(RelocationEntry), header.n_relocations, f)
            != header.n_relocations) {
            free(relocs);
            goto fail;
        }
    }

    /* mmap anonymous memory for the closure data */
    void *base = mmap(
        (void *)SNAPSHOT_VA_BASE,
        header.uncompressed_size,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
        -1, 0
    );

    if (base == MAP_FAILED) {
        fprintf(stderr, "fastboot_thaw: MAP_FIXED_NOREPLACE failed, trying without\n");
        base = mmap(NULL, header.uncompressed_size,
                    PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            fprintf(stderr, "fastboot_thaw: mmap failed\n");
            free(relocs);
            goto fail;
        }
    }

    /* Read closure data into mmap'd region */
    fseek(f, header.data_offset, SEEK_SET);
    if (fread(base, 1, header.uncompressed_size, f) != header.uncompressed_size) {
        munmap(base, header.uncompressed_size);
        free(relocs);
        goto fail;
    }

    fclose(f);
    f = NULL;

    /* -----------------------------------------------------------------------
       ASLR relocation: adjust code/data pointers by code_delta.

       This MUST happen BEFORE the internal pointer fixup below, because
       the fixup loop calls get_itbl(p) which dereferences info table
       pointers — those pointers are invalid until relocated.
       ----------------------------------------------------------------------- */
    {
        uint64_t runtime_text_base = fastboot_get_text_base();
        int64_t code_delta = 0;

        // Guard against old snapshots where text_base was not set
        if (header.text_base != 0) {
            code_delta = (int64_t)(runtime_text_base - header.text_base);
        }

        if (code_delta != 0) {
            fprintf(stderr, "fastboot_thaw: applying code_delta=%ld "
                    "(snapshot_base=0x%lx runtime_base=0x%lx)\n",
                    code_delta, header.text_base, runtime_text_base);
        }

        fastboot_apply_relocations(base, relocs, header.n_relocations, code_delta);
    }

    /* -----------------------------------------------------------------------
       Fix internal pointers.

       Info table pointers (first word) are still original .text addresses —
       valid for the same binary. We use get_itbl to determine closure layout,
       then convert buffer-relative offsets back to absolute addresses.

       Heuristic: if a pointer field's untagged value < uncompressed_size,
       it's a buffer-relative offset (internal, possibly with tag bits).
       Otherwise it's an external pointer left as-is.

       Tag bits are preserved: the freeze side stores (offset | tag), so
       we extract the tag, compute the absolute address, and re-apply it.
       ----------------------------------------------------------------------- */

// Fix a single pointer field: offset|tag -> (base+offset)|tag
#define FIX_PTR_FIELD(field_ptr) do {                                   \
    uintptr_t _raw = (uintptr_t)(*(field_ptr));                         \
    uintptr_t _tag = _raw & TAG_MASK;                                   \
    uintptr_t _off = _raw & ~(uintptr_t)TAG_MASK;                      \
    if (_off < header.uncompressed_size) {                              \
        *(field_ptr) = (StgClosure *)((uintptr_t)base + _off + _tag);  \
    }                                                                   \
} while(0)

    {
        size_t pos = 0;
        while (pos < header.uncompressed_size) {
            StgClosure *p = (StgClosure *)((uint8_t *)base + pos);
            const StgInfoTable *info = get_itbl(p);
            uint32_t type = info->type;
            size_t size = (size_t)closure_sizeW(p) * sizeof(StgWord);

            if (size == 0) break;  /* safety: avoid infinite loop */

            switch (type) {
            case CONSTR: case CONSTR_1_0: case CONSTR_2_0: case CONSTR_1_1:
            case FUN: case FUN_1_0: case FUN_2_0: case FUN_1_1: case FUN_STATIC:
            {
                uint32_t ptrs = info->layout.payload.ptrs;
                for (uint32_t i = 0; i < ptrs; i++) {
                    FIX_PTR_FIELD(&p->payload[i]);
                }
                break;
            }

            case THUNK: case THUNK_1_0: case THUNK_2_0: case THUNK_1_1:
            case THUNK_STATIC:
            {
                StgThunk *t = (StgThunk *)p;
                uint32_t ptrs = info->layout.payload.ptrs;
                for (uint32_t i = 0; i < ptrs; i++) {
                    FIX_PTR_FIELD(&t->payload[i]);
                }
                break;
            }

            case THUNK_SELECTOR:
            {
                StgSelector *sel = (StgSelector *)p;
                FIX_PTR_FIELD(&sel->selectee);
                break;
            }

            case AP:
            {
                StgAP *ap = (StgAP *)p;
                FIX_PTR_FIELD(&ap->fun);
                break;
            }

            case PAP:
            {
                StgPAP *pap = (StgPAP *)p;
                FIX_PTR_FIELD(&pap->fun);
                break;
            }

            case AP_STACK:
            {
                StgAP_STACK *aps = (StgAP_STACK *)p;
                FIX_PTR_FIELD(&aps->fun);
                break;
            }

            case MUT_ARR_PTRS_FROZEN_DIRTY: case MUT_ARR_PTRS_FROZEN_CLEAN:
            {
                StgMutArrPtrs *arr = (StgMutArrPtrs *)p;
                for (StgWord i = 0; i < arr->ptrs; i++) {
                    FIX_PTR_FIELD(&arr->payload[i]);
                }
                break;
            }

            case SMALL_MUT_ARR_PTRS_FROZEN_DIRTY: case SMALL_MUT_ARR_PTRS_FROZEN_CLEAN:
            {
                StgSmallMutArrPtrs *arr = (StgSmallMutArrPtrs *)p;
                for (StgWord i = 0; i < arr->ptrs; i++) {
                    FIX_PTR_FIELD(&arr->payload[i]);
                }
                break;
            }

            default:
                break;
            }

            pos += size;
        }
    }

#undef FIX_PTR_FIELD

    free(relocs);

    fprintf(stderr, "fastboot_thaw: restored %zu bytes from %s at %p\n",
            header.uncompressed_size, path, base);

    /* Debug: inspect the root closure */
    {
        StgClosure *root = (StgClosure *)base;
        const StgInfoTable *info = get_itbl(root);
        fprintf(stderr, "fastboot_thaw: root info=%p type=%u\n",
                (void *)root->header.info, info->type);
        uint32_t ptrs = info->layout.payload.ptrs;
        uint32_t nptrs = info->layout.payload.nptrs;
        fprintf(stderr, "fastboot_thaw: root layout ptrs=%u nptrs=%u\n", ptrs, nptrs);
        for (uint32_t i = 0; i < ptrs && i < 4; i++) {
            fprintf(stderr, "fastboot_thaw: root payload[%u]=%p\n",
                    i, (void *)root->payload[i]);
        }
    }

    /* Root closure is at the start of the buffer.
       Tag the pointer for GHC's pointer tagging convention:
       constructors get tag = min(con_tag+1, TAG_MASK). */
    {
        StgClosure *root = (StgClosure *)base;
        const StgInfoTable *rinfo = get_itbl(root);
        StgWord rtag = 0;
        if (rinfo->type >= CONSTR && rinfo->type <= CONSTR_NOCAF) {
            StgHalfWord con_tag = GET_TAG(root);  /* 0-based constructor tag */
            rtag = ((StgWord)con_tag < TAG_MASK) ? con_tag + 1 : TAG_MASK;
        }
        return (StgClosure *)((uintptr_t)root + rtag);
    }

fail:
    if (f) fclose(f);
    return NULL;
}
