# Process Snapshot: glibc PTR_MANGLE and Constructor Linking Gotchas

## glibc PTR_MANGLE breaks cross-process setjmp/longjmp

glibc's `setjmp`/`longjmp` on x86_64 XOR saved pointers (RSP, RIP) with a
per-process random cookie stored in TLS at `%fs:0x30`. This "pointer mangling"
is a security feature against buffer overflow attacks.

**Problem**: If you `setjmp` in process A and `longjmp` in process B (or the
same binary restarted), the mangling cookies differ. The demangled pointers are
garbage → segfault.

**Fix**: Custom `setjmp`/`longjmp` in assembly that saves/restores registers
directly without mangling. See `cbits/setjmp_raw.S`.

Buffer layout (x86_64, 8 × uint64_t):
```
[0] RIP (return address)
[1] RSP (after return)
[2] RBP
[3] RBX
[4] R12, [5] R13, [6] R14, [7] R15
```

## Static library constructors get dead-stripped

`__attribute__((constructor))` in a `.c` file compiled into a static library
(`.a`) will NOT be linked into the final executable unless some other symbol
from that object file is referenced.

The linker only pulls in `.o` files from `.a` archives to resolve undefined
symbols. If nothing references any symbol in the constructor's `.o`, the entire
file — including the constructor — is silently dropped.

**Fix**: In a file that IS linked (because it has referenced symbols), add:
```c
extern void my_constructor(void);
void *_force_link __attribute__((used)) = (void *)&my_constructor;
```

This creates a reference to the constructor's symbol, forcing the linker to
include its object file. `__attribute__((used))` prevents the compiler from
optimizing away the unused pointer.

## hs_exit() hangs after process restore

After restoring a GHC process from a snapshot, `hs_exit()` blocks indefinitely.
The RTS's IO manager uses kernel resources (eventfd, timerfd, epoll fd) that
were created during the first run. These file descriptors don't exist in the
restored process's kernel state.

**Fix**: Call `_exit(0)` instead of returning from `main()`. This bypasses
`hs_exit()` cleanup entirely. Exported as `FastBoot.exitImmediately`.

## mmap offset must be page-aligned

When mmap'ing a section of a file, the `offset` parameter must be a multiple of
the page size (typically 4096). If the embedded snapshot starts at an arbitrary
offset within the binary, you can't mmap just the snapshot section.

**Fix**: mmap the entire file from offset 0, then index into the mapping:
```c
uint8_t *file_map = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
SnapshotHeader *header = (SnapshotHeader *)(file_map + snapshot_offset);
```
