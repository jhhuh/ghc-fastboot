# ghc-fastboot Development Log

## 2026-03-08: Fix compact region buffer overflow in thaw.c

**Problem**: `fastboot_thaw_closure` segfaulted on the second run (thaw path). The compact region allocation was 24 bytes too small, causing `memcpy` to write past the end of the allocated block.

**Root cause**: `compactAllocateBlock(cap, size, NULL)` interprets `size` as total bytes from the block base (including the `StgCompactNFDataBlock` header). The code was passing `sizeof(StgCompactNFData) + closure_data_size`, omitting the 24-byte `StgCompactNFDataBlock` header. With 4016 bytes of closure data, the total needed was 4120 bytes but only 4096 were allocated (1 block). The overflow corrupted adjacent memory.

**Fix**: Changed `data_size` to include `sizeof(StgCompactNFDataBlock)`. Now allocates 2 blocks (8192 bytes) for the 4120-byte payload.

**Secondary finding**: Lazy evaluation of `show` on thawed data interleaved with `putStrLn` caused stdout corruption (garbled first few characters). Fixed by forcing `show` result with `seq` before passing to `putStrLn`. This is a C stdio vs GHC I/O manager interaction — not a data corruption issue.

**Verification**: Freeze/thaw round-trip works. Data survives 10 consecutive `performMajorGC` cycles. Tested 3 consecutive thaw runs without failure.
