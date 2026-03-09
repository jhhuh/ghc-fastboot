# ghc-fastboot: Design and Motivation

## The Problem

Haskell programs pay a startup tax that makes them unsuitable for latency-sensitive use cases:

1. **RTS initialization** (~1.6ms with `-V0`): GC setup, capability/thread init, block allocator, stats infrastructure, interval timer
2. **Application initialization** (variable, often 100ms–1s+): config parsing, data loading, index building, grammar compilation

For CLI tools that should feel instant (like `fzf` at ~0.5ms), or microservices handling cold starts, this overhead is disqualifying. A fuzzy finder that takes 618ms to build its index on every invocation cannot compete with one that starts in under 1ms.

The fundamental insight: most of this initialization produces **immutable data structures** that are identical across runs. Computing them fresh each time is pure waste.

## Prior Art

### V8 Startup Snapshots

V8 (Chrome/Node.js) solved the same problem for JavaScript. A V8 snapshot captures the initialized heap — built-in objects, compiled bytecode, prototype chains — into a binary blob that ships with the engine. At startup, V8 `mmap`s the snapshot and the heap is ready immediately, skipping thousands of object allocations.

V8 snapshots are tightly coupled to the engine version. A snapshot from V8 v12.0 cannot be loaded by V8 v12.1. There is no migration path — the snapshot must be regenerated when the engine is updated.

V8 snapshots only capture built-in state. User code cannot create custom snapshots (outside of embedder APIs like `v8::SnapshotCreator` which are complex and limited).

### Emacs Portable Dumper (pdump)

Emacs faced the same problem: loading hundreds of Lisp files at startup took seconds. The original `unexec` approach literally dumped the process memory to disk and reloaded it — a blunt but effective hack that broke with modern security features (ASLR, W^X, PIE).

The portable dumper (Emacs 27+) replaced `unexec` with a structured dump. The design is particularly relevant to ghc-fastboot:

- **Object-level serialization**: pdump walks the Lisp heap object-by-object, recording type and layout for each. Like ghc-fastboot's info table-driven closure walker, pdump uses Emacs's own type tags to determine object structure.

- **Relocation tables**: each pointer in the dump gets a relocation entry classifying it (Lisp object, C symbol, emacs_value). At restore, pointers are fixed up based on the load address — the same three-level relocation strategy (internal, code, static) that ghc-fastboot uses.

- **mmap-based restore**: the dump file is mmap'd directly, then relocations are applied in-place. pdump achieves ~3x startup speedup (from ~1.5s to ~0.5s for a typical Emacs config).

- **Limitations**: pdump cannot handle arbitrary C state (window system handles, file descriptors, network connections). It captures Lisp-level state only, requiring "portable" objects that don't embed machine-specific addresses. This mirrors ghc-fastboot's constraint: freeze data and thunks, not runtime state (TSOs, MVars, IO handles).

The key difference: pdump is a build-time tool run once during Emacs compilation. ghc-fastboot's `frozen` is a runtime API that any Haskell program can use — freeze happens on first run, transparently.

### GraalVM Native Image

GraalVM's `native-image` performs ahead-of-time compilation and captures the entire Java heap at build time. The "image heap" is embedded in the binary and mapped at startup. Points-to analysis determines which objects are reachable; unreachable objects are discarded.

This is the most sophisticated prior art: it handles objects, class metadata, reflection data, and even JIT-compiled code. However, it requires a closed-world assumption — all classes must be known at build time, which breaks dynamic class loading, a core Java feature.

### CRaC (Coordinated Restore at Checkpoint)

OpenJDK's CRaC project checkpoints a running JVM process and restores it later. Unlike Native Image (build-time capture), CRaC captures at runtime after warmup — including JIT-compiled code, thread state, and network connections.

CRaC must coordinate resource cleanup before checkpoint (close file descriptors, disconnect sockets) and re-acquisition after restore. This "coordination" is the hard part — it's a distributed systems problem within a single process.

### BEAM / Erlang

