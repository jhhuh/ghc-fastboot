# GHC Fastboot Design

## Problem

Haskell programs have noticeable boot times due to:
1. GHC RTS initialization (~1-5ms): GC setup, capability/thread init, stats, timers
2. Application-level init (variable): config parsing, data loading, index building

Goal: achieve near-instantaneous startup (sub-5ms, comparable to `fzf`) for Haskell CLI programs.

## Approach

Snapshot the fully initialized process state at build time, restore it via `mmap` at runtime, skipping both RTS and application initialization.

Two layers:
- **Per-expression `frozen`**: snapshot individual closure graphs (core primitive)
- **Process-level snapshot**: snapshot everything post-init, embed in binary (end goal)

## Architecture

### Project Structure

```
ghc-fastboot/
├── flake.nix                      # GHC, perf tools, criu (optional)
├── bench/
│   ├── minimal/                   # Trivial CLI (RTS overhead baseline)
│   └── mini-fzf/                  # Fuzzy matcher (realistic init cost)
├── lib/fastboot/
│   ├── FastBoot.hs                # Haskell API: frozen, snapshotHere
│   ├── FastBoot.cmm               # stg_freeze# primop (pause mutators, pass roots)
│   ├── capture.c                  # Walk closure graph, serialize to file
│   ├── relocate.c                 # Pointer fixup (code_delta for info tables)
│   ├── restore.c                  # mmap snapshot, skip hs_init, jump to post-init
│   └── embed.c                    # Append snapshot to binary / read it back
├── tools/
│   ├── fastboot-gen/              # Build tool: compile -> capture -> embed
│   └── measure/                   # Boot time measurement (clock_gettime wrapper)
├── artifacts/
│   ├── plans/
│   ├── logs/
│   └── skills/
└── docs/plans/
```

### Call Chain (Per-Expression Freeze)

```
Haskell                    Cmm                         C
-------                    ---                         -
frozen "path" action
  result <- action
  freezeResult# result --> stg_freeze#:
                             save STG registers
                             (R1, Sp, Hp, HpLim)
                             to current TSO

                             requestSync(SYNC_GC_SEQ)
                             // all mutators stopped
                             // heap is consistent

                             pass root ptr ----------> walk_closure_graph()
                             pass Sp      ----------> serialize_to_file()

                           <------- return -----------
                             releaseAllCapabilities
                             restore STG registers
                             return to Haskell
```

### Call Flow (Process-Level Snapshot)

```
Build time:                              Runtime:
+----------+    +--------------+         +--------------+
| compile  |--->| run program  |         | mmap snapshot|
| normally |    | (capture.c)  |         | (restore.c)  |
+----------+    |              |         |              |
                | hs_init()    |         | skip hs_init |
                | app init     |         | skip app init|
                | -- SNAPSHOT -|-------->| jump to main |
                |              |         | loop         |
                +--------------+         +--------------+
```

## Haskell API

```haskell
-- Per-expression: freeze a single computation's result
frozen :: FilePath -> IO a -> a
-- Uses unsafePerformIO internally. On first run, evaluates IO a,
-- snapshots the closure graph of the result, saves to file.
-- On subsequent runs, restores from file.

-- Process-level: mark the snapshot point
snapshotHere :: IO ()
-- Everything before this call is captured at build time.
-- At runtime, execution resumes immediately after this call.
```

### Composable usage:

```haskell
main = do
    let config  = frozen ".cache/config"  loadConfig
        index   = frozen ".cache/index"   buildIndex
        grammar = frozen ".cache/grammar" parseGrammar
    runApp config index grammar
```

## Snapshot File Format

```
+-----------------------------+
| Header                      |
|   magic: "GHCSNAP\0"       |
|   version: u32              |
|   n_regions: u32            |
|   n_relocations: u32        |
|   entry_point: u64 (IP)     |
|   stack_pointer: u64         |
|   binary_hash: [u8; 32]     |
|   snapshot_text_base: u64    |
+-----------------------------+
| Region Table                |
|   [addr, size, perms] x N   |
+-----------------------------+
| Relocation Table            |
|   [offset, type] x M        |
+-----------------------------+
| Compressed Page Data (zstd) |
|   raw memory contents       |
+-----------------------------+
```

## Closure Graph Walking

Reuse GHC's info table pointer bitmaps (same data the GC uses) to distinguish
pointers from non-pointers in each closure.

### Freezable closure types

| Closure type          | Freezable | Notes                                     |
|-----------------------|-----------|-------------------------------------------|
| CONSTR                | Yes       | Pure data                                 |
| THUNK                 | Yes       | Unevaluated, snapshot as-is               |
| FUN                   | Yes       | Code pointer + free vars, needs relocation|
| PAP                   | Yes       | Partial application, like FUN             |
| AP                    | Yes       | Needs careful handling                    |
| IND                   | Yes       | Follow and skip                           |
| ByteArray#            | Yes       | Raw bytes, no pointers                    |
| MUT_VAR (IORef)       | No        | Bail: mutable state                       |
| MVAR                  | No        | Bail: mutable state                       |
| TVAR                  | No        | Bail: mutable state                       |
| WEAK                  | No        | Bail: GC-managed lifetime                 |
| MutableByteArray#     | No        | Bail: mutable                             |
| Foreign pointers      | No        | Bail: external resource                   |

