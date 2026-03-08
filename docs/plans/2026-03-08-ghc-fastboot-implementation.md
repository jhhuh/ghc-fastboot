# GHC Fastboot Implementation Plan

> **For Claude:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task.

**Goal:** Achieve sub-5ms startup for Haskell CLI programs by snapshotting initialized process state at build time and restoring via mmap at runtime.

**Architecture:** Two-layer approach — per-expression `frozen` (core primitive using Cmm primop + C closure walker) built first, then composed into process-level snapshot with binary embedding. Uses `inline-cmm` for Cmm code inside Haskell source files.

**Tech Stack:** GHC 9.8.2 (nixpkgs 24.11), inline-cmm (GitHub overlay), C (capture/restore/relocate), Nix flake, hyperfine + perf for benchmarking.

---

### Task 1: Nix Flake Setup

**Files:**
- Create: `flake.nix`
- Create: `.envrc`
- Create: `.gitignore`

**Step 1: Write flake.nix**

```nix
{
  description = "GHC Fastboot — snapshot/restore for instant Haskell startup";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-24.11";
    flake-utils.url = "github:numtide/flake-utils";
    inline-cmm = {
      url = "github:jhhuh/inline-cmm";
      flake = false;
    };
  };

  outputs = { self, nixpkgs, flake-utils, inline-cmm }:
    flake-utils.lib.eachDefaultSystem (system:
      let
        pkgs = import nixpkgs {
          inherit system;
          overlays = [
            (final: prev: {
              haskellPackages = prev.haskellPackages.override {
                overrides = hfinal: hprev: {
                  inline-cmm = hfinal.callCabal2nix "inline-cmm" inline-cmm {};
                };
              };
            })
          ];
        };
        hpkgs = pkgs.haskellPackages;
      in {
        devShells.default = pkgs.mkShell {
          buildInputs = [
            hpkgs.ghc
            hpkgs.cabal-install
            hpkgs.inline-cmm
            pkgs.hyperfine
            pkgs.linuxPackages.perf
            pkgs.zstd
            pkgs.overmind
            pkgs.tmux
          ];
        };
      }
    );
}
```

**Step 2: Write .envrc**

```
use flake
```

**Step 3: Write .gitignore**

```
dist-newstyle/
result
.direnv/
*.o
*.hi
*.snap
*.snapshot
```

**Step 4: Verify flake evaluates**

Run: `nix develop -c ghc --version`
Expected: `The Glorious Glasgow Haskell Compilation System, version 9.8.2` (or whatever nixpkgs 24.11 provides)

**Step 5: Commit**

```bash
git add flake.nix .envrc .gitignore
git commit -m "Add nix flake with GHC, inline-cmm overlay, and dev tools"
```

---

### Task 2: Cabal Project Skeleton

**Files:**
- Create: `cabal.project`
- Create: `ghc-fastboot.cabal`
- Create: `lib/FastBoot.hs` (module stub)
- Create: `bench/minimal/Main.hs`
- Create: `bench/mini-fzf/Main.hs`

**Step 1: Write cabal.project**

```
packages: .
```

**Step 2: Write ghc-fastboot.cabal**

```cabal
cabal-version: 3.0
name:          ghc-fastboot
version:       0.1.0.0
synopsis:      Snapshot/restore for instant Haskell startup

library
  exposed-modules: FastBoot
  hs-source-dirs:  lib
  build-depends:
    base >= 4.19 && < 5,
    inline-cmm
  default-language: GHC2021
  ghc-options: -Wall
  c-sources:
    cbits/capture.c
    cbits/restore.c
    cbits/relocate.c
    cbits/embed.c
  include-dirs: cbits

executable bench-minimal
  main-is: Main.hs
  hs-source-dirs: bench/minimal
  build-depends:
    base >= 4.19 && < 5,
    ghc-fastboot
  default-language: GHC2021
  ghc-options: -Wall -O2 -static
  -- Static linking for deterministic snapshot addresses

executable bench-mini-fzf
  main-is: Main.hs
  hs-source-dirs: bench/mini-fzf
  build-depends:
    base >= 4.19 && < 5,
    ghc-fastboot,
    vector,
    text,
    bytestring
  default-language: GHC2021
  ghc-options: -Wall -O2 -static
```

**Step 3: Write lib/FastBoot.hs stub**

```haskell
module FastBoot
  ( frozen
  , snapshotHere
  ) where

-- | Freeze the result of an IO action. First run evaluates and snapshots
-- the closure graph. Subsequent runs restore from the snapshot file.
frozen :: FilePath -> IO a -> a
frozen _path action = error "FastBoot.frozen: not yet implemented"

-- | Mark the snapshot point for process-level snapshot.
-- Everything before this call is captured at build time.
snapshotHere :: IO ()
snapshotHere = error "FastBoot.snapshotHere: not yet implemented"
```

**Step 4: Write bench/minimal/Main.hs**

```haskell
module Main where

import System.IO (hFlush, stdout)

main :: IO ()
main = do
  putStrLn "hello"
  hFlush stdout
```

**Step 5: Write bench/mini-fzf/Main.hs stub**

