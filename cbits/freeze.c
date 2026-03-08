#include "Rts.h"
#include "fastboot.h"
#include "closure_walk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --------------------------------------------------------------------------
   Serialization state
   -------------------------------------------------------------------------- */

typedef struct {
    uint8_t *buffer;         // output buffer with serialized closures
    size_t buffer_size;      // allocated size
    size_t buffer_used;      // bytes written

    // Address map: original heap addr -> offset in buffer
    struct { void *orig; size_t offset; } *addr_map;
    size_t addr_map_count;
    size_t addr_map_cap;

    // Relocation entries for code pointers (info tables)
    RelocationEntry *relocs;
    size_t n_relocs;
    size_t max_relocs;
} SerializeState;

static SerializeState *serialize_state_new(void) {
    SerializeState *s = calloc(1, sizeof(SerializeState));
    s->buffer_size = 64 * 1024;
    s->buffer = malloc(s->buffer_size);
    s->addr_map_cap = 1024;
    s->addr_map = malloc(s->addr_map_cap * sizeof(s->addr_map[0]));
    s->max_relocs = 1024;
    s->relocs = malloc(s->max_relocs * sizeof(RelocationEntry));
    return s;
}

static void serialize_state_free(SerializeState *s) {
    free(s->buffer);
    free(s->addr_map);
    free(s->relocs);
    free(s);
}

static void record_addr(SerializeState *s, void *orig, size_t offset) {
    if (s->addr_map_count >= s->addr_map_cap) {
        s->addr_map_cap *= 2;
        s->addr_map = realloc(s->addr_map, s->addr_map_cap * sizeof(s->addr_map[0]));
    }
    s->addr_map[s->addr_map_count].orig = orig;
    s->addr_map[s->addr_map_count].offset = offset;
    s->addr_map_count++;
}

// Linear scan lookup — fine for prototype
static size_t lookup_addr(SerializeState *s, void *orig) {
    for (size_t i = 0; i < s->addr_map_count; i++) {
        if (s->addr_map[i].orig == orig) return s->addr_map[i].offset;
    }
    return (size_t)-1;
}

static void record_reloc(SerializeState *s, size_t offset, uint8_t type) {
    if (s->n_relocs >= s->max_relocs) {
        s->max_relocs *= 2;
        s->relocs = realloc(s->relocs, s->max_relocs * sizeof(RelocationEntry));
    }
    s->relocs[s->n_relocs].offset = offset;
    s->relocs[s->n_relocs].type = type;
    memset(s->relocs[s->n_relocs].reserved, 0, 7);
    s->n_relocs++;
}

/* --------------------------------------------------------------------------
   Serialization visitor — called by walk_closure_graph for each closure
   -------------------------------------------------------------------------- */

static int serialize_visitor(void *closure, uint32_t type,
                             size_t size, void *user_data) {
    SerializeState *s = (SerializeState *)user_data;
    (void)type;

    // Ensure buffer space
    while (s->buffer_used + size > s->buffer_size) {
        s->buffer_size *= 2;
        s->buffer = realloc(s->buffer, s->buffer_size);
    }

    size_t offset = s->buffer_used;

    // Record original address -> buffer offset mapping
    record_addr(s, closure, offset);

    // Copy raw closure bytes into buffer
    memcpy(s->buffer + offset, closure, size);

    // First word is the info table pointer — needs relocation
    record_reloc(s, offset, RELOC_CODE_PTR);

    s->buffer_used += size;
    return 0;
}

/* --------------------------------------------------------------------------
   Internal pointer fixup
   --------------------------------------------------------------------------

   After serialization, pointer fields in the buffer still point to the
   original heap. We rewrite them to buffer-relative offsets for internal
   pointers, and record relocations for external pointers (static closures,
   etc. not in our snapshot).

   Pointer tags are stripped — we don't preserve them. The restore side
   would need to re-tag if needed.
   -------------------------------------------------------------------------- */

