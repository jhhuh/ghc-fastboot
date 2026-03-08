#include "Rts.h"
#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Forward declarations of RTS internal functions */
extern StgCompactNFDataBlock *compactAllocateBlock(
    Capability *cap, StgWord size, StgCompactNFDataBlock *previous);
extern StgPtr compactFixupPointers(
    StgCompactNFData *str, StgClosure *root);

/* RTS info table symbol for clean compact regions */
extern const StgInfoTable stg_COMPACT_NFDATA_CLEAN_info;

/* --------------------------------------------------------------------------
   Restore a closure graph from a snapshot file into a GC-safe compact region.
   Returns the root closure pointer (tagged), or NULL on failure.
   -------------------------------------------------------------------------- */

StgClosure *fastboot_thaw_closure(Capability *cap, const char *path) {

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

    /* Read closure data into a temporary buffer */
    uint8_t *temp_buf = malloc(header.uncompressed_size);
    if (!temp_buf) {
        fprintf(stderr, "fastboot_thaw: malloc failed for %lu bytes\n",
                (unsigned long)header.uncompressed_size);
        free(relocs);
        goto fail;
    }

    fseek(f, header.data_offset, SEEK_SET);
    if (fread(temp_buf, 1, header.uncompressed_size, f) != header.uncompressed_size) {
        free(temp_buf);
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

        fastboot_apply_relocations(temp_buf, relocs, header.n_relocations, code_delta);
    }

    free(relocs);
    relocs = NULL;

    /* -----------------------------------------------------------------------
       Allocate a compact region block and set up the compact header.

       Memory layout of the first block:
         [ StgCompactNFDataBlock | StgCompactNFData | ... closure data ... ]

       compactAllocateBlock(cap, size, NULL) allocates a block with BF_COMPACT
       flag, adds it to g0->compact_blocks_in_import, and sets:
         block->self = block, block->next = NULL
         bd->free = bd->start + size
       ----------------------------------------------------------------------- */
    StgWord data_size = sizeof(StgCompactNFData) + header.uncompressed_size;
    StgCompactNFDataBlock *block = compactAllocateBlock(cap, data_size, NULL);

    /* Set up the StgCompactNFData closure right after the block header */
    StgCompactNFData *str = (StgCompactNFData *)
        ((StgWord)block + sizeof(StgCompactNFDataBlock));

    /* The closure data goes right after the compact header */
    void *data_base = (void *)((StgWord)str + sizeof(StgCompactNFData));

    /* Copy closure data into the compact region */
    memcpy(data_base, temp_buf, header.uncompressed_size);
    free(temp_buf);
    temp_buf = NULL;

    /* -----------------------------------------------------------------------
       Fix internal pointers.

       Pointer fields in the buffer are buffer-relative offsets (possibly
       with tag bits). Convert them to absolute addresses using data_base.

       Heuristic: if a pointer field's untagged value < uncompressed_size,
       it's a buffer-relative offset. Otherwise it's an external pointer.
       ----------------------------------------------------------------------- */

// Fix a single pointer field: offset|tag -> (data_base+offset)|tag
#define FIX_PTR_FIELD(field_ptr) do {                                      \
    uintptr_t _raw = (uintptr_t)(*(field_ptr));                            \
    uintptr_t _tag = _raw & TAG_MASK;                                      \
    uintptr_t _off = _raw & ~(uintptr_t)TAG_MASK;                         \
    if (_off < header.uncompressed_size) {                                 \
        *(field_ptr) = (StgClosure *)((uintptr_t)data_base + _off + _tag); \
    }                                                                      \
} while(0)

    {
        size_t pos = 0;
        while (pos < header.uncompressed_size) {
            StgClosure *p = (StgClosure *)((uint8_t *)data_base + pos);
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

    /* -----------------------------------------------------------------------
       Initialize the compact region metadata.

       compactFixupPointers expects:
       - block->owner != NULL (so fixup_late sets nursery correctly)
       - block->next == NULL (already set by compactAllocateBlock)
       - block->self == block (already set, so no pointer adjustment needed)
       - str to be a valid StgCompactNFData with header.info set
       ----------------------------------------------------------------------- */

    /* Initialize the StgCompactNFData closure */
    SET_HDR((StgClosure *)str, (StgInfoTable *)&stg_COMPACT_NFDATA_CLEAN_info, CCS_SYSTEM);
    str->totalW = 0;     /* fixup_late will recalculate */
    str->autoBlockW = 0;
    str->hp = NULL;      /* fixup_late will set */
    str->hpLim = NULL;   /* fixup_late will set */
    str->nursery = NULL;  /* fixup_late will set */
    str->last = NULL;     /* fixup_early will set */
    str->hash = NULL;
    str->result = (StgClosure *)data_base;  /* root closure */
    str->link = NULL;

    /* Set block ownership — fixup_late checks this is non-NULL */
    block->owner = str;

    /* Root closure is at data_base */
    StgClosure *root = (StgClosure *)data_base;

    fprintf(stderr, "fastboot_thaw: restored %zu bytes into compact region at %p\n",
            (size_t)header.uncompressed_size, data_base);

    /* Debug: inspect the root closure */
    {
        const StgInfoTable *info = get_itbl(root);
        fprintf(stderr, "fastboot_thaw: root info=%p type=%u\n",
                (void *)root->header.info, info->type);
    }

    /* -----------------------------------------------------------------------
       Call compactFixupPointers to finalize the compact region.

       This function:
       1. fixup_early: finds the last block (trivial, we have one block)
       2. maybe_fixup_internal_pointers: skipped because block->self == block
       3. fixup_late: sets up nursery/hp/hpLim/totalW, sets block->owner = str
       4. Moves block from g0->compact_blocks_in_import to g0->compact_objects

       After this call, the GC knows about our block and treats it as opaque
       (BF_COMPACT flag). No segfault when GC encounters pointers into it.
       ----------------------------------------------------------------------- */
    compactFixupPointers(str, root);

    /* Tag the root pointer for GHC's pointer tagging convention:
       constructors get tag = min(con_tag+1, TAG_MASK). */
    {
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