```haskell
module Main where

import qualified Data.Text as T
import qualified Data.Text.IO as TIO
import qualified Data.Vector as V
import System.IO (hFlush, stdout)

-- Simulated expensive initialization
buildIndex :: IO (V.Vector T.Text)
buildIndex = do
  -- Read a large word list or generate synthetic data
  let entries = V.fromList [ T.pack (show i) | i <- [1..100000 :: Int] ]
  pure entries

main :: IO ()
main = do
  idx <- buildIndex
  putStrLn $ "index size: " <> show (V.length idx)
  hFlush stdout
```

**Step 6: Create cbits directory with empty placeholder files**

```bash
mkdir -p cbits
touch cbits/capture.c cbits/restore.c cbits/relocate.c cbits/embed.c
```

Each C file should contain just:
```c
/* placeholder */
```

**Step 7: Verify it builds**

Run: `nix develop -c cabal build all`
Expected: builds successfully (with warnings about unused stubs)

**Step 8: Commit**

```bash
git add cabal.project ghc-fastboot.cabal lib/ bench/ cbits/
git commit -m "Add cabal project skeleton with library and benchmarks"
```

---

### Task 3: Baseline Boot Time Measurement

**Files:**
- Create: `tools/measure.c`
- Create: `tools/measure.sh`

**Step 1: Write tools/measure.c — precise external timer**

```c
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

// Measures wall-clock time from fork+exec to child exit.
// Usage: ./measure <program> [args...]
int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr, "usage: measure <program> [args...]\n");
        return 1;
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pid_t pid = fork();
    if (pid == 0) {
        // Child: redirect stdout to /dev/null to avoid terminal I/O noise
        freopen("/dev/null", "w", stdout);
        execvp(argv[1], &argv[1]);
        perror("execvp");
        _exit(127);
    }

    int status;
    waitpid(pid, &status, 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    long ns = (t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec);
    printf("%.3f ms\n", ns / 1e6);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
```

**Step 2: Write tools/measure.sh — comparison script**

```bash
#!/usr/bin/env bash
set -euo pipefail

echo "=== Baseline Boot Time Measurements ==="
echo ""

MEASURE="./tools/measure"

# Build measure tool
gcc -O2 -o "$MEASURE" tools/measure.c

# Build Haskell benchmarks
nix develop -c cabal build bench-minimal bench-mini-fzf 2>/dev/null

MINIMAL=$(nix develop -c cabal list-bin bench-minimal 2>/dev/null)
MINIFZF=$(nix develop -c cabal list-bin bench-mini-fzf 2>/dev/null)

echo "--- bench-minimal (10 runs) ---"
for i in $(seq 1 10); do
    $MEASURE "$MINIMAL"
done

echo ""
echo "--- bench-mini-fzf (10 runs) ---"
for i in $(seq 1 10); do
    $MEASURE "$MINIFZF"
done

echo ""
echo "--- hyperfine comparison ---"
hyperfine -N --warmup 5 \
    "$MINIMAL" \
    "$MINIFZF" \
    "/usr/bin/true"
```

**Step 3: Run baseline measurements**

Run: `nix develop -c bash tools/measure.sh`
Expected: numbers for each benchmark; save output to `artifacts/logs/baseline.txt`

**Step 4: Save results**

```bash
mkdir -p artifacts/logs
nix develop -c bash tools/measure.sh | tee artifacts/logs/baseline.txt
```

**Step 5: Commit**

```bash
git add tools/ artifacts/logs/baseline.txt
git commit -m "Add boot time measurement tools and baseline results"
```

---

### Task 4: C Infrastructure — Snapshot File Format

**Files:**
- Create: `cbits/fastboot.h` (shared header with format definitions)
- Modify: `cbits/capture.c` (snapshot writing)
- Modify: `cbits/restore.c` (snapshot reading)

**Step 1: Write cbits/fastboot.h**

```c
#ifndef FASTBOOT_H
#define FASTBOOT_H

#include <stdint.h>
#include <stddef.h>

#define FASTBOOT_MAGIC 0x4748435F534E4150ULL  /* "GHC_SNAP" */
#define FASTBOOT_VERSION 1

// Snapshot file layout:
// [SnapshotHeader]
// [SnapshotRegion × n_regions]
// [RelocationEntry × n_relocations]
// [compressed page data]

typedef struct {
    uint64_t magic;
    uint32_t version;
    uint32_t n_regions;
    uint32_t n_relocations;
    uint32_t flags;              // reserved
    uint64_t entry_point;        // instruction pointer to resume at
    uint64_t stack_pointer;      // stack pointer to restore
    uint64_t text_base;          // .text base address at snapshot time
    uint8_t  binary_hash[32];    // SHA-256 of the binary for safety check
    uint64_t data_offset;        // offset to compressed page data
    uint64_t data_size;          // size of compressed page data
    uint64_t uncompressed_size;  // uncompressed size of page data
} SnapshotHeader;

typedef struct {
    uint64_t addr;       // virtual address
    uint64_t size;       // region size in bytes
    uint32_t perms;      // mmap permissions (PROT_READ | PROT_WRITE | ...)
    uint32_t offset;     // offset into page data blob
} SnapshotRegion;

typedef struct {
    uint64_t offset;     // offset within snapshot data to patch
    uint8_t  type;       // relocation type (see enum below)
    uint8_t  reserved[7];
} RelocationEntry;

enum RelocationType {
    RELOC_CODE_PTR = 1,  // pointer into .text (info table, return addr, etc.)
};

// Append-to-binary footer (written at the very end of the executable)
typedef struct {
    uint64_t snapshot_offset;  // byte offset from start of file
    uint64_t snapshot_size;    // total snapshot size
    uint64_t magic;            // FASTBOOT_MAGIC (for detection)
} EmbedFooter;

// API
int  fastboot_capture(const char *path, void *root, uint64_t ip, uint64_t sp);
int  fastboot_restore(const char *path, uint64_t *out_ip, uint64_t *out_sp);
int  fastboot_embed(const char *exe_path, const char *snapshot_path);
int  fastboot_restore_embedded(uint64_t *out_ip, uint64_t *out_sp);

#endif /* FASTBOOT_H */
```