// Try to fix a single pointer field at the given buffer position.
// The field contains an original heap pointer. If we have a mapping
// for it, replace with buffer-relative offset. Otherwise record a
// relocation for it (it's an external pointer).
static void fix_one_ptr(SerializeState *s, size_t field_offset) {
    StgClosure **field = (StgClosure **)(s->buffer + field_offset);
    StgClosure *raw = *field;
    StgClosure *orig = UNTAG_CLOSURE(raw);
    StgWord tag = (StgWord)raw & TAG_MASK;

    // Follow indirections on the original heap — the walker followed them
    // during serialization, so the addr_map stores the final target, not
    // any intermediate IND nodes.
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

    size_t target = lookup_addr(s, (void *)orig);
    if (target != (size_t)-1) {
        // Internal pointer — replace with buffer offset, preserving tag
        *field = (StgClosure *)(uintptr_t)(target | tag);
    } else {
        // External pointer (static closure, etc.) — record relocation.
        // NOTE: these are data pointers to static closures, not code pointers,
        // but they shift by the same delta as code pointers since both are
        // relative to the binary's load base. RELOC_CODE_PTR with code_delta
        // handles both cases correctly.
        record_reloc(s, field_offset, RELOC_CODE_PTR);
    }
}

static void fix_internal_pointers(SerializeState *s) {
    // Walk the addr_map in order — each entry corresponds to a closure
    // at a known offset. We use the original info table (still valid since
    // the original code hasn't been unloaded) to determine the layout.
    for (size_t i = 0; i < s->addr_map_count; i++) {
        size_t offset = s->addr_map[i].offset;
        // Determine the closure size by looking at the next entry (or buffer end)
        size_t next_offset = (i + 1 < s->addr_map_count)
            ? s->addr_map[i + 1].offset
            : s->buffer_used;
        (void)next_offset;

        // The info pointer in the buffer still points to the original info table
        // (we haven't zeroed it), so get_itbl works on the original closure.
        StgClosure *orig = (StgClosure *)s->addr_map[i].orig;
        const StgInfoTable *info = get_itbl(orig);
        uint32_t type = info->type;

        // Base of payload in the buffer depends on closure type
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
            // payload starts at offset + sizeof(StgHeader)
            size_t payload_off = offset + sizeof(StgHeader);
            for (uint32_t j = 0; j < ptrs; j++) {
                fix_one_ptr(s, payload_off + j * sizeof(StgWord));
            }
            break;
        }

        case THUNK:
        case THUNK_1_0:
        case THUNK_2_0:
        case THUNK_1_1:
        case THUNK_STATIC:
        {
            uint32_t ptrs = info->layout.payload.ptrs;
            // StgThunk has header + StgSMPThunkHeader before payload
            size_t payload_off = offset + sizeof(StgThunkHeader);
            for (uint32_t j = 0; j < ptrs; j++) {
                fix_one_ptr(s, payload_off + j * sizeof(StgWord));
            }
            break;
        }

        case THUNK_SELECTOR:
        {
            // selectee is the first field after the thunk header
            size_t selectee_off = offset + sizeof(StgThunkHeader);
            fix_one_ptr(s, selectee_off);
            break;
        }

        case AP:
        {
            // StgAP: header, arity (HalfWord), n_args (HalfWord), fun, payload...
            // fun field offset
            size_t fun_off = offset + offsetof(StgAP, fun);
            fix_one_ptr(s, fun_off);
            // TODO: walk AP payload using bitmap
            break;
        }

        case PAP:
        {
            size_t fun_off = offset + offsetof(StgPAP, fun);
            fix_one_ptr(s, fun_off);
            // TODO: walk PAP payload using bitmap
            break;
        }

        case AP_STACK:
        {
            size_t fun_off = offset + offsetof(StgAP_STACK, fun);
            fix_one_ptr(s, fun_off);
            // TODO: walk AP_STACK payload as stack frames
            break;
        }

        case MUT_ARR_PTRS_FROZEN_DIRTY:
        case MUT_ARR_PTRS_FROZEN_CLEAN:
        {
            StgMutArrPtrs *orig_arr = (StgMutArrPtrs *)orig;
            size_t payload_off = offset + offsetof(StgMutArrPtrs, payload);
            for (StgWord j = 0; j < orig_arr->ptrs; j++) {
                fix_one_ptr(s, payload_off + j * sizeof(StgWord));
            }
            break;
        }

        case SMALL_MUT_ARR_PTRS_FROZEN_DIRTY:
        case SMALL_MUT_ARR_PTRS_FROZEN_CLEAN:
        {
            StgSmallMutArrPtrs *orig_arr = (StgSmallMutArrPtrs *)orig;
            size_t payload_off = offset + offsetof(StgSmallMutArrPtrs, payload);
            for (StgWord j = 0; j < orig_arr->ptrs; j++) {
                fix_one_ptr(s, payload_off + j * sizeof(StgWord));
            }
            break;
        }

        // No pointer fields to fix
        case CONSTR_0_1:
        case CONSTR_0_2:
        case FUN_0_1:
        case FUN_0_2:
        case THUNK_0_1:
        case THUNK_0_2:
        case ARR_WORDS:
        case CONSTR_NOCAF:
        case COMPACT_NFDATA:
        case BLACKHOLE:
            break;

        // IND/IND_STATIC shouldn't appear (walker follows them)
        case IND:
        case IND_STATIC:
            break;

        default:
            break;
        }
    }
}

