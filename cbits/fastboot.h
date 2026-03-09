#ifndef FASTBOOT_H
#define FASTBOOT_H

#include <stdint.h>
#include <stddef.h>

#define FASTBOOT_MAGIC 0x4748435F534E4150ULL  /* "GHC_SNAP" */

/* ===== v1 format (process-level snapshots) ===== */

#define FASTBOOT_VERSION_V1 1
#define SNAPSHOT_FLAG_PROCESS 0x01

typedef struct {
    uint64_t magic;
    uint32_t version;
    uint32_t n_regions;
    uint32_t n_relocations;
    uint32_t flags;
    uint64_t entry_point;
    uint64_t stack_pointer;
    uint64_t text_base;
    uint8_t  binary_hash[32];
    uint64_t data_offset;
    uint64_t data_size;
    uint64_t uncompressed_size;
} SnapshotHeader;

typedef struct {
    uint64_t addr;
    uint64_t size;
    uint32_t perms;
    uint32_t _pad;
    uint64_t file_offset;
} SnapshotRegion;

typedef struct {
    uint64_t offset;
    uint8_t  type;
    uint8_t  reserved[7];
} RelocationEntryV1;

/* ===== v2 format (closure-level freeze/thaw) ===== */

#define FASTBOOT_VERSION_V2 2

#define SNAP_FLAG_SYMBOLS      0x01
#define SNAP_FLAG_FINGERPRINTS 0x02
#define SNAP_FLAG_FIXED_VA     0x04

typedef struct {
    uint64_t magic;
    uint32_t version;              /* = 2 */
    uint32_t flags;

    /* Binary identity: SHA-256 of .text + .rodata only */
    uint8_t  binary_hash[32];

    /* Table locations (byte offsets from start of snapshot) */
    uint64_t reloc_table_offset;
    uint32_t n_relocations;
    uint32_t _pad0;

    uint64_t symbol_table_offset;
    uint32_t n_symbols;
    uint32_t _pad1;

    uint64_t fingerprint_table_offset;
    uint32_t n_fingerprints;
    uint32_t _pad2;

    /* Closure data */
    uint64_t closure_data_offset;
    uint64_t closure_data_size;

    /* Addresses baked into closure data */
    uint64_t snap_text_base;       /* .text base when snapshot was taken */
    uint64_t target_va;            /* fixed VA for zero-copy mmap thaw
                                      all internal ptrs are absolute: target_va + offset
                                      0 = buffer-relative (legacy, needs relocation) */
} SnapshotHeaderV2;

enum RelocationType {
    RELOC_INTERNAL  = 0,
    RELOC_CODE_PTR  = 1,
    RELOC_STATIC    = 2,
};

typedef struct {
    uint32_t offset;
    uint16_t type;
    uint16_t symbol_idx;   /* 0xFFFF = no symbol */
} RelocationEntry;

typedef struct {
    uint64_t snap_addr;
    uint16_t name_len;
    /* followed by: char name[name_len + 1], padded to 8-byte boundary */
} SymbolEntry;

typedef struct {
    uint16_t symbol_idx;
    uint16_t _pad;
    uint64_t ghc_fingerprint;
    uint8_t  bare_hash[16];
    uint8_t  merkle_hash[16];
} FingerprintEntry;

/* Append-to-binary footer */
typedef struct {
    uint64_t snapshot_offset;
    uint64_t snapshot_size;
    uint64_t magic;
} EmbedFooter;

/* ===== Public API ===== */

/* Binary embedding */
int  fastboot_embed(const char *exe_path, const char *snapshot_path);
int  fastboot_embed_self(const char *snapshot_path);

/* Process-level snapshot (v1) */
int  fastboot_snapshot_here(const char *path);
void fastboot_snapshot_point(void);
void fastboot_early_init(void);

/* ASLR support */
uint64_t fastboot_get_text_base(void);
void fastboot_apply_relocations(void *snapshot_base,
                                RelocationEntryV1 *relocs, uint32_t n_relocs,
                                int64_t code_delta);

/* mblock_address_space: the RTS pre-reserves a 1TB VA range at startup.
   HEAP_ALLOCED(p) = begin <= p < end.  We mmap within this range. */
#ifdef MBLOCK_SIZE
struct mblock_address_range {
    W_ begin, end;
    W_ padding[6];
} ATTRIBUTE_ALIGNED(64);
extern struct mblock_address_range mblock_address_space;
#endif

/* Fixed target_va: 900GB into the 1TB reserved range.
   GHC heap starts at mblock_address_space.begin (typically 0x4200000000)
   and grows upward. 900GB offset is far above active heap but within range.
   This is the MBLOCK base; actual data starts at FIRST_BLOCK(target_va). */
#define FASTBOOT_TARGET_VA_BASE (0x4200000000ULL + 900ULL * 1024 * 1024 * 1024)

#endif /* FASTBOOT_H */