**Step 2: Write cbits/capture.c — skeleton with /proc/self/maps reading**

```c
#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

// Parse one line of /proc/self/maps
// Format: addr_start-addr_end perms offset dev inode pathname
static int parse_maps_line(const char *line,
                           uint64_t *start, uint64_t *end,
                           uint32_t *perms, char *pathname, size_t pathlen) {
    unsigned long s, e;
    char r, w, x, p;
    unsigned long offset;
    unsigned int dev_major, dev_minor;
    unsigned long inode;

    int n = sscanf(line, "%lx-%lx %c%c%c%c %lx %x:%x %lu %255s",
                   &s, &e, &r, &w, &x, &p,
                   &offset, &dev_major, &dev_minor, &inode, pathname);

    if (n < 10) return -1;
    if (n < 11) pathname[0] = '\0';

    *start = s;
    *end = e;
    *perms = 0;
    if (r == 'r') *perms |= PROT_READ;
    if (w == 'w') *perms |= PROT_WRITE;
    if (x == 'x') *perms |= PROT_EXEC;

    return 0;
}

// Read /proc/self/maps and collect regions
// Returns number of regions, fills regions array (caller provides buffer)
static int read_maps(SnapshotRegion *regions, int max_regions) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;

    char line[512];
    char pathname[256];
    int count = 0;

    while (fgets(line, sizeof(line), f) && count < max_regions) {
        uint64_t start, end;
        uint32_t perms;
        pathname[0] = '\0';

        if (parse_maps_line(line, &start, &end, &perms, pathname, sizeof(pathname)) < 0)
            continue;

        // Skip non-interesting regions
        if (strcmp(pathname, "[vdso]") == 0) continue;
        if (strcmp(pathname, "[vsyscall]") == 0) continue;
        if (strcmp(pathname, "[vvar]") == 0) continue;
        // Skip file-backed read-only mappings (shared libraries, binary code)
        if (pathname[0] == '/' && !(perms & PROT_WRITE)) continue;

        regions[count].addr = start;
        regions[count].size = end - start;
        regions[count].perms = perms;
        regions[count].offset = 0;  // filled in later
        count++;
    }

    fclose(f);
    return count;
}

int fastboot_capture(const char *path, void *root,
                     uint64_t ip, uint64_t sp) {
    SnapshotRegion regions[256];
    int n_regions = read_maps(regions, 256);
    if (n_regions < 0) return -1;

    // TODO: filter with SOFT_DIRTY
    // TODO: serialize regions to file
    // TODO: compress with zstd
    // TODO: write header

    (void)path; (void)root; (void)ip; (void)sp;
    fprintf(stderr, "fastboot_capture: found %d regions\n", n_regions);
    return 0;
}
```

**Step 3: Write cbits/restore.c — skeleton**

```c
#include "fastboot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

int fastboot_restore(const char *path,
                     uint64_t *out_ip, uint64_t *out_sp) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;

    SnapshotHeader header;
    if (read(fd, &header, sizeof(header)) != sizeof(header)) {
        close(fd);
        return -1;
    }

    if (header.magic != FASTBOOT_MAGIC) {
        fprintf(stderr, "fastboot_restore: bad magic\n");
        close(fd);
        return -1;
    }

    // TODO: read regions, mmap them, apply relocations
    *out_ip = header.entry_point;
    *out_sp = header.stack_pointer;

    close(fd);
    return 0;
}

int fastboot_restore_embedded(uint64_t *out_ip, uint64_t *out_sp) {
    // Read own executable to find appended snapshot
    int fd = open("/proc/self/exe", O_RDONLY);
    if (fd < 0) return -1;

    // Seek to footer
    off_t file_size = lseek(fd, 0, SEEK_END);
    if (file_size < (off_t)sizeof(EmbedFooter)) {
        close(fd);
        return -1;
    }

    lseek(fd, file_size - sizeof(EmbedFooter), SEEK_SET);
    EmbedFooter footer;
    if (read(fd, &footer, sizeof(footer)) != sizeof(footer)) {
        close(fd);
        return -1;
    }

    if (footer.magic != FASTBOOT_MAGIC) {
        close(fd);
        return -1;  // no embedded snapshot
    }

    // Seek to snapshot start and restore
    lseek(fd, footer.snapshot_offset, SEEK_SET);
    // TODO: read header + regions, mmap, relocate

    *out_ip = 0;
    *out_sp = 0;
    close(fd);
    return 0;
}
```

**Step 4: Verify it compiles**

Run: `nix develop -c cabal build ghc-fastboot`
Expected: compiles with warnings about TODO stubs

**Step 5: Commit**

