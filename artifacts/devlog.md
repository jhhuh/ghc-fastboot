# ghc-fastboot Development Log

## 2026-03-08: Fix compact region buffer overflow in thaw.c

**Problem**: `fastboot_thaw_closure` segfaulted on the second run (thaw path). The compact region allocation was 24 bytes too small, causing `memcpy` to write past the end of the allocated block.

**Root cause**: `compactAllocateBlock(cap, size, NULL)` interprets `size` as total bytes from the block base (including the `StgCompactNFDataBlock` header). The code was passing `sizeof(StgCompactNFData) + closure_data_size`, omitting the 24-byte `StgCompactNFDataBlock` header. With 4016 bytes of closure data, the total needed was 4120 bytes but only 4096 were allocated (1 block). The overflow corrupted adjacent memory.

**Fix**: Changed `data_size` to include `sizeof(StgCompactNFDataBlock)`. Now allocates 2 blocks (8192 bytes) for the 4120-byte payload.

**Secondary finding**: Lazy evaluation of `show` on thawed data interleaved with `putStrLn` caused stdout corruption (garbled first few characters). Fixed by forcing `show` result with `seq` before passing to `putStrLn`. This is a C stdio vs GHC I/O manager interaction — not a data corruption issue.

**Verification**: Freeze/thaw round-trip works. Data survives 10 consecutive `performMajorGC` cycles. Tested 3 consecutive thaw runs without failure.

## 2026-03-08: Process-level snapshot/restore (Task 12)

**Goal**: Skip `hs_init()` entirely by snapshotting all writable process memory and restoring it before `main()`.

**Implementation**:
- GCC `__attribute__((constructor(101)))` runs before `main()`/`hs_init()`
- Checks for embedded snapshot in `/proc/self/exe` via `EmbedFooter`
- On restore: mmap binary file, MAP_FIXED all saved regions, longjmp to saved state

**Key bugs fixed**:
1. **Constructor not linked**: Static library linking dead-strips object files with no referenced symbols. The constructor in `restore.o` was never linked. Fix: added `__attribute__((used))` pointer to `fastboot_early_init` in `capture.c`.
2. **glibc PTR_MANGLE breaks cross-process longjmp**: `setjmp`/`longjmp` XOR saved pointers with a per-process random cookie. Different runs have different cookies → garbage pointers → segfault. Fix: custom `fastboot_setjmp`/`fastboot_longjmp` in assembly (setjmp_raw.S) without mangling.
3. **mmap offset alignment**: `mmap` requires page-aligned offsets. The snapshot is appended at an arbitrary offset in the binary. Fix: mmap the entire file from offset 0, index into it.
4. **hs_exit() hangs**: After restore, the RTS's kernel resources (eventfd, timerfd, epoll) are from the first run and don't exist. `hs_exit()` blocks waiting on them. Fix: call `_exit(0)` to bypass cleanup.

**Results**: 22.1ms → 16.2ms (1.36x). The bottleneck is 23MB of memcpy (all writable regions). SOFT_DIRTY filtering would reduce this to <1MB.

**Architecture note**: The three-tier problem — we skip `hs_init()` but still pay for: (1) kernel exec overhead, (2) dynamic linker, (3) memcpy of 23MB. Items 1-2 are fixed cost. Item 3 is the optimization target.
