#include "Rts.h"
#include "rts/storage/Block.h"
#include "rts/storage/GC.h"

#include <stdio.h>
#include <string.h>

/* --------------------------------------------------------------------------
   Experiment: allocate a GC-traced, pinned heap region via allocGroup.

   Goal: copy a closure graph into allocGroup'd memory, register as
   oldest-generation block, add StablePtr root. Verify:
   1. Data survives GC cycles
   2. Thunks inside can be evaluated safely (GC traces IND -> heap)
   -------------------------------------------------------------------------- */

/* Allocate a block group, copy closure data into it, set up as oldest-gen.
   Returns pointer to the root closure in the new block.
   The caller should also call getStablePtr on the return value. */
StgClosure *fastboot_alloc_heap_region(Capability *cap,
                                        StgClosure *root,
                                        StgWord size_bytes) {
    (void)cap;

    /* Round up to words */
    StgWord size_w = (size_bytes + sizeof(StgWord) - 1) / sizeof(StgWord);

    /* Round up to blocks */
    StgWord n_blocks = (size_w * sizeof(StgWord) + BLOCK_SIZE - 1) / BLOCK_SIZE;
    if (n_blocks == 0) n_blocks = 1;

    fprintf(stderr, "fastboot_alloc_heap_region: allocating %lu blocks "
            "(%lu bytes) for closure data\n",
            (unsigned long)n_blocks, (unsigned long)size_bytes);

    /* Allocate blocks from the RTS block allocator.
       This memory is registered with the mblock map, so HEAP_ALLOCED
       returns true for addresses within it. */
    bdescr *bd = allocGroup(n_blocks);
    if (!bd) {
        fprintf(stderr, "fastboot_alloc_heap_region: allocGroup failed\n");
        return NULL;
    }

    /* Copy the single closure into the block.
       For this experiment, we just copy `size_bytes` starting at `root`.
       A real implementation would copy the entire closure graph. */
    StgPtr dest = bd->start;
    StgClosure *untagged = UNTAG_CLOSURE(root);
    const StgInfoTable *info = get_itbl(untagged);
    StgWord closure_size = closure_sizeW(untagged) * sizeof(StgWord);
    fprintf(stderr, "fastboot_alloc_heap_region: closure type=%u, "
            "actual_size=%lu, requested=%lu\n",
            info->type, (unsigned long)closure_size,
            (unsigned long)size_bytes);
    memcpy(dest, (void *)untagged, size_bytes);

    /* Set up the block descriptor for oldest generation, pinned.
       - BF_LARGE: one object per block group, scavenged via large_objects list
       - Not BF_COMPACT: GC will trace into the closure normally
       - gen = oldest_gen: scavenged in-place during major GC */
    bd->flags = BF_LARGE | BF_PINNED;
    bd->gen_no = oldest_gen->no;
    bd->gen = oldest_gen;
    bd->free = (StgPtr)((uint8_t *)bd->start + size_bytes);

    /* Link into oldest generation's large_objects list.
       Large objects are scavenged in-place (not evacuated/copied).
       Note: no SM lock needed — we're called from Haskell with the
       capability held, and this runs before any GC can occur. */
    dbl_link_onto(bd, &oldest_gen->large_objects);
    oldest_gen->n_large_blocks += n_blocks;
    oldest_gen->n_large_words += size_w;

    fprintf(stderr, "fastboot_alloc_heap_region: block at %p, "
            "closure at %p, gen=%u, flags=0x%x\n",
            (void *)bd, (void *)dest, bd->gen_no, bd->flags);

    /* Return tagged pointer to the copy */
    StgWord tag = (StgWord)root & TAG_MASK;
    return (StgClosure *)((StgWord)dest | tag);
}
