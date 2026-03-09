# Snapshot Format v2 Specification

## Overview

Binary format for serialized GHC closure graphs. Designed for:
- **Zero-copy thaw**: mmap CoW at a fixed virtual address — zero relocations for same-binary
- **Embedding** in ELF sections (`.fastboot`) or standalone files
- **Migration**: cross-binary compatibility via symbol-based relocations
- **Integrity**: recursive Merkle fingerprints verify cross-binary structural compatibility

## File Layout

```
┌─────────────────────────────────┐  offset 0
│ SnapshotHeader (128 bytes)      │
├─────────────────────────────────┤  header.reloc_table_offset
│ RelocationEntry[] (8 bytes ea)  │
├─────────────────────────────────┤  header.symbol_table_offset
│ SymbolEntry[] (variable)        │
├─────────────────────────────────┤  header.fingerprint_table_offset
│ FingerprintEntry[] (40 bytes ea)│
├─────────────────────────────────┤  header.closure_data_offset (PAGE-ALIGNED)
│ Closure data                    │
│  (root closure at offset 0)     │
│  All pointers are ABSOLUTE:     │
│   internal → target_va + offset │
│   code/static → actual address  │
└─────────────────────────────────┘
```

All offsets are relative to the start of the snapshot (byte 0 of SnapshotHeader).
All multi-byte integers are **native endian** (snapshot is same-arch only).
**Closure data offset is page-aligned** to enable direct `mmap`.

## Header

```c
#define FASTBOOT_MAGIC   0x4748435F534E4150ULL  /* "GHC_SNAP" */
#define FASTBOOT_VERSION 2

typedef struct {
    uint64_t magic;                // FASTBOOT_MAGIC
    uint32_t version;              // 2
    uint32_t flags;                // SnapshotFlags

    // Binary identity (hash of .text + .rodata only)
    // These contain info tables, static closures, entry code — what relocations target
    // Excludes .data (mutable), .bss, debug sections, build IDs
    // Same-hash → skip fingerprint verification, just apply code_delta
    uint8_t  binary_hash[32];      // SHA-256 of immutable code/data segments

    // Table locations (offsets from snapshot start)
    uint64_t reloc_table_offset;
    uint32_t n_relocations;
    uint32_t _pad0;

    uint64_t symbol_table_offset;
    uint32_t n_symbols;
    uint32_t _pad1;

    uint64_t fingerprint_table_offset;
    uint32_t n_fingerprints;
    uint32_t _pad2;

    // Closure data
    uint64_t closure_data_offset;  // page-aligned for mmap
    uint64_t closure_data_size;    // bytes of closure data

    // Addresses baked into closure data
    uint64_t snap_text_base;       // .text base when snapshot was taken
    uint64_t target_va;            // fixed virtual address for zero-copy thaw
                                   // All internal pointers are absolute: target_va + offset
                                   // All code/static pointers use snap_text_base addresses
                                   // If mmap succeeds at target_va with same binary → zero relocations
} SnapshotHeader;  // 128 bytes, padded
```

### Flags

```c
enum SnapshotFlags {
    SNAP_FLAG_SYMBOLS      = 0x01, // symbol table present (for migration)
    SNAP_FLAG_FINGERPRINTS = 0x02, // fingerprint table present
    SNAP_FLAG_FIXED_VA     = 0x04, // closure data uses pre-baked absolute addresses at target_va
};
```

## Relocation Table

Array of fixed-size entries. Each entry identifies one pointer-sized field
in the closure data that needs fixup at thaw time.

```c
typedef struct {
    uint32_t offset;       // byte offset within closure data
    uint16_t type;         // RelocationType
    uint16_t symbol_idx;   // index into symbol table (for RELOC_CODE_PTR)
                           // 0xFFFF = no symbol (hash-only mode)
} RelocationEntry;  // 8 bytes
```

### Relocation Types

```c
enum RelocationType {
    RELOC_INTERNAL  = 0,   // pointer within the closure data region
    RELOC_CODE_PTR  = 1,   // pointer into .text/.rodata (info table, return addr)
    RELOC_STATIC    = 2,   // pointer to a static closure (e.g., True, [])
};
```