On encountering a non-freezable type, `frozen` fails with an error identifying
the offending closure type and its location in the graph.

## Pointer Relocation (ASLR)

### Problem

With ASLR, the binary's `.text` section loads at a different address each run.
Closures contain pointers to info tables in `.text` -- these must be fixed.

### Strategy

**Snapshot regions (heap/data):** map at a reserved VA range (`0x42_0000_0000_0000`)
using `MAP_FIXED_NOREPLACE`. Same address every time = no relocation needed for
heap-internal pointers.

**Code pointers (info tables, return addresses, static closures):** all point into
the same binary `.text` section. Compute a single delta:

```c
ptrdiff_t code_delta = runtime_text_base - snapshot_text_base;
```

Apply to every code pointer found during heap/stack walk using GHC's pointer bitmaps:

```c
for each closure in snapshot:
    closure->header += code_delta;  // info table pointer
    bitmap = get_pointer_bitmap(closure->header);
    for each pointer field per bitmap:
        if points_into_text_section(field):
            field += code_delta;
```

### Progressive ASLR strategy

1. Phase 1: Disable ASLR for testing (`setarch -R`), use MAP_FIXED
2. Phase 2: Reserved VA range + single code_delta fixup
3. Phase 3: Full relocation with GHC pointer bitmaps

## Snapshot Size Optimization

- **Dirty page tracking:** Use `SOFT_DIRTY` bits (`/proc/self/clear_refs` +
  `/proc/self/pagemap`) to only capture pages written during initialization
- **Zero page elision:** Skip all-zero pages, store as holes
- **Compression:** zstd level 1 (~3x ratio, >1GB/s decompression, ~1ms for 5MB)

## Portability

Primary target: Linux (x86_64).

Path to other platforms:
- **Snapshot embedding:** "append to binary" works on all platforms (ELF, Mach-O, PE).
  The program reads its own executable, seeks to a footer at the end, mmaps the data.
- **mmap:** available on all POSIX systems and Windows (MapViewOfFile)
- **Dirty page tracking:** Linux-specific. Other platforms: snapshot all pages (larger files)
- **Cmm/RTS internals:** GHC-version-specific but platform-independent

## Milestones

### M1: Baseline Measurement
- Nix flake with GHC + perf tools
- bench/minimal: trivial Haskell CLI
- bench/mini-fzf: fuzzy matcher with config + index
- C measurement wrapper (clock_gettime)
- Establish baseline: RTS init vs app init vs total

### M2: Per-Expression Freeze (core primitive)
- FastBoot.cmm: stg_freeze# primop (save STG state, stop world, pass root to C)
- capture.c: walk closure graph from a single root using info table bitmaps
- Serialize closure subgraph to file
- Restore: mmap + relocate + return deserialized root
- Test with ASLR disabled first

### M3: Process-Level Snapshot
- capture.c: dump full heap + RTS state post-init
- Dirty page tracking (SOFT_DIRTY) to minimize snapshot size
- restore.c: mmap all regions, skip hs_init(), jump to saved IP
- Custom _start / entry point wrapper
- Verify with ASLR disabled

### M4: ASLR Relocation
- Reserved VA range for snapshot regions
- code_delta computation from runtime binary base
- Heap + stack walk with GHC pointer bitmaps
- Fix all code pointers (info tables, return addresses, static closures)
- Verify with ASLR enabled

### M5: Integration & Polish
- embed.c: append-to-binary (portable single-file output)
- fastboot-gen build tool: compile -> capture -> embed
- mini-fzf benchmark with fastboot vs baseline vs native fzf
- Document portability path
- zstd compression for snapshot data

## Out of Scope (for now)

- macOS/Windows implementation (design is portable, implementation is Linux-first)
- File descriptor / network state restoration
- Incremental/partial snapshots
- GHCi integration
- Dynamic linking support (static linking assumed)

## Key References

- GHC RTS source: `rts/PrimOps.cmm` (compact region primops as reference)
- GHC RTS source: `rts/sm/GC.c` (closure walking, pointer bitmaps)
- GHC RTS source: `includes/rts/storage/InfoTables.h` (info table layout)
- GHC Compact Regions: `GHC.Compact`, `GHC.Compact.Serialized`
- Linux: `/proc/self/maps`, `/proc/self/pagemap`, `SOFT_DIRTY`
- V8 snapshots (analogous approach for JavaScript)
- Emacs pdump (analogous approach for Emacs Lisp)
