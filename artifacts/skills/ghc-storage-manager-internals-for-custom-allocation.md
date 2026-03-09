# GHC Storage Manager Internals for Custom Allocation

## Memory Hierarchy

```
Megablock (1 MB, MBLOCK_SIZE)
  ├── Block descriptors (bdescr) at the start
  └── Data blocks (4 KB each, BLOCK_SIZE)
       └── Closures (variable size, word-aligned)
```

- Megablocks are allocated from the OS via `getMBlocks()`
- Block descriptors live at the start of each megablock
- `Bdescr(p)` macro computes the bdescr for any pointer within a megablock
- `HEAP_ALLOCED(p)` checks if `p` falls within a registered megablock

## Key Constants (x86_64)

```c
BLOCK_SHIFT  = 12   // 4 KB blocks
MBLOCK_SHIFT = 20   // 1 MB megablocks
BLOCK_SIZE   = 4096
MBLOCK_SIZE  = 1048576
BDESCR_SIZE  = 64    // sizeof(bdescr) on 64-bit
TAG_MASK     = 7     // pointer tag bits (3 bits on 64-bit)
```

## Block Descriptor (bdescr)

```c
typedef struct bdescr_ {
    StgPtr start;          // [READ ONLY] start of block memory
    union {
        StgPtr free;       // first free byte (start <= free <= start + blocks*BLOCK_SIZE)
        // ... nonmoving segment fields
    };
    struct bdescr_ *link;  // singly-linked list
    union {
        struct bdescr_ *back;  // doubly-linked list
        StgWord *bitmap;       // GC marking
        StgPtr scan;           // GC scan pointer
    } u;
    struct generation_ *gen;   // generation this block belongs to
    StgWord16 gen_no;          // cached gen->no
    StgWord16 dest_no;         // destination gen for evacuation
    StgWord16 node;            // NUMA node
    StgWord16 flags;           // BF_* flags
    StgWord32 blocks;          // [READ ONLY] # blocks in group
};
```

## Block Flags

| Flag | Value | Meaning |
|------|-------|---------|
| BF_EVACUATED | 1 | Contains evacuated objects |
| BF_LARGE | 2 | Large object (one per block group, scavenged in-place) |
| BF_PINNED | 4 | Pinned, won't be moved by GC |
| BF_MARKED | 8 | Marked during mark-compact GC |
| BF_EXEC | 32 | Executable memory |
| BF_FRAGMENTED | 64 | Contains mostly dead data |
| BF_KNOWN | 128 | RTS knows about this block |
| BF_SWEPT | 256 | Swept in last GC |
| BF_COMPACT | 512 | Part of a Compact region (GC treats as OPAQUE) |
| BF_NONMOVING | 1024 | Non-moving allocator segment |

## Generation Structure

```c
extern generation *generations;   // array of all generations
extern generation *g0;            // nursery (gen 0)
extern generation *oldest_gen;    // oldest generation

// Key fields in generation:
struct generation_ {
    uint32_t no;                  // generation number
    bdescr *blocks;               // regular blocks (linked list)
    bdescr *large_objects;        // large objects (doubly-linked)
    bdescr *compact_objects;      // compact regions
    // ... counters, GC state, etc.
};
```

## Allocation Functions

```c
bdescr *allocGroup(W_ n);           // allocate n contiguous blocks
bdescr *allocBlock(void);           // allocate 1 block (= allocGroup(1))
void freeGroup(bdescr *p);          // free block group
void dbl_link_onto(bdescr *bd, bdescr **list);  // prepend to doubly-linked list
```

## GC Behavior by Flag Combination

| Configuration | GC Traces? | Moves? | Use Case |
|--------------|-----------|--------|----------|
| Regular block (gen 0) | Yes | Yes (copied) | Normal heap objects |
| BF_LARGE (oldest gen) | Yes (in-place) | No | Large objects |
| BF_LARGE \| BF_PINNED | Yes (in-place) | No | **Our heap region** |
| BF_COMPACT | No (opaque) | No | Compact regions (NFData) |
| BF_PINNED (gen 0) | Yes | No | Pinned ByteArrays |

## Custom Heap Region Recipe (Proven)

Allocate GC-traced, non-moving memory for closure data:

```c
// 1. Allocate blocks from RTS
bdescr *bd = allocGroup(n_blocks);

// 2. Copy/construct closure data at bd->start
memcpy(bd->start, closure_data, size);

// 3. Configure as large pinned object in oldest generation
bd->flags = BF_LARGE | BF_PINNED;
bd->gen_no = oldest_gen->no;
bd->gen = oldest_gen;
bd->free = (StgPtr)((uint8_t*)bd->start + data_size);

// 4. Link into oldest generation's large object list
dbl_link_onto(bd, &oldest_gen->large_objects);
oldest_gen->n_large_blocks += n_blocks;
oldest_gen->n_large_words += size_in_words;

// 5. Register root as stable pointer (GC root, prevents collection)
StgStablePtr sp = getStablePtr((StgPtr)root_closure);
```

### Why This Works

- `allocGroup` registers the megablock → `HEAP_ALLOCED` returns true
- `BF_LARGE` → GC scavenges in-place (follows pointer fields, doesn't copy)
- `BF_PINNED` → block stays at its address forever
- `oldest_gen` → only touched during major GC, scavenged in-place
- Stable pointer → GC root, block is never freed
- Closures have valid info tables → GC correctly determines layout and pointer fields
- Pointers from our region to the regular heap ARE traced by GC
  (proven: cons cell test with tail pointing to heap survives 20+ GC cycles)

### Implications for Thunks

If a thunk in our region is evaluated:
1. Result allocated on regular heap
2. Thunk overwritten with IND → heap result
3. GC traces our region (BF_LARGE) → sees IND → follows to heap → keeps result alive
4. No dangling pointers!

This means: **no NFData constraint needed**. Thunks can live in our region safely.

## Stable Pointers

```c
StgStablePtr getStablePtr(StgPtr p);    // create stable pointer (GC root)
StgPtr deRefStablePtr(StgStablePtr sp); // dereference
```

- Stable pointer table is a GC root set
- Every entry is traced during GC
- Creating a stable pointer prevents the pointed-to closure from being collected
- The handle is an integer (index + 1 into the table)

## Headers (GHC 9.6.6, x86_64 Linux)

```
rts/storage/Block.h   - bdescr, allocGroup, Bdescr macro, BF_* flags
rts/storage/MBlock.h  - megablock allocation (getMBlocks, etc.)
rts/storage/GC.h      - generation struct, extern generation* declarations
rts/StablePtr.h       - getStablePtr, deRefStablePtr
rts/Constants.h       - BLOCK_SHIFT, MBLOCK_SHIFT, size constants
```