BEAM takes a different approach entirely: hot code swapping. Rather than snapshot/restore, BEAM allows loading new module versions at runtime. Old and new versions coexist — processes on the old version continue running, new processes use the new version. Eventually the old version is garbage collected.

This is possible because BEAM processes are isolated (no shared mutable state) and code is organized into modules with clear boundaries. BEAM also has "persistent terms" — ETS-like storage that survives code swaps, stored outside the per-process heap.

### Rust / C / Go: No Runtime, No Problem

Languages without managed heaps sidestep the problem. Static data is embedded in the binary's `.data`/`.rodata` sections and mapped by the ELF loader at zero cost. Rust's `lazy_static` / `once_cell` patterns defer initialization to first use, and the cost is a single pointer check per access.

Go uses `init()` functions that run at startup, but without GC-managed heap serialization. Go's recently proposed "link-time initialization" would evaluate `init()` at build time and embed results — converging toward the same idea as ghc-fastboot.

## Why GHC Needs This More Than Others

Haskell has properties that make heap serialization both more necessary and more natural than in other languages:

### More necessary

- **Lazy evaluation creates complex heap graphs**: a lazy `Map` with 1M entries is a tree of thunks, constructors, and shared subexpressions. In a strict language, the same data would be a flat array of key-value pairs. The heap graph is the natural representation of Haskell data — there's no "simpler" format to fall back to.

- **No escape from the GC**: unlike Rust (ownership) or C (manual memory), every Haskell value lives on the GC heap. You cannot allocate "outside" the runtime. `ForeignPtr` exists but only for opaque byte blobs, not structured Haskell data.

- **Binary serialization is painful**: Haskell's `Binary`/`Serialize` typeclasses require defining instances for every type, don't handle sharing, and produce formats that must be parsed back into heap objects — O(n) allocation and pointer chasing.

### More natural

- **Purity**: most Haskell data is immutable. A frozen `Map Text Int` is referentially transparent — it will be the same next run. No hidden mutation, no stale caches, no invalidation concerns.

- **Info tables describe layout**: every GHC closure carries a pointer to its info table, which encodes the closure type, number of pointer/non-pointer fields, and entry code. This is the same metadata the GC uses to traverse the heap — ghc-fastboot reuses it for serialization. No schema definition needed.

- **Thunks preserve laziness**: unlike compact regions (which require normal form), ghc-fastboot can freeze thunks. A frozen `Map` where most entries are unevaluated thunks takes near-zero space per unevaluated entry and evaluates on demand after thaw. This is impossible in any other serialization approach.

## Why Not Process-Level Snapshots?

The original ghc-fastboot design envisioned process-level snapshots: dump the entire process memory (heap, stack, RTS state) and restore it via mmap, bypassing `hs_init()` entirely. This was implemented (capture.c / restore.c) and worked for trivial cases but was ultimately abandoned.

### The RTS shutdown tax

GHC's RTS interval timer (`-V` flag, default 20ms) adds ~12ms to `hs_exit()` — the shutdown path. For a program with 2.6ms of actual work, the measured wall-clock time is 14.6ms, giving the false impression that startup is slow. The fix is `-with-rtsopts=-V0`, which disables the timer and brings `hs_exit()` down to ~0.1ms. This is deceptive: benchmarking without `-V0` makes every optimization look ineffective.

This observation was critical to the project. What appeared to be a "startup problem" was partly a "shutdown problem" that masked the real performance. With `-V0`, closure-level freeze/thaw alone achieves 2.6ms total — making process-level snapshots unnecessary for the startup use case.

### Why closure-level wins

Process-level snapshots face fundamental obstacles:

1. **TLS / stack canaries**: glibc uses `PTR_MANGLE` to encrypt function pointers stored in `jmp_buf` and thread-local storage. The mangling key is per-process, randomized at `execve()` time, and stored in TLS at a fixed `%fs` offset. A restored process has a different key — every glibc function that uses `longjmp`, `atexit`, or signal handlers will crash or silently corrupt state.

2. **RTS internal state**: the RTS maintains thread-local `Capability` structures, signal handler registrations, timer state, I/O manager state. Restoring these correctly requires intimate knowledge of every RTS subsystem — fragile and version-dependent.