```bash
git add cbits/fastboot.h cbits/capture.c cbits/restore.c
git commit -m "Add snapshot file format and capture/restore skeletons"
```

---

### Task 5: Closure Graph Walker (C)

This is the core engineering piece — walk a GHC heap closure graph from a root pointer, following the same pointer layout the GC uses.

**Files:**
- Create: `cbits/closure_walk.h`
- Create: `cbits/closure_walk.c`

**Step 1: Write cbits/closure_walk.h**

```c
#ifndef CLOSURE_WALK_H
#define CLOSURE_WALK_H

#include <stdint.h>
#include <stddef.h>

// Callback invoked for each closure visited.
// Return 0 to continue, non-zero to abort.
typedef int (*ClosureVisitor)(void *closure, uint32_t closure_type,
                              size_t closure_size, void *user_data);

// Walk the closure graph reachable from `root`.
// Calls `visitor` for each closure encountered.
// Returns 0 on success, -1 if a non-freezable closure type is found.
int walk_closure_graph(void *root, ClosureVisitor visitor, void *user_data);

// Get the size of a closure in bytes, given its info table pointer.
size_t closure_size_from_info(void *info_ptr);

// Check if a closure type is freezable (not mutable, no foreign pointers).
int is_freezable(uint32_t closure_type);

#endif /* CLOSURE_WALK_H */
```

**Step 2: Write cbits/closure_walk.c**

This requires GHC RTS headers. The key structures:
- Each closure starts with a pointer to its info table
- With TABLES_NEXT_TO_CODE (default), the info table is *before* the code entry point
- `info->type` gives the closure type
- For CONSTR/FUN/THUNK: `info->layout.payload.ptrs` gives count of pointer fields; they come first in the payload

