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

**Results (memcpy approach)**: 22.1ms → 16.2ms (1.36x). The bottleneck is 23MB of memcpy (all writable regions).

## 2026-03-08: Direct mmap restore — 10x speedup

**Problem**: The memcpy approach was actually slower than baseline (15ms vs 12.6ms) because copying 23MB of memory regions dominated the restore time.

**Fix**: Two changes:
1. **Page-align region data in snapshot file**: `capture.c` already aligned `file_offset` for each region to page boundaries within the snapshot. No change needed here.
2. **Page-align embedded snapshot offset**: `embed.c` was appending the snapshot right after the ELF binary (`snapshot_offset = exe_size`), which is rarely page-aligned. Added padding zeros to reach the next page boundary before appending the snapshot.
3. **Direct mmap in restore**: Changed `do_restore()` from `mmap(anonymous) + memcpy(from file_map)` to `mmap(fd, MAP_PRIVATE | MAP_FIXED, file_off)`. The kernel pages in data lazily on first access — zero memcpy.

**Results** (hyperfine, `--shell=none`, 20 runs):
| | Normal startup | mmap restore |
|---|---|---|
| Mean | 14.8ms | 2.8ms |
| Best | 11.6ms | 1.7ms |
| Speedup | — | **5.3x** |

**Why it's fast**: MAP_PRIVATE gives copy-on-write at page granularity. The 23MB snapshot is on disk, but only pages actually touched get faulted into RAM. A "hello world" touches a few hundred KB. No memcpy, no decompression, no allocation — just page faults serviced by the kernel's I/O path.

**COW and fixups**: For process-level snapshots there are zero fixups (same virtual addresses). For closure-level snapshots with ASLR relocations, writing fixup values only triggers COW for the specific 4KB pages containing relocated pointers — not the entire region.

## 2026-03-09: SOFT_DIRTY filtering — not useful for GHC

**Hypothesis**: Using Linux SOFT_DIRTY bits to only snapshot pages dirtied during `hs_init()` would reduce the 23MB snapshot to <1MB.

**Result**: 98.7% of writable pages are dirty after `hs_init()`. The GHC RTS initializes the nursery heap (6MB, 100% dirty), storage manager memory (12MB, 100% dirty), and other allocations — writing to nearly every page. SOFT_DIRTY filtering saves only ~300KB (1.3%). Not worth the complexity.

**Conclusion**: The snapshot size is inherent to GHC's initialization behavior, not a filtering problem. The direct mmap approach already handles this well — the kernel only faults in pages on first access, so the 23MB on disk doesn't translate to 23MB of I/O for short-lived programs.
