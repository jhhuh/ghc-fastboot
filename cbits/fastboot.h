#ifndef FASTBOOT_H
#define FASTBOOT_H

#include <stdint.h>
#include <stddef.h>

#define FASTBOOT_MAGIC 0x4748435F534E4150ULL  /* "GHC_SNAP" */
#define FASTBOOT_VERSION 1

/* Snapshot flags */
#define SNAPSHOT_FLAG_PROCESS   0x01  /* process-level snapshot (vs closure) */

// Snapshot file layout:
// [SnapshotHeader]
// [SnapshotRegion x n_regions]
// [RelocationEntry x n_relocations]
// [page data (optionally compressed)]

typedef struct {
    uint64_t magic;
    uint32_t version;
    uint32_t n_regions;
    uint32_t n_relocations;
    uint32_t flags;              // reserved
    uint64_t entry_point;        // closure: unused; process: jmp_buf address
    uint64_t stack_pointer;      // closure: unused; process: reserved
    uint64_t text_base;          // .text base address at snapshot time
    uint8_t  binary_hash[32];    // SHA-256 of the binary for safety check
    uint64_t data_offset;        // offset to page data
    uint64_t data_size;          // size of page data
    uint64_t uncompressed_size;  // uncompressed size of page data
} SnapshotHeader;

typedef struct {
    uint64_t addr;       // virtual address
    uint64_t size;       // region size in bytes
    uint32_t perms;      // mmap permissions (PROT_READ | PROT_WRITE | ...)
    uint32_t _pad;
    uint64_t file_offset; // absolute offset in file (page-aligned for mmap)
} SnapshotRegion;

typedef struct {
    uint64_t offset;     // offset within snapshot data to patch
    uint8_t  type;       // relocation type
    uint8_t  reserved[7];
} RelocationEntry;

enum RelocationType {
    RELOC_CODE_PTR = 1,  // pointer into .text (info table, return addr, etc.)
};

// Append-to-binary footer
typedef struct {
    uint64_t snapshot_offset;  // byte offset from start of file
    uint64_t snapshot_size;    // total snapshot size
    uint64_t magic;            // FASTBOOT_MAGIC
} EmbedFooter;

// Per-expression closure snapshot API
int  fastboot_capture(const char *path, void *root, uint64_t ip, uint64_t sp);
int  fastboot_restore(const char *path, uint64_t *out_ip, uint64_t *out_sp);
int  fastboot_embed(const char *exe_path, const char *snapshot_path);
int  fastboot_restore_embedded(uint64_t *out_ip, uint64_t *out_sp);

// Process-level snapshot API
int  fastboot_snapshot_here(const char *path);
void fastboot_early_init(void);

// ASLR relocation support
uint64_t fastboot_get_text_base(void);
void fastboot_apply_relocations(void *snapshot_base,
                                RelocationEntry *relocs, uint32_t n_relocs,
                                int64_t code_delta);

#endif /* FASTBOOT_H */
