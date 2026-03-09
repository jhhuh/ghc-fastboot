#define _GNU_SOURCE
#include "Rts.h"
#include "rts/storage/Block.h"
#include "rts/storage/GC.h"
#include "fastboot.h"
#include "closure_walk.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

/* --------------------------------------------------------------------------
   Address hash table — O(1) lookup from heap address to buffer offset
   -------------------------------------------------------------------------- */

#define ADDR_MAP_INIT_CAP 8192
#define ADDR_MAP_LOAD_PCT 70

typedef struct {
    void  *key;     /* original heap address (NULL = empty slot) */
    size_t offset;  /* offset in serialization buffer */
} AddrMapEntry;

typedef struct {
    AddrMapEntry *buckets;
    size_t count;
    size_t capacity;
} AddrMap;

static size_t addr_hash(void *ptr, size_t cap) {
    uintptr_t h = (uintptr_t)ptr;
    h = (h >> 3) * 2654435761u;
    return h & (cap - 1);
}

static void addr_map_init(AddrMap *m) {
    m->capacity = ADDR_MAP_INIT_CAP;
    m->count = 0;
    m->buckets = calloc(m->capacity, sizeof(AddrMapEntry));
}

static void addr_map_grow(AddrMap *m) {
    size_t new_cap = m->capacity * 2;
    AddrMapEntry *new_buckets = calloc(new_cap, sizeof(AddrMapEntry));
    for (size_t i = 0; i < m->capacity; i++) {
        if (m->buckets[i].key != NULL) {
            size_t idx = addr_hash(m->buckets[i].key, new_cap);
            while (new_buckets[idx].key != NULL)
                idx = (idx + 1) & (new_cap - 1);
            new_buckets[idx] = m->buckets[i];
        }
    }
    free(m->buckets);
    m->buckets = new_buckets;
    m->capacity = new_cap;
}

static void addr_map_insert(AddrMap *m, void *key, size_t offset) {
    if (m->count * 100 >= m->capacity * ADDR_MAP_LOAD_PCT)
        addr_map_grow(m);
    size_t idx = addr_hash(key, m->capacity);
    while (m->buckets[idx].key != NULL) {
        if (m->buckets[idx].key == key) {
            m->buckets[idx].offset = offset;
            return;
        }
        idx = (idx + 1) & (m->capacity - 1);
    }
    m->buckets[idx].key = key;
    m->buckets[idx].offset = offset;
    m->count++;
}

static size_t addr_map_lookup(AddrMap *m, void *key) {
    size_t idx = addr_hash(key, m->capacity);
    for (;;) {
        if (m->buckets[idx].key == NULL) return (size_t)-1;
        if (m->buckets[idx].key == key) return m->buckets[idx].offset;
        idx = (idx + 1) & (m->capacity - 1);
    }
}

/* --------------------------------------------------------------------------
   Serialization state
   -------------------------------------------------------------------------- */

typedef struct {
    uint64_t addr;
    char    *name;
    uint16_t name_len;
} SymbolInfo;

/* target_va: fixed address inside the 1TB heap range (see fastboot.h) */

typedef struct {
    uint8_t *buffer;
    size_t buffer_size;
    size_t buffer_used;

    uint64_t target_va;  /* pre-baked base address for internal pointers */

    /* Hash table: heap addr -> buffer offset (O(1) lookup) */
    AddrMap addr_map;

    /* Ordered list for iteration during fix_internal_pointers */
    struct { void *orig; size_t offset; } *addr_list;
    size_t addr_list_count;
    size_t addr_list_cap;

    RelocationEntry *relocs;
    size_t n_relocs;
    size_t max_relocs;

    SymbolInfo *symbols;
    size_t n_symbols;
    size_t max_symbols;
} SerializeState;

static SerializeState *serialize_state_new(void) {
    SerializeState *s = calloc(1, sizeof(SerializeState));
    s->buffer_size = 64 * 1024;
    s->buffer = malloc(s->buffer_size);
    s->target_va = FASTBOOT_TARGET_VA_BASE + FIRST_BLOCK_OFF;
    addr_map_init(&s->addr_map);
    s->addr_list_cap = 1024;
    s->addr_list = malloc(s->addr_list_cap * sizeof(s->addr_list[0]));
    s->max_relocs = 1024;
    s->relocs = malloc(s->max_relocs * sizeof(RelocationEntry));
    s->max_symbols = 256;
    s->symbols = malloc(s->max_symbols * sizeof(SymbolInfo));
    return s;
}

static void serialize_state_free(SerializeState *s) {
    free(s->buffer);
    free(s->addr_map.buckets);
    free(s->addr_list);
    free(s->relocs);
    for (size_t i = 0; i < s->n_symbols; i++)
        free(s->symbols[i].name);
    free(s->symbols);
    free(s);
}