```c
#include "closure_walk.h"

// We need GHC RTS headers for closure layout.
// These are available when building with GHC via cabal c-sources.
#include "Rts.h"
#include "rts/storage/InfoTables.h"
#include "rts/storage/ClosureTypes.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Simple visited-set using a hash table
#define VISITED_BUCKETS 65536
typedef struct VisitedSet {
    void **buckets;
    size_t *counts;
    size_t *caps;
} VisitedSet;

static VisitedSet *visited_new(void) {
    VisitedSet *vs = calloc(1, sizeof(VisitedSet));
    vs->buckets = calloc(VISITED_BUCKETS, sizeof(void *));
    vs->counts = calloc(VISITED_BUCKETS, sizeof(size_t));
    vs->caps = calloc(VISITED_BUCKETS, sizeof(size_t));
    return vs;
}

static void visited_free(VisitedSet *vs) {
    free(vs->buckets);
    free(vs->counts);
    free(vs->caps);
    free(vs);
}

static int visited_contains(VisitedSet *vs, void *ptr) {
    size_t bucket = ((uintptr_t)ptr >> 3) % VISITED_BUCKETS;
    // Linear scan in bucket — fine for prototype
    (void)vs; (void)bucket;
    // TODO: implement proper hash set
    return 0;
}

static void visited_insert(VisitedSet *vs, void *ptr) {
    (void)vs; (void)ptr;
    // TODO: implement proper hash set
}

int is_freezable(uint32_t type) {
    switch (type) {
        // Freezable types
        case CONSTR:
        case CONSTR_1_0: case CONSTR_0_1:
        case CONSTR_2_0: case CONSTR_1_1: case CONSTR_0_2:
        case CONSTR_NOCAF:
        case FUN: case FUN_1_0: case FUN_0_1:
        case FUN_2_0: case FUN_1_1: case FUN_0_2:
        case FUN_STATIC:
        case THUNK: case THUNK_1_0: case THUNK_0_1:
        case THUNK_2_0: case THUNK_1_1: case THUNK_0_2:
        case THUNK_STATIC: case THUNK_SELECTOR:
        case PAP:
        case AP:
        case AP_STACK:
        case IND: case IND_STATIC:
        case BLACKHOLE:
        case ARR_WORDS:
        case MUT_ARR_PTRS_FROZEN_CLEAN:
        case MUT_ARR_PTRS_FROZEN_DIRTY:
        case SMALL_MUT_ARR_PTRS_FROZEN_CLEAN:
        case SMALL_MUT_ARR_PTRS_FROZEN_DIRTY:
            return 1;

        // Not freezable — mutable or external
        case MUT_VAR_CLEAN: case MUT_VAR_DIRTY:
        case MVAR_CLEAN: case MVAR_DIRTY:
        case TVAR:
        case MUT_ARR_PTRS_CLEAN: case MUT_ARR_PTRS_DIRTY:
        case SMALL_MUT_ARR_PTRS_CLEAN: case SMALL_MUT_ARR_PTRS_DIRTY:
        case WEAK:
        case PRIM:
        case MUT_PRIM:
        case TSO:
        case STACK:
            return 0;

        default:
            return 0;
    }
}

// Forward declaration
static int walk_rec(StgClosure *p, ClosureVisitor visitor,
                    void *user_data, VisitedSet *visited);

static int walk_payload_ptrs(StgClosure *p, uint32_t n_ptrs,
                             ClosureVisitor visitor, void *user_data,
                             VisitedSet *visited) {
    StgClosure **payload = (StgClosure **)p->payload;
    for (uint32_t i = 0; i < n_ptrs; i++) {
        int ret = walk_rec(payload[i], visitor, user_data, visited);
        if (ret != 0) return ret;
    }
    return 0;
}

static int walk_rec(StgClosure *p, ClosureVisitor visitor,
                    void *user_data, VisitedSet *visited) {
    if (p == NULL) return 0;

    // Follow indirections
    const StgInfoTable *info = get_itbl(p);
    while (info->type == IND || info->type == IND_STATIC) {
        p = ((StgInd *)p)->indirectee;
        if (p == NULL) return 0;
        info = get_itbl(p);
    }

    if (visited_contains(visited, p)) return 0;
    visited_insert(visited, p);

    uint32_t type = info->type;

    if (!is_freezable(type)) {
        fprintf(stderr, "walk_closure_graph: non-freezable type %u at %p\n",
                type, (void *)p);
        return -1;
    }

    // Compute closure size and visit
    size_t size = closure_size_from_info((void *)info);
    int ret = visitor(p, type, size, user_data);
    if (ret != 0) return ret;

    // Follow pointer fields
    switch (type) {
        case CONSTR:
        case CONSTR_1_0: case CONSTR_2_0:
        case CONSTR_1_1:
        case FUN: case FUN_1_0: case FUN_2_0: case FUN_1_1:
        case THUNK: case THUNK_1_0: case THUNK_2_0: case THUNK_1_1: {
            uint32_t ptrs = info->layout.payload.ptrs;
            return walk_payload_ptrs(p, ptrs, visitor, user_data, visited);
        }

        case THUNK_SELECTOR: {
            StgSelector *s = (StgSelector *)p;
            return walk_rec(s->selectee, visitor, user_data, visited);
        }

        case AP: {
            StgAP *ap = (StgAP *)p;
            ret = walk_rec(ap->fun, visitor, user_data, visited);
            if (ret != 0) return ret;
            // AP payload uses a bitmap from the function's info table
            // For prototype, treat all payload words as potential pointers
            // TODO: use proper bitmap from fun's arg info
            return 0;
        }

        case PAP: {
            StgPAP *pap = (StgPAP *)p;
            ret = walk_rec(pap->fun, visitor, user_data, visited);
            if (ret != 0) return ret;
            // TODO: proper bitmap walking for PAP payload
            return 0;
        }

        case BLACKHOLE: {
            StgInd *bh = (StgInd *)p;
            return walk_rec(bh->indirectee, visitor, user_data, visited);
        }

        case ARR_WORDS:
            // No pointers to follow
            return 0;

        case MUT_ARR_PTRS_FROZEN_CLEAN:
        case MUT_ARR_PTRS_FROZEN_DIRTY: {
            StgMutArrPtrs *arr = (StgMutArrPtrs *)p;
            for (uint32_t i = 0; i < arr->ptrs; i++) {
                ret = walk_rec(arr->payload[i], visitor, user_data, visited);
                if (ret != 0) return ret;
            }
            return 0;
        }

        case CONSTR_0_1: case CONSTR_0_2:
        case FUN_0_1: case FUN_0_2:
        case THUNK_0_1: case THUNK_0_2:
        case FUN_STATIC: case THUNK_STATIC:
        case CONSTR_NOCAF:
            // No pointer fields (all non-pointers or static with no payload)
            return 0;

        default:
            fprintf(stderr, "walk_closure_graph: unhandled type %u\n", type);
            return -1;
    }
}

int walk_closure_graph(void *root, ClosureVisitor visitor, void *user_data) {
    VisitedSet *visited = visited_new();
    int ret = walk_rec((StgClosure *)root, visitor, user_data, visited);
    visited_free(visited);
    return ret;
}

size_t closure_size_from_info(void *info_ptr) {
    const StgInfoTable *info = (const StgInfoTable *)info_ptr;
    // This is a simplified version — full implementation needs
    // to handle all closure types properly.
    switch (info->type) {
        case CONSTR: case FUN: case THUNK:
        case CONSTR_1_0: case CONSTR_0_1: case CONSTR_2_0:
        case CONSTR_1_1: case CONSTR_0_2: case CONSTR_NOCAF:
        case FUN_1_0: case FUN_0_1: case FUN_2_0:
        case FUN_1_1: case FUN_0_2:
        case THUNK_1_0: case THUNK_0_1: case THUNK_2_0:
        case THUNK_1_1: case THUNK_0_2: {
            uint32_t ptrs = info->layout.payload.ptrs;
            uint32_t nptrs = info->layout.payload.nptrs;
            return sizeof(StgHeader) + (ptrs + nptrs) * sizeof(StgWord);
        }
        case ARR_WORDS: {
            // Size is in the closure itself, not the info table
            return 0; // handled specially
        }
        default:
            return 0; // handled specially per type
    }
}
```

**Step 3: Update ghc-fastboot.cabal to add closure_walk.c**

Add `cbits/closure_walk.c` to `c-sources` and add `ghc-heap` to build-depends for the library.

**Step 4: Verify it compiles**

Run: `nix develop -c cabal build ghc-fastboot`
Expected: compiles (the C code depends on GHC RTS headers which cabal provides)

**Step 5: Commit**

```bash
git add cbits/closure_walk.h cbits/closure_walk.c
git commit -m "Add closure graph walker using GHC info table pointer bitmaps"
```

---

### Task 6: Cmm Primop via inline-cmm