3. **Kernel state**: file descriptors, signal dispositions, process IDs, memory mappings visible to the kernel — none of these survive a snapshot/restore across `execve()` boundaries.

4. **Diminishing returns**: with `-V0`, `hs_init()` + `hs_exit()` costs ~1.6ms. Process-level snapshots can't reduce this below ~0.5ms (the absolute minimum for `execve()` + dynamic linker + stack setup). The potential savings are at most ~1.1ms — not worth the complexity.

Closure-level freeze/thaw sidesteps all of these: it operates entirely within the Haskell heap, above the RTS. No kernel state, no TLS, no glibc internals. The RTS initializes normally, then the frozen data is mapped in. Clean separation.

## Measurement Pitfalls

### The `-V0` lesson

GHC's RTS interval timer (controlled by `-V` flag) defaults to a 20ms tick for context switching and profiling. The timer setup and teardown during `hs_init()` / `hs_exit()` adds 10-12ms of overhead — **purely shutdown cost**, not startup. Without `-V0`, a program that takes 2.6ms to run appears to take 14.6ms.

This led to a wasted week investigating "slow startup" that was actually slow shutdown. The fix is trivial: `-with-rtsopts=-V0` in the cabal file for all benchmark executables. But the lesson is general: always isolate what you're measuring. `hyperfine -N` (no shell) + wall clock includes process lifecycle overhead that may have nothing to do with the code under test.

### Benchmark methodology

All performance numbers in this project use:
- `nix build` (not `cabal run`, which rebuilds and adds overhead)
- `-with-rtsopts=-V0` on all benchmark executables
- `hyperfine -N --warmup 3` for sub-5ms measurements
- `perf stat -e page-faults` to distinguish I/O from computation
- Internal `clock_gettime(CLOCK_MONOTONIC)` timestamps for phase-level breakdown

## GHC Runtime Internals

### The Storage Manager

GHC's storage manager is a generational copying collector with these key structures:

**Megablocks** (1MB): the unit of allocation from the OS. Each megablock is divided into **blocks** (4KB), with block descriptors (`bdescr`) stored at the start of the megablock.

```
Megablock (1MB):
┌──────────────────────────────────────────────────────┐
│ bdescr[0] │ bdescr[1] │ ... │ bdescr[N] │ padding    │ ← FIRST_BLOCK_OFF
├──────────────────────────────────────────────────────┤
│ Block 0 (4KB) │ Block 1 (4KB) │ ... │ Block N (4KB) │
└──────────────────────────────────────────────────────┘
```

**`Bdescr(p)` macro**: given any pointer `p` into the heap, computes the address of its block descriptor by masking and offsetting. This is how the GC finds metadata for any heap object — it's O(1) pointer arithmetic, no lookup table.

**`HEAP_ALLOCED(p)` macro**: checks whether `p` falls within the GC's reserved virtual address range. GHC reserves a 1TB VA range (`mblock_address_space`) at startup. Any pointer within this range is a heap pointer; anything outside is static/code.

### Why External Memory Is Hard

The `Bdescr(p)` macro assumes that every pointer resolves to a valid block descriptor. If you `mmap` memory at an arbitrary address and store a Haskell closure there, `Bdescr(p)` returns a pointer into uninitialized memory. The next GC dereferences this garbage pointer and crashes.

The ghc-fastboot solution: **mmap inside the `mblock_address_space` range** at a fixed offset (900GB into the 1TB range), then **manually initialize the bdescr entries** for each megablock. This makes `Bdescr(p)` return valid descriptors and `HEAP_ALLOCED(p)` return true, so the GC treats our memory as legitimate heap.

### Block Descriptor Setup

Each megablock requires its bdescr array to be initialized:

