# Process Restore: TLS Stack Canary — Fundamental Limitation

## The Problem

GCC's stack protector stores a random canary value at `%fs:0x28` (TLS) at process
start. Every function with stack protection checks this canary on return:

```
function_entry:  mov %fs:0x28, %rax; mov %rax, -0x8(%rbp)
function_exit:   mov -0x8(%rbp), %rax; xor %fs:0x28, %rax; jne __stack_chk_fail
```

After process-level snapshot restore via `longjmp`:
- Stack frames contain the **old** canary (from the captured process)
- TLS contains a **new** canary (generated at current process startup)
- When any restored function returns → canary mismatch → "stack smashing detected"

## Why This Is Architectural, Not a Bug

1. **TLS is per-process**: The canary is initialized by glibc's `__libc_start_main`
   before any user code runs. There's no API to set it.

2. **Restoring TLS is unsafe**: TLS contains pointers to the dynamic linker, errno
   location, locale data, etc. Overwriting it corrupts the runtime.

3. **`-fno-stack-protector` is insufficient**: Even if we compile our code without
   it, GHC's RTS and glibc functions still have stack protection.

4. **The chicken-and-egg**: To restore TLS, you'd need to restore it before the
   kernel sets it up. But you can't run any code before TLS initialization.

## Why Process-Level Snapshot Doesn't Work for GHC

The constructor-based approach (`__attribute__((constructor(101)))`) faces two
fundamental conflicts:

### Path A: Restore before hs_init()
- Constructor runs before `hs_init()`
- longjmp restores to the snapshot point (after `hs_init()`)
- But `hs_init()` then runs and calls `mmap(MAP_FIXED)` for the heap
- This **overwrites** the restored heap data → corruption

### Path B: Restore after hs_init()
- Need to longjmp back to after `hs_init()` completed
- Restored stack frames have wrong TLS canary → crash
- Can't avoid because `hs_init()` and RTS functions use stack protection

### The _exit(0) Workaround
Using `_exit(0)` after doing useful work avoids the canary check (no function
returns normally). This works but:
- Can't flush buffered I/O properly
- Can't run cleanup/finalizers
- Makes the API non-transparent (caller must know to use `_exit`)

## The Right Approaches

### 1. Compact Regions (freeze/thaw) — Already Implemented
Serialize/deserialize specific heap data within the normal GHC runtime flow.
No TLS issues because `hs_init()` runs normally. Only saves data you specify,
not entire process state. See `cbits/freeze.c` and `cbits/thaw.c`.

### 2. Patch hs_init() — Hypothetical
Modify GHC's RTS to support a "warm start" mode where pre-loaded heap data
is detected and reused instead of initializing from scratch. Would require
upstream GHC changes.

### 3. +RTS -V0 — The Pragmatic Fix
The "12ms Haskell startup" was actually 1.5ms startup + 10.5ms shutdown
(`hs_exit()` waiting on a 10ms timerfd). `+RTS -V0` disables the RTS timer,
eliminating the shutdown wait. Safe for CLI tools.

## Key Measurements

| Configuration           | Time   | Notes                    |
|------------------------|--------|--------------------------|
| Normal Haskell         | 12.0ms | 1.5ms init + 10.5ms exit |
| +RTS -V0               | 1.8ms  | No timer wait            |
| _exit(0)               | 1.5ms  | Bypass hs_exit entirely  |
| fastboot + _exit(0)    | 1.3ms  | Skip 0.2ms of hs_init   |
| Static C baseline      | 0.3ms  | Reference point          |

## Related Issues
- PTR_MANGLE: Same family — glibc XORs setjmp pointers with TLS cookie.
  Fixed with custom setjmp_raw.S. See `process-snapshot-glibc-ptr-mangle-and-constructor-linking.md`.
- hs_exit() hang: RTS kernel FDs (eventfd, timerfd) are invalid after restore.
