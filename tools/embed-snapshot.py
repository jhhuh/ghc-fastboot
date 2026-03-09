#!/usr/bin/env python3
"""Embed a snapshot file into a binary by appending as 'fastboot' ELF section.

Usage: embed-snapshot.py <binary> <snapshot>

Appends the snapshot data after the binary's existing content,
adds/updates a 'fastboot' section header pointing to it.
The section is NOT in a LOAD segment — thaw code finds it by
parsing section headers at runtime and mmaps from /proc/self/exe.
"""
import struct, sys

PAGE = 4096

def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <binary> <snapshot>", file=sys.stderr)
        sys.exit(1)

    bin_path, snap_path = sys.argv[1], sys.argv[2]

    with open(snap_path, 'rb') as f:
        snap_data = f.read()

    with open(bin_path, 'rb') as f:
        elf = bytearray(f.read())

    assert elf[:4] == b'\x7fELF' and elf[4] == 2, "Not a 64-bit ELF"

    e_shoff = struct.unpack_from('<Q', elf, 40)[0]
    e_shentsize = struct.unpack_from('<H', elf, 58)[0]
    e_shnum = struct.unpack_from('<H', elf, 60)[0]
    e_shstrndx = struct.unpack_from('<H', elf, 62)[0]

    # Save and remove section header table (we'll rewrite it at the end)
    sh_table = bytearray(elf[e_shoff:e_shoff + e_shnum * e_shentsize])

    # Find .shstrtab offset
    shstr_sh_off = e_shstrndx * e_shentsize
    shstr_file_off = struct.unpack_from('<Q', sh_table, shstr_sh_off + 24)[0]

    # Find existing fastboot section index
    fb_idx = None
    for i in range(e_shnum):
        off = i * e_shentsize
        name_off = struct.unpack_from('<I', sh_table, off)[0]
        end = elf.index(0, shstr_file_off + name_off)
        name = elf[shstr_file_off + name_off:end].decode()
        if name == 'fastboot':
            fb_idx = i
            break

    if fb_idx is None:
        print("ERROR: 'fastboot' section not found in binary", file=sys.stderr)
        print("Build with embed_section.S linked in", file=sys.stderr)
        sys.exit(1)

    # Truncate file to before section header table
    # (section headers are always last in the file)
    file_data_end = e_shoff

    # Page-align the snapshot offset
    snap_file_off = (file_data_end + PAGE - 1) & ~(PAGE - 1)
    snap_aligned = (len(snap_data) + PAGE - 1) & ~(PAGE - 1)

    # Update fastboot section header: point to appended data, no ALLOC flag
    fb_off = fb_idx * e_shentsize
    struct.pack_into('<I', sh_table, fb_off + 4, 1)        # sh_type = SHT_PROGBITS
    struct.pack_into('<Q', sh_table, fb_off + 8, 0)         # sh_flags = 0 (not ALLOC)
    struct.pack_into('<Q', sh_table, fb_off + 16, 0)        # sh_addr = 0
    struct.pack_into('<Q', sh_table, fb_off + 24, snap_file_off)  # sh_offset
    struct.pack_into('<Q', sh_table, fb_off + 32, len(snap_data)) # sh_size
    struct.pack_into('<Q', sh_table, fb_off + 48, PAGE)     # sh_addralign

    # Build new file: original data + padding + snapshot + section headers
    new_shoff = snap_file_off + snap_aligned
    struct.pack_into('<Q', elf, 40, new_shoff)  # e_shoff

    # Truncate elf to data portion
    elf = elf[:file_data_end]

    # Pad to page boundary
    if snap_file_off > len(elf):
        elf.extend(b'\x00' * (snap_file_off - len(elf)))

    # Append snapshot data + padding
    elf.extend(snap_data)
    if snap_aligned > len(snap_data):
        elf.extend(b'\x00' * (snap_aligned - len(snap_data)))

    # Append section header table
    elf.extend(sh_table)

    with open(bin_path, 'wb') as f:
        f.write(elf)

    print(f"fastboot: file_offset=0x{snap_file_off:x} size={len(snap_data)}", file=sys.stderr)
    print(f"Embedded {len(snap_data)} bytes into {bin_path} "
          f"({file_data_end} -> {len(elf)} bytes)", file=sys.stderr)

if __name__ == '__main__':
    main()
