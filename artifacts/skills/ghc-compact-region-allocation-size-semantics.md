# GHC compactAllocateBlock size parameter semantics

## The Gotcha

`compactAllocateBlock(Capability *cap, StgWord size, StgCompactNFDataBlock *previous)` interprets `size` as total bytes from the **block base**, not payload bytes after the block header.

The function does:
```c
aligned_size = BLOCK_ROUND_UP(size);
// ... allocate aligned_size bytes ...
bd->free = (P_)((W_)bd->start + size);
```

It does NOT do `sizeof(StgCompactNFDataBlock) + size`. The caller must account for the block header.

## Correct usage for first block

The first block layout is:
```
[ StgCompactNFDataBlock (24 bytes) | StgCompactNFData (80 bytes) | ... user data ... ]
```

So the size must be:
```c
StgWord size = sizeof(StgCompactNFDataBlock)
             + sizeof(StgCompactNFData)
             + user_data_bytes;
```

## Symptom of getting it wrong

If you omit `sizeof(StgCompactNFDataBlock)` from the size, `memcpy` into the block will write 24 bytes past the end, corrupting the next block's metadata. This causes a segfault, often not at the `memcpy` site but later when the GC or allocator touches the corrupted metadata.

## GHC version tested

GHC 9.6.6, `rts/sm/CNF.c`.