### Thaw Strategies

**Fast path (same binary, VA available):**
All pointers in closure data are pre-baked absolute addresses.
`mmap MAP_PRIVATE | MAP_FIXED` at `target_va` → zero relocations.
This is the common case (same binary re-run).

**Medium path (same binary, VA unavailable):**
`mmap MAP_PRIVATE` at fallback address. Apply relocations:
- RELOC_INTERNAL: `*slot = *slot - target_va + load_base`
- RELOC_CODE_PTR/RELOC_STATIC: no fixup (same binary, code_delta = 0 if ASLR matches; otherwise `+= code_delta`)

**Slow path (different binary):**
Apply all relocations. Code/static pointers resolved via `dlsym` from symbol table.
Fingerprint verification required.

### Fixup Algorithm (when relocations needed)

At thaw time, given:
- `load_base`: address where closure data is loaded
- `code_delta`: current `.text` base minus `snap_text_base`

```c
for each relocation entry r:
    uint64_t *slot = (uint64_t *)(load_base + r.offset);
    switch (r.type) {
        case RELOC_INTERNAL:
            // Was: target_va + X → now: load_base + X
            *slot = *slot - target_va + load_base;
            break;
        case RELOC_CODE_PTR:
        case RELOC_STATIC:
            if (binary_hash_matches) {
                *slot += code_delta;
            } else {
                // Migration: resolve via symbol table
                *slot = resolve_symbol(symbols[r.symbol_idx]);
            }
            break;
    }
```

**Pointer tags**: Relocation entries store the tag bits in the pointed-to value.
The fixup preserves them: `code_delta` is always page-aligned so the low 3 bits
are unaffected by addition.

## Symbol Table

Variable-length entries. Only present when `SNAP_FLAG_SYMBOLS` is set.
Maps symbol indices to ELF symbol names for cross-binary migration.

```c
typedef struct {
    uint64_t snap_addr;        // address at snapshot time (for verification)
    uint16_t name_len;         // length of symbol name (excluding NUL)
    // followed by: char name[name_len + 1] (NUL-terminated, padded to 8-byte boundary)
} SymbolEntry;
```

Symbol names use GHC's Z-encoding mangled form, e.g.:
- `ghczmprim_GHCziTypes_Izh_con_info` (Int constructor info table)
- `base_GHCziBase_id_closure` (GHC.Base.id static closure)
- `stg_IND_info` (indirection info table, RTS)

At thaw time with hash mismatch, `resolve_symbol` does:
1. `dlsym(RTLD_DEFAULT, name)` → resolved address
2. If NULL → snapshot incompatible, abort
3. Replace the stored address with the resolved one

## Fingerprint Table

Present when `SNAP_FLAG_FINGERPRINTS` is set. Required for cross-binary migration.

### The Problem

GHC's Z-encoded symbol name (including unit ID / ABI hash) guarantees
identity **within one binary**. But across different binaries, the same
symbol name can resolve to a structurally different closure — the symbol
identifies the closure itself but says nothing about the static closures
it transitively depends on. If `foo_closure` points to `bar_closure` and
`bar` changed in the new binary, resolving `foo` by name succeeds but
the runtime graph is inconsistent.

### Solution: Recursive Merkle Fingerprints (No Symbol Names)

Each static object referenced by the snapshot gets a multi-level
fingerprint entry. Four fields capture identity at different granularities:

```c
typedef struct {
    uint16_t symbol_idx;          // index into symbol table (for dlsym lookup)
    uint16_t _pad;
    uint64_t ghc_fingerprint;     // GHC's ABI fingerprint (from original binary's .hi)
                                  // diagnostic only — not recomputable from a different binary
    uint8_t  bare_hash[16];       // hash of own bytes, pointers zeroed
    uint8_t  merkle_hash[16];     // hash of own bytes + recursive child hashes
} FingerprintEntry;  // 40 bytes
```

### Hash Construction (at freeze time)

