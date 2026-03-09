# inline-cmm: TH Staging and Shared Library Symbol Resolution

## The Problem

`inline-cmm` uses Template Haskell (`verbatim` quasi-quoter) to generate Cmm
stubs. TH requires loading the library as a shared object (`.so`) at compile
time (GHCi linker). This causes two issues:

### 1. Undefined RTS-internal symbols in .so

The library's C sources may reference RTS-internal symbols like
`compactAllocateBlock` or `compactFixupPointers`. These symbols are:
- Available at final link time (from the RTS static archive `libHSrts.a`)
- NOT available in the shared library `.so` (dynamic linker can't resolve them)

When an executable depends on `inline-cmm` AND our library, GHC tries to
load the `.so` for TH processing → fails with:
```
libHSghc-fastboot-0.1.0.0-inplace-ghc9.6.6.so: undefined symbol: compactAllocateBlock
```

Executables that don't use `inline-cmm` (no TH) link statically and resolve
these symbols at final link time → no error.

### 2. TH declaration group staging

Each `verbatim` splice creates a TH declaration group boundary. Declarations
in different groups can't see each other's imports/bindings:

```haskell
import Foo (bar)       -- group 0

verbatim "..."         -- TH splice: creates group boundary

foo = bar              -- group 1: ERROR - 'bar' not in scope
                       -- (bar was imported in group 0, but
                       --  the splice splits the module)

foreign import ccall "baz" c_baz :: IO ()  -- group 1

verbatim "..."         -- another splice: creates group boundary

qux = c_baz           -- group 2: ERROR - 'c_baz' not in scope
```

**Fix**: All `foreign import ccall` declarations and their users must be in
the same declaration group. Place ccall imports BEFORE the first TH splice:

```haskell
import Foo (bar)

-- ccall imports BEFORE any TH splice
foreign import ccall "baz" c_baz :: IO ()

verbatim "..."   -- splice 1

foreign import prim "stg_foo" stg_foo# :: ...

verbatim "..."   -- splice 2

foreign import prim "stg_bar" stg_bar# :: ...

-- Code using c_baz works here because c_baz is in the last
-- declaration group (declarations after the last splice)
foo = c_baz
bar_fn = stg_bar#
```

Actually, `foreign import prim` following a `verbatim` that defines the prim
must be in the SAME group as the verbatim (immediately after, before the next
splice). The ccall imports should go before ALL splices.

## Workaround

For test executables that need Cmm primops but don't want the TH/shared-lib
issue:

1. Define the Cmm primop in the library's main module (e.g., `FastBoot.hs`)
2. Export a Haskell wrapper function
3. The test just calls the wrapper — no `inline-cmm` dependency needed

## Impact on ghc-fastboot

- `lib/FastBoot.hs` uses `inline-cmm` for Cmm primops (stg_freeze, stg_thaw,
  stg_alloc_heap_region)
- Executables that import `FastBoot` WITHOUT also importing `inline-cmm` work
  fine (no TH, static link resolves all symbols)
- Executables that import `inline-cmm` themselves trigger shared-lib loading
  of `libHSghc-fastboot` → fails on RTS-internal symbols