**Files:**
- Modify: `lib/FastBoot.hs` (implement stg_freeze# via inline-cmm)

**Step 1: Write the Cmm primop using inline-cmm**

```haskell
{-# LANGUAGE GHCForeignImportPrim #-}
{-# LANGUAGE MagicHash #-}
{-# LANGUAGE QuasiQuotes #-}
{-# LANGUAGE TemplateHaskell #-}
{-# LANGUAGE UnliftedFFITypes #-}
{-# LANGUAGE UnboxedTuples #-}

module FastBoot
  ( frozen
  , snapshotHere
  ) where

import GHC.Exts (Any, unsafeCoerce#, reallyUnsafePtrEquality#)
import GHC.IO (IO(..))
import GHC.Prim (Addr#, Int#, State# , RealWorld)
import Language.Haskell.Inline.Cmm
import System.IO.Unsafe (unsafePerformIO)
import Foreign.C.String (withCString, CString)
import Foreign.Ptr (Ptr)

include "\"Cmm.h\""

-- Use verbatim for the Cmm body since we need State# and complex types.
-- The Cmm function:
-- 1. Saves STG state via SAVE_THREAD_STATE
-- 2. Calls our C function fastboot_freeze_closure which handles:
--    - stopping capabilities
--    - walking the closure graph
--    - serializing to file
--    - resuming capabilities
-- 3. Restores STG state
-- 4. Returns

verbatim
  "stg_freeze (P_ root, P_ path) {\
  \  W_ ret;\
  \  SAVE_THREAD_STATE();\
  \  (ret) = ccall fastboot_freeze_closure(MyCapability() \"ptr\", root \"ptr\", path \"ptr\");\
  \  LOAD_THREAD_STATE();\
  \  return (ret);\
  \}"

-- Manual foreign import prim since inline-cmm's parser can't handle
-- State# and unboxed tuples yet.
foreign import prim "stg_freeze"
  stg_freeze# :: Any    -- root closure to snapshot
               -> Addr# -- path (C string)
               -> Int#  -- 0 = success

-- | Freeze the result of an IO action.
-- First call: evaluates action, snapshots result's closure graph to file.
-- Subsequent calls: restores from file.
frozen :: FilePath -> IO a -> a
frozen path action = unsafePerformIO $ do
  -- TODO: check if snapshot file exists, restore if so
  result <- action
  withCString path $ \cpath -> do
    let _ret = stg_freeze# (unsafeCoerce# result) (unsafeCoerce# cpath)
    -- TODO: check ret for errors
    pure result

-- | Process-level snapshot point.
snapshotHere :: IO ()
snapshotHere = error "FastBoot.snapshotHere: not yet implemented (milestone 3)"
```

**Step 2: Write cbits/freeze.c — the C function called from Cmm**

Create `cbits/freeze.c`:

```c
#include "Rts.h"
#include "fastboot.h"
#include "closure_walk.h"

#include <stdio.h>

// Called from Cmm stg_freeze primop.
// Capability is passed so we can stop/resume other capabilities.
StgWord fastboot_freeze_closure(Capability *cap, StgClosure *root, const char *path) {
    (void)cap;  // TODO: use for stopAllCapabilities

    fprintf(stderr, "fastboot_freeze_closure: root=%p path=%s\n",
            (void *)root, path);

    // For now, just walk and count
    // TODO: serialize to file
    int ret = walk_closure_graph(root, NULL, NULL);
    if (ret != 0) {
        fprintf(stderr, "fastboot_freeze_closure: walk failed\n");
        return 1;
    }

    return 0;
}
```

**Step 3: Update cabal to include freeze.c**

Add `cbits/freeze.c` to `c-sources`.

**Step 4: Verify it compiles**

Run: `nix develop -c cabal build ghc-fastboot`
Expected: compiles. The inline-cmm quasiquoter generates the Cmm, GHC compiles it, links with our C code.

**Step 5: Write a minimal test**

Create `test/Main.hs`:

```haskell
module Main where

import FastBoot (frozen)

expensiveComputation :: IO [Int]
expensiveComputation = do
  putStrLn "computing..."
  pure [1..100]

main :: IO ()
main = do
  let result = frozen "/tmp/test.snap" expensiveComputation
  putStrLn $ "result length: " <> show (length result)
```

**Step 6: Run the test**

Run: `nix develop -c cabal run test-fastboot`
Expected: prints "computing..." then "result length: 100", plus debug output from freeze.c

**Step 7: Commit**

```bash
git add lib/FastBoot.hs cbits/freeze.c test/
git commit -m "Add stg_freeze# Cmm primop via inline-cmm with closure walker"
```

---

### Task 7: Closure Serialization

**Files:**
- Modify: `cbits/capture.c` (implement actual serialization)
- Modify: `cbits/closure_walk.c` (collect closures into a buffer)

**Step 1: Add serialization visitor to closure_walk.c**

```c
// Serialization state: collects closures into a contiguous buffer
typedef struct {
    uint8_t *buffer;       // output buffer
    size_t buffer_size;    // allocated size
    size_t buffer_used;    // bytes written
    RelocationEntry *relocs;  // relocation entries
    size_t n_relocs;
    size_t max_relocs;
    uint64_t text_start;   // .text section start (for detecting code pointers)
    uint64_t text_end;     // .text section end
} SerializeState;

static int serialize_visitor(void *closure, uint32_t type,
                             size_t size, void *user_data) {
    SerializeState *state = (SerializeState *)user_data;

    // Ensure buffer space
    if (state->buffer_used + size > state->buffer_size) {
        state->buffer_size = (state->buffer_used + size) * 2;
        state->buffer = realloc(state->buffer, state->buffer_size);
    }

    // Copy closure bytes
    memcpy(state->buffer + state->buffer_used, closure, size);

    // Record relocation for the info table pointer (first word)
    StgClosure *p = (StgClosure *)closure;
    uint64_t info_addr = (uint64_t)get_itbl(p);
    if (info_addr >= state->text_start && info_addr < state->text_end) {
        if (state->n_relocs < state->max_relocs) {
            state->relocs[state->n_relocs].offset = state->buffer_used;
            state->relocs[state->n_relocs].type = RELOC_CODE_PTR;
            state->n_relocs++;
        }
    }

    state->buffer_used += size;
    return 0;
}
```

**Step 2: Implement fastboot_capture to write snapshot file**

In `cbits/capture.c`, implement `fastboot_capture` to:
1. Call `walk_closure_graph` with `serialize_visitor`
2. Optionally compress the buffer with zstd
3. Write header, regions (just the one serialized buffer), relocation table, and data

**Step 3: Test — serialize a simple data structure and verify file contents**

Run: `nix develop -c cabal run test-fastboot`
Then: `hexdump -C /tmp/test.snap | head -20`
Expected: see FASTBOOT_MAGIC header bytes

**Step 4: Commit**

```bash
git add cbits/capture.c cbits/closure_walk.c
git commit -m "Implement closure graph serialization to snapshot file"
```

---

### Task 8: Closure Deserialization and Restore

**Files:**
- Modify: `cbits/restore.c` (implement mmap-based restore)
- Modify: `lib/FastBoot.hs` (restore path in `frozen`)

**Step 1: Implement fastboot_restore in restore.c**

Read snapshot file, mmap the page data at the reserved VA range (`0x420000000000`),
return a pointer to the root closure.

```c
#include "fastboot.h"
#include <sys/mman.h>

#define SNAPSHOT_VA_BASE 0x420000000000ULL

int fastboot_restore(const char *path,
                     uint64_t *out_ip, uint64_t *out_sp) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;

    SnapshotHeader header;
    read(fd, &header, sizeof(header));
    if (header.magic != FASTBOOT_MAGIC) { close(fd); return -1; }

    // Read region table
    SnapshotRegion *regions = malloc(header.n_regions * sizeof(SnapshotRegion));
    read(fd, regions, header.n_regions * sizeof(SnapshotRegion));

    // Read relocation table
    RelocationEntry *relocs = malloc(header.n_relocations * sizeof(RelocationEntry));
    read(fd, relocs, header.n_relocations * sizeof(RelocationEntry));

    // mmap page data at reserved address
    void *base = mmap((void *)SNAPSHOT_VA_BASE, header.uncompressed_size,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                      -1, 0);
    if (base == MAP_FAILED) { close(fd); return -1; }

    // Read and decompress page data into mapped region
    // TODO: zstd decompress
    lseek(fd, header.data_offset, SEEK_SET);
    read(fd, base, header.uncompressed_size);

    // Apply relocations
    // TODO: compute code_delta and patch

    *out_ip = header.entry_point;
    *out_sp = header.stack_pointer;

    free(regions);
    free(relocs);
    close(fd);
    return 0;
}
```

**Step 2: Add Cmm restore primop**

```
stg_restore (P_ path) {
    W_ ret;
    P_ root;
    SAVE_THREAD_STATE();
    (ret, root) = ccall fastboot_restore_closure(MyCapability() "ptr", path "ptr");
    LOAD_THREAD_STATE();
    return (ret, root);
}
```

**Step 3: Update frozen to check for existing snapshot and restore**

```haskell
frozen path action = unsafePerformIO $ do
  exists <- doesFileExist path
  if exists
    then restoreFromSnapshot path  -- fast path
    else do
      result <- action
      freezeToSnapshot path result  -- slow path (first run)
      pure result
```

**Step 4: Test round-trip**

Run test twice:
- First run: "computing..." + creates snapshot
- Second run: no "computing...", restores from snapshot

**Step 5: Commit**

```bash
git add cbits/restore.c lib/FastBoot.hs
git commit -m "Implement snapshot restore via mmap with round-trip test"
```

---

### Task 9: Pointer Relocation

**Files:**
- Modify: `cbits/relocate.c` (implement code_delta fixup)

**Step 1: Find .text base at runtime**

```c
#include <link.h>

static uint64_t get_text_base(void) {
    // Use dl_iterate_phdr to find the main executable's load address
    // The .text section is at a known offset from the ELF load base
    uint64_t base = 0;
    dl_iterate_phdr(callback_find_text, &base);
    return base;
}
```

**Step 2: Apply single code_delta to all relocation entries**

```c
void apply_relocations(void *snapshot_base,
                       RelocationEntry *relocs, uint32_t n_relocs,
                       uint64_t snapshot_text_base) {
    uint64_t runtime_text_base = get_text_base();
    int64_t code_delta = (int64_t)(runtime_text_base - snapshot_text_base);

    if (code_delta == 0) return;  // lucky — no relocation needed

    for (uint32_t i = 0; i < n_relocs; i++) {
        if (relocs[i].type == RELOC_CODE_PTR) {
            uint64_t *ptr = (uint64_t *)((uint8_t *)snapshot_base + relocs[i].offset);
            *ptr += code_delta;
        }
    }
}
```

**Step 3: Test with ASLR enabled**

Run: `nix develop -c cabal run test-fastboot` (without `setarch -R`)
Expected: round-trip works even with ASLR

**Step 4: Commit**

```bash
git add cbits/relocate.c
git commit -m "Implement ASLR pointer relocation via code_delta fixup"
```

---

### Task 10: Embed Snapshot in Binary

**Files:**
- Modify: `cbits/embed.c`
- Create: `tools/fastboot-embed.c` (standalone embedding tool)

**Step 1: Implement fastboot_embed**

```c
int fastboot_embed(const char *exe_path, const char *snapshot_path) {
    // 1. Read snapshot file
    // 2. Open executable, seek to end
    // 3. Append snapshot data
    // 4. Append EmbedFooter with offset and magic
    // Result: single self-contained binary
}
```

**Step 2: Write tools/fastboot-embed.c**

Standalone tool: `fastboot-embed <executable> <snapshot> <output>`

**Step 3: Test — embed and run**

```bash
# Build, snapshot, embed
nix develop -c cabal build bench-minimal
./tools/fastboot-embed $(cabal list-bin bench-minimal) /tmp/test.snap /tmp/fast-minimal
chmod +x /tmp/fast-minimal
/tmp/fast-minimal  # should restore from embedded snapshot
```

**Step 4: Commit**

```bash
git add cbits/embed.c tools/fastboot-embed.c
git commit -m "Add snapshot embedding in binary (append-to-binary)"
```

---

### Task 11: Benchmark Comparison

**Files:**
- Modify: `tools/measure.sh` (add fastboot comparison)

**Step 1: Update measure.sh to compare baseline vs fastboot**

Add sections for:
- Baseline Haskell (no snapshot)
- Fastboot Haskell (frozen, external snapshot file)
- Fastboot Haskell (embedded snapshot)
- Native comparison (C hello world, /usr/bin/true)

**Step 2: Run and save results**

Run: `nix develop -c bash tools/measure.sh | tee artifacts/logs/fastboot-comparison.txt`

**Step 3: Commit**

```bash
git add tools/measure.sh artifacts/logs/fastboot-comparison.txt
git commit -m "Add fastboot benchmark comparison results"
```

---

### Task 12: Process-Level Snapshot (Milestone 3)

**Files:**
- Modify: `lib/FastBoot.hs` (implement snapshotHere)
- Modify: `cbits/capture.c` (full process snapshot with SOFT_DIRTY)
- Modify: `cbits/restore.c` (full process restore, skip hs_init)

**Step 1: Implement SOFT_DIRTY page tracking in capture.c**

```c
static void clear_soft_dirty(void) {
    int fd = open("/proc/self/clear_refs", O_WRONLY);
    write(fd, "4", 1);
    close(fd);
}

static int is_page_dirty(uint64_t addr) {
    int fd = open("/proc/self/pagemap", O_RDONLY);
    off_t offset = (addr / 4096) * 8;
    lseek(fd, offset, SEEK_SET);
    uint64_t entry;
    read(fd, &entry, 8);
    close(fd);
    return (entry >> 55) & 1;  // bit 55 = soft-dirty
}
```

**Step 2: Implement snapshotHere using setjmp to capture registers**

```c
#include <setjmp.h>

// Called from Haskell via FFI
int fastboot_snapshot_here(const char *path) {
    jmp_buf env;
    if (setjmp(env) == 0) {
        // First call: capture
        // env now holds registers (IP, SP, etc.)
        return fastboot_capture_process(path, &env);
    } else {
        // Restored from snapshot — continue execution
        return 0;
    }
}
```

**Step 3: Implement custom entry point that checks for embedded snapshot**

This is the tricky part — we need to intercept before `hs_init()`. Use a GCC constructor:

```c
__attribute__((constructor(101)))
void fastboot_early_init(void) {
    uint64_t ip, sp;
    if (fastboot_restore_embedded(&ip, &sp) == 0) {
        // Jump to saved state, skip hs_init entirely
        // TODO: this requires restoring the full register set
    }
}
```

**Step 4: Test with bench-minimal**

**Step 5: Commit**

```bash
git add lib/FastBoot.hs cbits/capture.c cbits/restore.c
git commit -m "Implement process-level snapshot with SOFT_DIRTY tracking"
```

---

## Summary of Dependencies

```
Task 1 (Nix flake)
  └─> Task 2 (Cabal skeleton)
       ├─> Task 3 (Baseline measurement)
       └─> Task 4 (Snapshot file format)
            ├─> Task 5 (Closure walker)
            │    └─> Task 6 (Cmm primop)
            │         └─> Task 7 (Serialization)
            │              └─> Task 8 (Deserialization)
            │                   └─> Task 9 (Relocation)
            │                        └─> Task 10 (Embed)
            │                             └─> Task 11 (Benchmark)
            └─> Task 12 (Process-level snapshot)
```

Tasks 3 and 4 can run in parallel after Task 2.
Tasks 5-11 are sequential (each builds on the previous).
Task 12 depends on Tasks 9 and the process-level capture mechanism.