static void record_addr(SerializeState *s, void *orig, size_t offset) {
    addr_map_insert(&s->addr_map, orig, offset);
    if (s->addr_list_count >= s->addr_list_cap) {
        s->addr_list_cap *= 2;
        s->addr_list = realloc(s->addr_list, s->addr_list_cap * sizeof(s->addr_list[0]));
    }
    s->addr_list[s->addr_list_count].orig = orig;
    s->addr_list[s->addr_list_count].offset = offset;
    s->addr_list_count++;
}

static size_t lookup_addr(SerializeState *s, void *orig) {
    return addr_map_lookup(&s->addr_map, orig);
}

/* --------------------------------------------------------------------------
   Symbol table — deduplicate by address, look up via dladdr
   -------------------------------------------------------------------------- */

static uint16_t find_or_add_symbol(SerializeState *s, void *addr) {
    uintptr_t uaddr = (uintptr_t)addr;

    /* Check if already recorded */
    for (size_t i = 0; i < s->n_symbols; i++) {
        if (s->symbols[i].addr == uaddr)
            return (uint16_t)i;
    }

    /* Look up symbol name via dladdr */
    Dl_info info;
    char *name = NULL;
    if (dladdr(addr, &info) && info.dli_sname) {
        name = strdup(info.dli_sname);
    } else {
        /* No symbol — generate a placeholder with hex address */
        char buf[32];
        snprintf(buf, sizeof(buf), "_unknown_0x%lx", (unsigned long)uaddr);
        name = strdup(buf);
    }

    if (s->n_symbols >= s->max_symbols) {
        s->max_symbols *= 2;
        s->symbols = realloc(s->symbols, s->max_symbols * sizeof(SymbolInfo));
    }

    uint16_t idx = (uint16_t)s->n_symbols;
    s->symbols[s->n_symbols].addr = uaddr;
    s->symbols[s->n_symbols].name = name;
    s->symbols[s->n_symbols].name_len = (uint16_t)strlen(name);
    s->n_symbols++;
    return idx;
}

/* --------------------------------------------------------------------------
   Relocation recording
   -------------------------------------------------------------------------- */

static void record_reloc(SerializeState *s, uint32_t offset,
                         uint16_t type, uint16_t symbol_idx) {
    if (s->n_relocs >= s->max_relocs) {
        s->max_relocs *= 2;
        s->relocs = realloc(s->relocs, s->max_relocs * sizeof(RelocationEntry));
    }
    s->relocs[s->n_relocs].offset = offset;
    s->relocs[s->n_relocs].type = type;
    s->relocs[s->n_relocs].symbol_idx = symbol_idx;
    s->n_relocs++;
}

/* --------------------------------------------------------------------------
   Serialization visitor
   -------------------------------------------------------------------------- */

static int serialize_visitor(void *closure, uint32_t type,
                             size_t size, void *user_data) {
    SerializeState *s = (SerializeState *)user_data;
    (void)type;

    while (s->buffer_used + size > s->buffer_size) {
        s->buffer_size *= 2;
        s->buffer = realloc(s->buffer, s->buffer_size);
    }

    size_t offset = s->buffer_used;
    record_addr(s, closure, offset);
    memcpy(s->buffer + offset, closure, size);

    /* Info table pointer (first word) — always an external code pointer */
    uint16_t sym_idx = find_or_add_symbol(s, (void *)((StgClosure *)closure)->header.info);
    record_reloc(s, (uint32_t)offset, RELOC_CODE_PTR, sym_idx);

    s->buffer_used += size;
    return 0;
}

/* --------------------------------------------------------------------------
   Internal pointer fixup — rewrite pointer fields in the serialized buffer
   -------------------------------------------------------------------------- */

/* Follow indirection chain on original heap to find the real target */
static StgClosure *follow_indirections(StgClosure *orig, StgWord *out_tag) {
    StgWord tag = 0;
    for (;;) {
        const StgInfoTable *info = get_itbl(orig);
        if (info->type == IND || info->type == IND_STATIC) {
            StgClosure *next = ((StgInd *)orig)->indirectee;
            tag = (StgWord)next & TAG_MASK;
            orig = UNTAG_CLOSURE(next);
        } else if (info->type == BLACKHOLE) {
            StgClosure *indirectee = ((StgInd *)orig)->indirectee;
            if (indirectee != NULL) {
                StgClosure *ind_untagged = UNTAG_CLOSURE(indirectee);
                const StgInfoTable *ind_info = get_itbl(ind_untagged);
                if (ind_info->type != TSO && ind_info->type != BLOCKING_QUEUE) {
                    tag = (StgWord)indirectee & TAG_MASK;
                    orig = ind_untagged;
                    continue;
                }
            }
            break;
        } else {
            break;
        }
    }
    *out_tag = tag;
    return orig;
}