```
merkle(obj, memo):
    if obj in memo: return memo[obj]

    // Step 1: bare hash (own bytes only, pointers zeroed)
    buf = copy(obj, closure_sizeW(obj) * WORD_SIZE)
    for each pointer field at offset p:
        memset(buf + p, 0, WORD_SIZE)
    bare = hash_128(buf)
    memo[obj] = bare                       // store provisional bare hash

    // Step 2: full hash (own bytes + child Merkle hashes)
    data = buf
    for each pointer field target child:
        data = data || merkle(child, memo) // cycle → returns child's bare hash
    full = hash_128(data)

    memo[obj] = full                       // upgrade to full Merkle hash
    return full
```

Properties:
- **No symbol names in hash**: purely structural, stable across binaries
- **Recursive**: captures full transitive dependency structure
- **Cycle-safe**: back-edges use the child's bare hash (already in memo)
- **Deterministic**: traversal follows pointer fields in declaration order
- **Memoized**: each static object hashed exactly once

### Cycle Handling

When `merkle(child, memo)` finds `child` already in `memo`, it returns
the stored value — which is the **bare hash** (own bytes, pointers zeroed).
This is stable because:
- Bare hash depends only on the node's own non-pointer content
- Same content → same bare hash, regardless of address or name
- Different content → different bare hash → parent's full hash changes

Example: mutually recursive `even'/odd'`:
```
merkle(even') → memo[even'] = bare(even')
  → merkle(odd')  → memo[odd'] = bare(odd')
    → merkle(even') → returns memo[even'] = bare(even')  ← cycle cut
    → odd'.full = hash(odd'.buf || bare(even'))
  → even'.full = hash(even'.buf || odd'.full)
```

### Migration Verification (Cascade)

`fastboot-migrate` checks each level in order, failing fast:

```
for each FingerprintEntry F in snapshot:
    sym_name = symbols[F.symbol_idx].name

    // Level 1: symbol resolution
    new_addr = dlsym(new_binary, sym_name)
    if !new_addr: ABORT "%s: symbol not found"

    // Level 2: bare hash (own layout)
    new_bare = bare_hash(read_object(new_binary, new_addr))
    if new_bare != F.bare_hash:
        ABORT "%s: closure layout changed"

    // Level 3: Merkle hash (transitive dependencies)
    new_merkle = merkle(read_object(new_binary, new_addr), memo)
    if new_merkle != F.merkle_hash:
        ABORT "%s: transitive dependency changed"

    // Note: F.ghc_fingerprint is stored for diagnostics but not
    // checked here — it cannot be recomputed from the new binary alone.
```

Each level catches a different class of incompatibility:

| Level | Check | Catches |
|-------|-------|---------|
| 1. Symbol name | `dlsym` resolves? | Renamed/removed types, package version change |
| 2. Bare hash | Own bytes match? | Layout changes (field reordering, padding, type) |
| 3. Merkle hash | Transitive structure? | Dependency changed but this node stayed same |
| (stored) GHC fingerprint | Diagnostic | Human-readable ABI info from original build |

## ELF Section Embedding

Snapshot data is stored as a `.fastboot` ELF section:

```bash
objcopy --add-section .fastboot=snapshot.snap \
        --set-section-flags .fastboot=alloc,readonly \
        binary binary
```

Detection at runtime via linker-generated symbols:

```c
extern char __start_fastboot[] __attribute__((weak));
extern char __stop_fastboot[]  __attribute__((weak));

bool has_embedded_snapshot(void) {
    return &__start_fastboot != NULL
        && &__stop_fastboot != NULL
        && __stop_fastboot > __start_fastboot;
}
```

For mutable fixup, CoW mmap over the section:

```c
size_t len = __stop_fastboot - __start_fastboot;
void *rw = mmap(__start_fastboot, len,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
memcpy(rw, __start_fastboot, len);
// now rw == __start_fastboot, writable via CoW
```

## Thaw Sequence

1. Locate snapshot (ELF section or standalone file)
2. Validate `magic`, `version`
3. Check `binary_hash` against hash of running executable's static segments
4. Attempt `mmap(target_va, size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_FIXED_NOREPLACE, fd, closure_data_offset)`
5. **If mmap at target_va succeeds AND binary_hash matches:**
   - Zero relocations needed — all pointers are already correct
   - Skip directly to GC setup