/* --------------------------------------------------------------------------
   Public API — freeze a closure graph to a snapshot file
   -------------------------------------------------------------------------- */

StgWord fastboot_freeze_closure(Capability *cap, StgClosure *root, const char *path) {
    (void)cap;

    /* Debug: inspect the root closure */
    {
        StgClosure *untagged = UNTAG_CLOSURE(root);
        const StgInfoTable *info = get_itbl(untagged);
        fprintf(stderr, "fastboot_freeze: root=%p untagged=%p info=%p type=%u\n",
                (void *)root, (void *)untagged, (void *)untagged->header.info, info->type);
    }

    SerializeState *state = serialize_state_new();
    int ret = walk_closure_graph(root, serialize_visitor, state);
    if (ret != 0) {
        fprintf(stderr, "fastboot_freeze: walk failed (non-freezable closure encountered)\n");
        serialize_state_free(state);
        return 1;
    }

    // Fix internal pointers in the serialized buffer
    fix_internal_pointers(state);

    // Write snapshot file
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "fastboot_freeze: cannot open %s: %s\n", path, strerror(errno));
        serialize_state_free(state);
        return 1;
    }

    SnapshotHeader header;
    memset(&header, 0, sizeof(header));
    header.magic = FASTBOOT_MAGIC;
    header.version = FASTBOOT_VERSION;
    header.text_base = fastboot_get_text_base();
    header.n_regions = 1;
    header.n_relocations = state->n_relocs;
    header.data_offset = sizeof(SnapshotHeader)
                       + 1 * sizeof(SnapshotRegion)
                       + state->n_relocs * sizeof(RelocationEntry);
    header.data_size = state->buffer_used;
    header.uncompressed_size = state->buffer_used;

    fwrite(&header, sizeof(header), 1, f);

    SnapshotRegion region;
    memset(&region, 0, sizeof(region));
    region.addr = 0;  // assigned at restore time
    region.size = state->buffer_used;
    region.perms = 0;  // PROT_READ | PROT_WRITE at restore
    region.file_offset = 0;
    fwrite(&region, sizeof(region), 1, f);

    fwrite(state->relocs, sizeof(RelocationEntry), state->n_relocs, f);

    fwrite(state->buffer, 1, state->buffer_used, f);

    fclose(f);

    fprintf(stderr, "fastboot_freeze: %s: %zu closures, %zu bytes, %zu relocations\n",
            path, state->addr_map_count, state->buffer_used, state->n_relocs);

    serialize_state_free(state);
    return 0;
}