/* Fix a single pointer field at field_offset in the buffer */
static void fix_one_ptr(SerializeState *s, size_t field_offset) {
    StgClosure **field = (StgClosure **)(s->buffer + field_offset);
    StgClosure *raw = *field;
    StgClosure *orig = UNTAG_CLOSURE(raw);
    StgWord tag = (StgWord)raw & TAG_MASK;

    /* Follow indirections on original heap */
    orig = follow_indirections(orig, &tag);

    size_t target = lookup_addr(s, (void *)orig);
    if (target != (size_t)-1) {
        /* Internal pointer — store as absolute address: target_va + offset + tag */
        *field = (StgClosure *)(uintptr_t)(s->target_va + target + tag);
        record_reloc(s, (uint32_t)field_offset, RELOC_INTERNAL, 0xFFFF);
    } else {
        /* External pointer — leave absolute address, record reloc + symbol */
        /* Determine if it's a static closure or code/info pointer.
           Static closures have a valid info table we can inspect. */
        uint16_t sym_idx = find_or_add_symbol(s, (void *)orig);
        /* Restore the tagged pointer for the external reference */
        *field = (StgClosure *)((uintptr_t)orig | tag);
        record_reloc(s, (uint32_t)field_offset, RELOC_STATIC, sym_idx);
    }
}

static void fix_internal_pointers(SerializeState *s) {
    for (size_t i = 0; i < s->addr_list_count; i++) {
        size_t offset = s->addr_list[i].offset;
        StgClosure *orig = (StgClosure *)s->addr_list[i].orig;
        const StgInfoTable *info = get_itbl(orig);
        uint32_t type = info->type;

        switch (type) {
        case CONSTR:
        case CONSTR_1_0:
        case CONSTR_2_0:
        case CONSTR_1_1:
        case FUN:
        case FUN_1_0:
        case FUN_2_0:
        case FUN_1_1:
        case FUN_STATIC:
        {
            uint32_t ptrs = info->layout.payload.ptrs;
            size_t payload_off = offset + sizeof(StgHeader);
            for (uint32_t j = 0; j < ptrs; j++)
                fix_one_ptr(s, payload_off + j * sizeof(StgWord));
            break;
        }

        case THUNK:
        case THUNK_1_0:
        case THUNK_2_0:
        case THUNK_1_1:
        case THUNK_STATIC:
        {
            uint32_t ptrs = info->layout.payload.ptrs;
            size_t payload_off = offset + sizeof(StgThunkHeader);
            for (uint32_t j = 0; j < ptrs; j++)
                fix_one_ptr(s, payload_off + j * sizeof(StgWord));
            break;
        }

        case THUNK_SELECTOR:
        {
            size_t selectee_off = offset + sizeof(StgThunkHeader);
            fix_one_ptr(s, selectee_off);
            break;
        }

        case AP:
        {
            size_t fun_off = offset + offsetof(StgAP, fun);
            fix_one_ptr(s, fun_off);
            /* TODO: walk AP payload using bitmap */
            break;
        }

        case PAP:
        {
            size_t fun_off = offset + offsetof(StgPAP, fun);
            fix_one_ptr(s, fun_off);
            /* TODO: walk PAP payload using bitmap */
            break;
        }

        case AP_STACK:
        {
            size_t fun_off = offset + offsetof(StgAP_STACK, fun);
            fix_one_ptr(s, fun_off);
            /* TODO: walk AP_STACK payload as stack frames */
            break;
        }

        case MUT_ARR_PTRS_FROZEN_DIRTY:
        case MUT_ARR_PTRS_FROZEN_CLEAN:
        {
            StgMutArrPtrs *orig_arr = (StgMutArrPtrs *)orig;
            size_t payload_off = offset + offsetof(StgMutArrPtrs, payload);
            for (StgWord j = 0; j < orig_arr->ptrs; j++)
                fix_one_ptr(s, payload_off + j * sizeof(StgWord));
            break;
        }

        case SMALL_MUT_ARR_PTRS_FROZEN_DIRTY:
        case SMALL_MUT_ARR_PTRS_FROZEN_CLEAN:
        {
            StgSmallMutArrPtrs *orig_arr = (StgSmallMutArrPtrs *)orig;
            size_t payload_off = offset + offsetof(StgSmallMutArrPtrs, payload);
            for (StgWord j = 0; j < orig_arr->ptrs; j++)
                fix_one_ptr(s, payload_off + j * sizeof(StgWord));
            break;
        }

        case CONSTR_0_1: case CONSTR_0_2:
        case FUN_0_1: case FUN_0_2:
        case THUNK_0_1: case THUNK_0_2:
        case ARR_WORDS: case CONSTR_NOCAF:
        case COMPACT_NFDATA: case BLACKHOLE:
        case IND: case IND_STATIC:
        default:
            break;
        }
    }
}