```c
// Head block: represents the entire megablock as a large object
bdescr *head = Bdescr(first_block);
head->start = first_block;
head->blocks = total_blocks;
head->flags = BF_LARGE | BF_PINNED;  // never moved, never copied
head->gen = oldest_gen;               // no promotion

// Sub-blocks: point back to head
for (int b = 1; b < total_blocks; b++) {
    bdescr *bd = Bdescr(block_n);
    bd->start = first_block;  // same as head
    bd->blocks = 0;           // "part of a larger group"
    bd->flags = BF_LARGE | BF_PINNED;
    bd->gen = oldest_gen;
}

// Link into GC's large object list
dbl_link_onto(head, &oldest_gen->large_objects);
```

`BF_LARGE | BF_PINNED` tells the GC: this is a large object that should never be moved or evacuated. The GC will traverse it for pointers (if needed) but won't try to copy it. `oldest_gen` placement means it's only examined during major GC.

This bdescr initialization is currently the dominant cost of thaw (884µs for 91 megablocks). The mmap/mremap itself is 8µs. Future optimization: lazy bdescr init via userfaultfd, initializing each megablock's descriptors only when the GC first encounters a pointer into it.

### GC Integration: BF_LARGE | BF_PINNED

ghc-fastboot does **not** use compact regions. Instead, it registers memory with the GC using the `BF_LARGE | BF_PINNED` flag combination on manually-initialized block descriptors.

This is a pragmatic choice:

- **`BF_LARGE`**: tells the GC this is a large object. Large objects are managed by relinking their bdescr between generations, never copied. The GC scavenges them (follows pointers inside) but doesn't move them.

- **`BF_PINNED`**: tells the GC this object must never be moved or freed by the collector. Combined with `BF_LARGE`, this creates an immovable, persistent region that the GC is aware of but won't disturb.

- **`oldest_gen` placement**: the region is linked into `oldest_gen->large_objects`, so it's only examined during major GC (infrequent). The `StablePtr` on the root closure serves as a GC root, keeping the entire graph alive.

This combination is simpler than the compact region protocol (no `StgCompactNFDataBlock` headers, no `compactFixupPointers` calls, no block-chain management) and avoids the compact region's normal-form restriction.

### Why Not Compact Regions?

Compact regions (`BF_COMPACT`) are **opaque** to the GC — it never traces inside. This is perfect for fully-evaluated data (constructors only) but prevents freezing thunks: if a thunk inside a compact region is forced and allocates new heap objects, those objects aren't visible to the GC and will be collected.

With `BF_LARGE | BF_PINNED`, the GC *does* trace into our region during major GC. This means thunks inside the frozen data can be safely forced — the GC will find any new objects they allocate. The cost is that major GC walks our bdescrs, but since the data is in `oldest_gen`, this only happens during major collections.