6. **If target_va unavailable:** `allocGroup(n_blocks)`, `mmap MAP_PRIVATE|MAP_FIXED` over it, apply relocations
7. **If binary changed:** apply relocations with `dlsym` resolution
8. Set up `bdescr`: `BF_LARGE | BF_PINNED`, `oldest_gen`, link into `large_objects`
9. `getStablePtr(root_closure)` → permanent GC root
10. Return tagged pointer to root closure

### Fixed Virtual Address Selection

The `target_va` is chosen at freeze time to avoid conflicts:
- Must not overlap the GHC heap (`0x4200000000` region)
- Must not overlap `.text`/`.data`/stack
- Recommended: `0x200000000000` (high user-space, typically unused)
- The address is stored in the snapshot header so thaw knows where to map

### GC Integration

For the fast path (mmap at target_va), the region is outside the RTS block allocator's
megablock space. GC integration options:
- **Option A**: `allocGroup` at a known address, `mmap MAP_FIXED` over it (current approach)
- **Option B**: `mmap` independently, create `bdescr` entries manually, register as large object
- **Option C**: Use `StablePtr` on a wrapper `ByteArray#` that references the mmap'd region

Option A is simplest — the RTS block allocator gives us tracked memory, and we
overlay it with the file-backed CoW mapping.

## Freeze Sequence (Closure Graph Walk)

1. Starting from root closure, BFS/DFS walk the closure graph
2. For each closure:
   - Copy closure data into a contiguous buffer
   - For each pointer field:
     - If points to another heap closure in our walk → `RELOC_INTERNAL`
     - If points to static closure or info table → `RELOC_CODE_PTR` or `RELOC_STATIC`
     - Record the field's offset in the relocation table
3. **Pre-bake absolute addresses** in closure data:
   - Internal pointers: `target_va + buffer_offset` (not buffer-relative)
   - Code/static pointers: leave as current absolute addresses
4. For each unique code/static pointer:
   - Look up ELF symbol name via `dladdr()`
   - Add to symbol table (deduplicated)
5. *(Optional, for migration)* Compute Merkle fingerprints and binary_hash
6. Record `snap_text_base` and `target_va`
7. Write header + tables + closure data (closure data at page-aligned offset)

### Closure Graph Walking Details

The walker uses `get_itbl(closure)->type` to determine closure layout:
- `CONSTR_*`: payload has pointer and non-pointer fields per info table layout
- `THUNK_*`: same layout, but thunk bodies not evaluated
- `FUN_*`: function closures, pointer fields in payload
- `AP`, `PAP`: applied function + argument stack
- `IND`: single pointer to indirectee (follow through)
- `BLACKHOLE`: treat like IND
- `MUT_VAR_*`, `MVAR_*`, `MUT_ARR_PTRS_*`: mutable objects with pointer arrays

Each pointer field that points outside the copied region becomes an external
reference (either static/code or an error if it points to uncaptured heap data).

## fastboot-migrate Tool

Offline tool for patching snapshots for new binaries.

```
fastboot-migrate --old-binary=./app-v1 --new-binary=./app-v2 snapshot.snap
```

Algorithm:
1. Parse snapshot header, verify `binary_hash` matches `old-binary`
2. Read ELF symbol tables from both old and new binaries
3. For each symbol in the snapshot's symbol table:
   - Find address in new binary's symbol table
   - If not found → error (incompatible)
4. Verify fingerprints: recompute Merkle hashes from new binary,
   compare against stored fingerprints. Abort if any mismatch.
5. Recompute relocations with new addresses
6. Update `binary_hash` to new binary's hash
7. Update `snap_text_base` to new binary's `.text` base
8. Write patched snapshot

## Version History

| Version | Changes |
|---------|---------|
| 1 | Process-level snapshot (mmap regions, jmp_buf) |
| 2 | Closure-level freeze/thaw, symbol relocations, Merkle fingerprints |
| 2.1 | Fixed VA + mmap CoW thaw, page-aligned closure data, zero-reloc fast path |