/* --------------------------------------------------------------------------
   Write symbol table to file (variable-length entries, 8-byte aligned)
   -------------------------------------------------------------------------- */

static size_t write_symbol_table(FILE *f, SerializeState *s) {
    size_t written = 0;
    for (size_t i = 0; i < s->n_symbols; i++) {
        SymbolEntry entry;
        entry.snap_addr = s->symbols[i].addr;
        entry.name_len = s->symbols[i].name_len;
        fwrite(&entry, sizeof(SymbolEntry), 1, f);
        written += sizeof(SymbolEntry);

        /* Write name with NUL terminator */
        size_t name_total = s->symbols[i].name_len + 1;
        fwrite(s->symbols[i].name, 1, name_total, f);
        written += name_total;

        /* Pad to 8-byte boundary */
        size_t padded = (sizeof(SymbolEntry) + name_total + 7) & ~(size_t)7;
        size_t pad = padded - sizeof(SymbolEntry) - name_total;
        if (pad > 0) {
            uint8_t zeros[8] = {0};
            fwrite(zeros, 1, pad, f);
            written += pad;
        }
    }
    return written;
}

/* --------------------------------------------------------------------------
   Public API — freeze a closure graph to a v2 snapshot file
   -------------------------------------------------------------------------- */

StgWord fastboot_freeze_closure(Capability *cap, StgClosure *root, const char *path) {
    (void)cap;

    {
        StgClosure *untagged = UNTAG_CLOSURE(root);
        const StgInfoTable *info = get_itbl(untagged);
        fprintf(stderr, "fastboot_freeze_v2: root=%p type=%u\n",
                (void *)root, info->type);
    }

    SerializeState *state = serialize_state_new();
    int ret = walk_closure_graph(root, serialize_visitor, state);
    if (ret != 0) {
        fprintf(stderr, "fastboot_freeze_v2: walk failed\n");
        serialize_state_free(state);
        return 1;
    }

    fix_internal_pointers(state);

    /* Compute layout */
    size_t reloc_size = state->n_relocs * sizeof(RelocationEntry);

    /* Pre-compute symbol table size */
    size_t symbol_size = 0;
    for (size_t i = 0; i < state->n_symbols; i++) {
        size_t name_total = state->symbols[i].name_len + 1;
        symbol_size += (sizeof(SymbolEntry) + name_total + 7) & ~(size_t)7;
    }

    size_t reloc_offset = sizeof(SnapshotHeaderV2);
    size_t symbol_offset = reloc_offset + reloc_size;
    /* Page-align closure data so thaw can mmap it directly */
    long page_size = sysconf(_SC_PAGESIZE);
    size_t closure_offset = (symbol_offset + symbol_size + (size_t)page_size - 1)
                          & ~((size_t)page_size - 1);

    /* Build header */
    SnapshotHeaderV2 header;
    memset(&header, 0, sizeof(header));
    header.magic = FASTBOOT_MAGIC;
    header.version = FASTBOOT_VERSION_V2;
    header.flags = SNAP_FLAG_SYMBOLS | SNAP_FLAG_FIXED_VA;
    header.snap_text_base = fastboot_get_text_base();
    header.target_va = state->target_va;

    header.reloc_table_offset = reloc_offset;
    header.n_relocations = (uint32_t)state->n_relocs;

    header.symbol_table_offset = symbol_offset;
    header.n_symbols = (uint32_t)state->n_symbols;

    header.fingerprint_table_offset = 0;
    header.n_fingerprints = 0;

    header.closure_data_offset = closure_offset;
    header.closure_data_size = state->buffer_used;

    /* TODO: compute binary_hash from .text + .rodata */

    /* Write file */
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "fastboot_freeze_v2: cannot open %s: %s\n",
                path, strerror(errno));
        serialize_state_free(state);
        return 1;
    }

    fwrite(&header, sizeof(header), 1, f);
    fwrite(state->relocs, sizeof(RelocationEntry), state->n_relocs, f);
    write_symbol_table(f, state);

    /* Pad to page boundary for mmap-friendly closure data */
    long cur_pos = ftell(f);
    if (cur_pos >= 0 && (size_t)cur_pos < closure_offset) {
        size_t pad = closure_offset - (size_t)cur_pos;
        uint8_t *zeros = calloc(1, pad);
        fwrite(zeros, 1, pad, f);
        free(zeros);
    }

    fwrite(state->buffer, 1, state->buffer_used, f);
    fclose(f);

    fprintf(stderr, "fastboot_freeze_v2: %s: %zu closures, %zu bytes, "
            "%zu relocs, %zu symbols\n",
            path, state->addr_list_count, state->buffer_used,
            state->n_relocs, state->n_symbols);

    serialize_state_free(state);
    return 0;
}