| Aspect | Compact Regions | ghc-fastboot |
|---|---|---|
| GC flag | `BF_COMPACT` | `BF_LARGE \| BF_PINNED` |
| GC traversal | Never traces inside (opaque) | Traces normally during major GC |
| Closure types | Normal form only | All types (thunks, functions, PAPs, ...) |
| Thunk evaluation | Unsafe (GC can't see new objects) | Safe (GC scavenges the region) |
| Setup | Block chain + compact closure + fixup | Manual bdescr init + StablePtr |
| Memory layout | Compact region block chain | Contiguous mmap'd megablocks |

### The Missing Public API

GHC has no public API for registering external memory with the GC. The machinery exists — `Bdescr()`, block flags, generation lists — but it's all internal to the RTS. ghc-fastboot accesses it by:

1. Including RTS internal headers (`rts/storage/Block.h`, `rts/storage/GC.h`)
2. Directly manipulating `bdescr` structs via pointer arithmetic
3. Linking into `oldest_gen->large_objects` via `dbl_link_onto`
4. Calling `getStablePtr` for GC root registration

This works because GHC statically links the RTS, making all internal symbols available. But it's fragile — dependent on RTS struct layouts that can change between GHC versions.

A proper public API would look like:

```haskell
registerExternalHeap :: Ptr a -> Int -> IO ExternalHeapHandle
unregisterExternalHeap :: ExternalHeapHandle -> IO ()
```

This would enable not just ghc-fastboot but any project that needs to bring foreign memory into the GHC heap: shared memory IPC, memory-mapped databases, custom allocators, GPU-managed buffers.

## Snapshot Format Design

### Design Principles

1. **Zero-cost common case**: same binary, fixed VA → zero relocations. The snapshot's raw bytes are directly usable as heap objects without any fixup.

2. **Graceful degradation**: different binary or different VA → relocation table handles it. Different binary but compatible → symbol table + dlsym. Incompatible binary → Merkle fingerprints detect it before corruption.

3. **Packed layout**: closures are copied back-to-back during freeze, regardless of their original heap layout. The snapshot has better locality than the live heap — a compacting serialization pass.

4. **Page-aligned closure data**: the closure data region starts at a page boundary within the snapshot, enabling direct `mmap` without copying. The header and tables are in the preceding pages.

### Relocation Hierarchy

The format supports three levels of relocation, checked in order:

**Level 0 — Zero relocation** (same binary + fixed VA):
All pointers in the closure data are absolute addresses pre-baked during freeze. Internal pointers use `target_va + offset`. Code/static pointers use the actual addresses from the freezing binary. If the thawing binary is the same and the VA is available, every pointer is already correct.

**Level 1 — Delta relocation** (same binary, different VA or ASLR shift):
A single `va_delta` for internal pointers and a single `code_delta` for code pointers. Each relocation entry gets `+= delta`. O(n) in the number of relocations but constant-factor fast (one add per pointer).

**Level 2 — Symbol resolution** (different binary):
Code/static pointers resolved via `dlsym(RTLD_DEFAULT, symbol_name)`. The symbol table stores Z-encoded GHC symbol names. Merkle fingerprints verify structural compatibility before applying.

### The RelocationEntry Format

```c
typedef struct {
    uint32_t offset;       // byte offset within closure data
    uint16_t type;         // RELOC_INTERNAL, RELOC_CODE_PTR, RELOC_STATIC
    uint16_t symbol_idx;   // index into symbol table (0xFFFF = none)
} RelocationEntry;         // 8 bytes
```

8 bytes per relocation is compact but sufficient. `uint32_t offset` limits closure data to 4GB — adequate for all practical use cases. `uint16_t symbol_idx` limits unique symbols to 65534 — a typical snapshot has hundreds, not thousands.

### Merkle Fingerprints

For cross-binary migration safety, each external symbol gets a recursive Merkle fingerprint:

```c
typedef struct {
    uint16_t symbol_idx;
    uint16_t _pad;
    uint64_t ghc_fingerprint;   // GHC's ABI hash (diagnostic only)
    uint8_t  bare_hash[16];     // hash of own bytes, pointers zeroed
    uint8_t  merkle_hash[16];   // hash including transitive dependencies
} FingerprintEntry;             // 40 bytes
```

The bare hash captures the closure's own layout (field types, sizes, padding). The Merkle hash captures the transitive structure — if any dependency changed, the hash changes. Cycles are handled by using the bare hash as a provisional value for back-edges.

This provides structural type checking at the binary level: two closures that are "the same type" in different binaries will have matching Merkle hashes if and only if their layouts are actually compatible.

## Thaw Implementation

### Three Thaw Paths

```
fastboot_thaw_closure(cap, path)
    │
    ├─→ thaw_from_section()         ← ELF section: mremap, zero I/O
    │     _fastboot_section_anchor exists?
    │     header magic/version valid?
    │     mremap(MREMAP_FIXED | MREMAP_DONTUNMAP) → target_va
    │
    ├─→ thaw_from_fd(/proc/self/exe) ← EmbedFooter: mmap from binary
    │     read footer from end of file
    │     footer magic valid?
    │     mmap MAP_PRIVATE from binary file
    │
    └─→ thaw_from_fd(path)          ← standalone .snap file
          mmap MAP_PRIVATE from file
```

### ELF Section Embedding

The most efficient path embeds the snapshot in the binary's ELF image:

1. **Build time**: `embed_section.S` creates a small placeholder `fastboot` section with `"aw"` (alloc, write) flags

2. **Linker script**: `fastboot.ld` places the section after `.bss` in its own PT_LOAD segment, preventing `.bss` overlap when the section is expanded

3. **Snapshot derivation**: run the binary once to freeze, producing `snapshot.snap`

4. **`objcopy --update-section`**: replaces the placeholder with the real snapshot data, expanding the PT_LOAD segment

5. **Runtime**: the ELF loader maps the section into the process address space. `thaw_from_section` calls `mremap(MREMAP_FIXED | MREMAP_DONTUNMAP)` to move the page table entries to the target VA — pure kernel page table manipulation, 8µs for 91MB

### Performance Breakdown

For a 91MB snapshot (1M Vector Text entries):

| Phase | Time | What happens |
|---|---|---|
| Header parse | 4 µs | Read SnapshotHeaderV2 from mapped memory |
| mmap anonymous | 4 µs | Reserve target VA range for bdescr area |
| mremap | 8 µs | Move page table entries from ELF section to target VA |
| Relocation | 0 µs | Same binary + fixed VA: nothing to do |
| bdescr init | 884 µs | Initialize block descriptors for 91 megablocks |
| **Thaw total** | **~900 µs** | |
| RTS hs_init + hs_exit | ~1600 µs | Irreducible runtime overhead |
| **Process total** | **~2600 µs** | 238x faster than 618ms cold start |

Data pages are demand-paged: only pages actually accessed trigger minor page faults (~40ns each). A CLI tool that touches 100 entries out of 1M pays for ~100 pages, not ~23,000.

## Key Design Decisions

### Fixed VA at 900GB Offset

The target VA is `0x4200000000 + 900GB + FIRST_BLOCK_OFF` — 900GB into GHC's 1TB `mblock_address_space`. This ensures:

- `HEAP_ALLOCED(p)` returns true for all frozen pointers
- `Bdescr(p)` resolves to our manually-initialized descriptors
- The address is far above the active GHC heap (which grows from the bottom), avoiding collisions
- Same address across runs → `va_delta = 0` → zero internal relocations

### Packed Back-to-Back Layout

During freeze, the closure walker copies each discovered closure into a contiguous buffer with no gaps:

```c
size_t offset = s->buffer_used;
memcpy(s->buffer + offset, closure, size);
s->buffer_used += size;
```

This produces a snapshot with better locality than the original heap — closures that are logically related (part of the same data structure) end up on adjacent pages, even if they were scattered across different GC generations on the live heap. The snapshot is a compacting copy, like a compact region but supporting all closure types.

### BFD Linker Requirement

The `fastboot` ELF section requires the BFD linker (`-fuse-ld=bfd`). The Gold linker aggressively strips custom sections even with `--undefined` symbols. BFD respects section placement directives and properly handles `INSERT AFTER .bss` in linker scripts.

## Future Directions

### Thunk Serialization

Unlike compact regions (normal form only), ghc-fastboot can freeze **thunks** — unevaluated computations. A frozen `Map` where 90% of entries are unevaluated thunks takes near-zero space per thunk and evaluates on demand after thaw. This is a unique capability: lazy persistence.

The walker encounters a thunk, copies it as-is (info table pointer + free variables), and records relocations for its code pointer. On thaw, the thunk is a valid GHC closure that evaluates normally when forced.

**Limitation**: BLACKHOLEs cannot be frozen. A BLACKHOLE means a thread is mid-evaluation — the info table has been overwritten and the original thunk is lost. Freeze must happen when evaluation is quiescent (no in-flight thunk evaluation for the target data).

### Multi-Runtime Shared Images

The fixed VA design enables multiple Haskell runtimes to share frozen data:

- **Shared page cache**: multiple processes mmap the same snapshot file. The kernel shares physical pages via the page cache. Each process gets CoW semantics via `MAP_PRIVATE`.

- **Daemon architecture**: a fastboot daemon holds snapshots in shared memory, manages lifecycle (freeze once, serve to many, evict when stale), verifies binary compatibility, and provides fds to clients.

- **Cross-process thunk evaluation**: Runtime A thaws a frozen image, encounters a thunk. Instead of evaluating locally, it delegates to Runtime B (which has the same image at the same VA). B evaluates the thunk, writes an IND (indirection) closure pointing to the result in a shared region. A follows the IND transparently.

### Composable Images

Frozen images can reference other frozen images. Each image gets a VA slot in the 1TB range:

```
Image A (VA slot 900GB): dictionary, 10M entries
Image B (VA slot 901GB): search index, pointers into A
Image C (VA slot 902GB): user model, references A and B
```

Cross-image pointers are absolute addresses. If both images are loaded at their expected VAs — zero relocation. The snapshot header would carry a dependency table listing required images and their expected VAs.

This is a **data linker**: freeze = compile, snapshot = object file, daemon = dynamic linker/loader. Like shared libraries but for data structures.

### Distributed HPC

The packed snapshot format is network-ready:

- **Send**: the snapshot buffer is a contiguous byte sequence, sendable via RDMA or TCP
- **Receive**: mmap into the target VA, apply code pointer relocations (same binary → single delta)
- **Result**: native GHC closures in the remote heap, no deserialization

For distributed-process / Cloud Haskell, this replaces `Binary` serialization with direct heap transfer. Messages become mmap'd closure graphs instead of serialized byte streams.

With thunk serialization, this enables **work stealing**: send a partially-evaluated computation (thunk + its closure environment) to another node for evaluation. The thunk's free variables are in the frozen image, valid at the same VA on the remote node.

### TSO Serialization (Research Direction)

GHC's green threads (TSOs) are heap objects with heap-allocated stacks. At a safe point, all execution state is in the TSO/stack — no native TLS, no kernel thread state. This makes them theoretically serializable.

However, stack frames contain **return addresses** that point mid-function (not to entry points). These cannot be resolved via `dlsym` — they encode control flow state in the program counter position. Serializing stacks would require compiler support to make continuation points addressable as symbols.

**Practical boundary**: freeze data (closures, thunks, functions), not control flow (stacks, threads). This covers virtually all real use cases.

### Linear Types for Safe Lifecycle

Linear Haskell types can enforce safe lifecycle management for shared images:

```haskell
-- Daemon hands out linear tokens
acquire :: ImageName -> (Token %1 -> IO a) -> IO a

-- Token ensures exactly-once release
withImage :: Token %1 -> (forall s. Image s -> IO a) -> (a, Token)
```

Linearity guarantees: no use-after-unmap (the token is consumed), no double-free (exactly-once semantics), daemon knows when all clients have released.

## References

### GHC RTS Source

- `rts/sm/GC.c` — garbage collector, closure traversal
- `rts/sm/Evac.c` — evacuation, `evacuate_compact` for compact region handling
- `rts/sm/CNF.c` — compact normal forms, `compactAllocateBlock`, `compactFixupPointers`
- `rts/include/rts/storage/Block.h` — `Bdescr` macro, block flags, megablock layout
- `rts/include/rts/storage/InfoTables.h` — info table structure, closure type enumeration
- `rts/include/rts/storage/GC.h` — generation structure, `oldest_gen`, `large_objects`
- `rts/PrimOps.cmm` — compact region primops (reference for Cmm calling convention)

### Prior Art

- V8 startup snapshots: [V8 blog — Custom startup snapshots](https://v8.dev/blog/custom-startup-snapshots)
- Emacs portable dumper: [Emacs 27 pdump](https://www.gnu.org/software/emacs/manual/html_node/elisp/Building-Emacs.html)
- GraalVM Native Image: [native-image heap snapshotting](https://www.graalvm.org/reference-manual/native-image/)
- CRaC: [Coordinated Restore at Checkpoint](https://wiki.openjdk.org/display/crac)
- BEAM persistent terms: [Erlang persistent_term module](https://www.erlang.org/doc/man/persistent_term.html)
- Well-Typed: [Functions in Compact Regions](https://well-typed.com/blog/2020/03/functions-in-compact-regions/)
- Edward Z. Yang: compact region initial implementation (GHC 8.2)

### This Project

- [Snapshot Format v2 Specification](plans/snapshot-format-v2-spec.md)
- [GHC Compact Regions and Runtime Limitations](ghc-compact-regions-and-runtime-limitations.md)
