#include "closure_walk.h"
#include "Rts.h"
#include "rts/storage/ClosureTypes.h"

#include <stdlib.h>
#include <string.h>

/* --------------------------------------------------------------------------
   Visited set — open-addressing hash table of pointers
   -------------------------------------------------------------------------- */

#define VISITED_INIT_CAPACITY 4096
#define VISITED_LOAD_FACTOR   70  /* percent */

typedef struct {
    void **buckets;
    size_t count;
    size_t capacity;
} VisitedSet;

static VisitedSet *visited_new(void) {
    VisitedSet *vs = malloc(sizeof(VisitedSet));
    if (!vs) return NULL;
    vs->capacity = VISITED_INIT_CAPACITY;
    vs->count = 0;
    vs->buckets = calloc(vs->capacity, sizeof(void *));
    if (!vs->buckets) { free(vs); return NULL; }
    return vs;
}

static void visited_free(VisitedSet *vs) {
    if (vs) {
        free(vs->buckets);
        free(vs);
    }
}

static size_t hash_ptr(void *ptr, size_t cap) {
    uintptr_t h = (uintptr_t)ptr;
    h = (h >> 3) * 2654435761u;  /* Knuth multiplicative hash, shift out tag bits */
    return h & (cap - 1);
}

static int visited_grow(VisitedSet *vs);

static int visited_contains(VisitedSet *vs, void *ptr) {
    size_t idx = hash_ptr(ptr, vs->capacity);
    for (;;) {
        if (vs->buckets[idx] == NULL) return 0;
        if (vs->buckets[idx] == ptr) return 1;
        idx = (idx + 1) & (vs->capacity - 1);
    }
}

static int visited_insert(VisitedSet *vs, void *ptr) {
    if (vs->count * 100 >= vs->capacity * VISITED_LOAD_FACTOR) {
        if (visited_grow(vs) < 0) return -1;
    }
    size_t idx = hash_ptr(ptr, vs->capacity);
    for (;;) {
        if (vs->buckets[idx] == NULL) {
            vs->buckets[idx] = ptr;
            vs->count++;
            return 0;
        }
        if (vs->buckets[idx] == ptr) return 0;  /* already present */
        idx = (idx + 1) & (vs->capacity - 1);
    }
}

static int visited_grow(VisitedSet *vs) {
    size_t new_cap = vs->capacity * 2;
    void **new_buckets = calloc(new_cap, sizeof(void *));
    if (!new_buckets) return -1;
    for (size_t i = 0; i < vs->capacity; i++) {
        if (vs->buckets[i] != NULL) {
            size_t idx = hash_ptr(vs->buckets[i], new_cap);
            while (new_buckets[idx] != NULL)
                idx = (idx + 1) & (new_cap - 1);
            new_buckets[idx] = vs->buckets[i];
        }
    }
    free(vs->buckets);
    vs->buckets = new_buckets;
    vs->capacity = new_cap;
    return 0;
}

/* --------------------------------------------------------------------------
   Freezability check
   -------------------------------------------------------------------------- */

int is_freezable(uint32_t type) {
    switch (type) {
    /* Constructors */
    case CONSTR:
    case CONSTR_1_0:
    case CONSTR_0_1:
    case CONSTR_2_0:
    case CONSTR_1_1:
    case CONSTR_0_2:
    case CONSTR_NOCAF:

    /* Functions */
    case FUN:
    case FUN_1_0:
    case FUN_0_1:
    case FUN_2_0:
    case FUN_1_1:
    case FUN_0_2:
    case FUN_STATIC:

    /* Thunks */
    case THUNK:
    case THUNK_1_0:
    case THUNK_0_1:
    case THUNK_2_0:
    case THUNK_1_1:
    case THUNK_0_2:
    case THUNK_STATIC:
    case THUNK_SELECTOR:

    /* Applications */
    case AP:
    case PAP:
    case AP_STACK:

    /* Indirections */
    case IND:
    case IND_STATIC:

    /* Blackholes (may contain an indirectee) */
    case BLACKHOLE:

    /* Byte arrays (no pointers) */
    case ARR_WORDS:

    /* Frozen pointer arrays */
    case MUT_ARR_PTRS_FROZEN_DIRTY:
    case MUT_ARR_PTRS_FROZEN_CLEAN:
    case SMALL_MUT_ARR_PTRS_FROZEN_DIRTY:
    case SMALL_MUT_ARR_PTRS_FROZEN_CLEAN:

    /* Compact regions */
    case COMPACT_NFDATA:
        return 1;

    /* Everything else is mutable or not serializable:
       MUT_VAR_*, MVAR_*, TVAR, MUT_ARR_PTRS_*, SMALL_MUT_ARR_PTRS_*,
       WEAK, PRIM, MUT_PRIM, TSO, STACK, BCO, RET_*, frames, etc. */
    default:
        return 0;
    }
}

/* --------------------------------------------------------------------------
   Recursive walker
   -------------------------------------------------------------------------- */

static int walk_rec(StgClosure *p, ClosureVisitor visitor,
                    void *user_data, VisitedSet *visited) {
    const StgInfoTable *info;
    uint32_t type;
    int ret;

    /* Untag the closure pointer */
    p = UNTAG_CLOSURE(p);

    if (p == NULL) return 0;

    /* Follow indirections */
follow_ind:
    info = get_itbl(p);
    type = info->type;

    if (type == IND || type == IND_STATIC) {
        p = UNTAG_CLOSURE(((StgInd *)p)->indirectee);
        if (p == NULL) return 0;
        goto follow_ind;
    }

    if (type == BLACKHOLE) {
        StgClosure *indirectee = UNTAG_CLOSURE(((StgInd *)p)->indirectee);
        /* If the indirectee is a TSO, the thunk is being evaluated —
           treat the BLACKHOLE itself as the closure. Otherwise follow. */
        if (indirectee != NULL) {
            const StgInfoTable *ind_info = get_itbl(indirectee);
            if (ind_info->type != TSO && ind_info->type != BLOCKING_QUEUE) {
                p = indirectee;
                goto follow_ind;
            }
        }
    }

    /* Check visited set */
    if (visited_contains(visited, p)) return 0;
    if (visited_insert(visited, p) < 0) return -1;

    /* Check freezability */
    if (!is_freezable(type)) return -1;

    /* Compute closure size in bytes */
    size_t size_bytes = (size_t)closure_sizeW(p) * sizeof(StgWord);

    /* Call visitor */
    ret = visitor(p, type, size_bytes, user_data);
    if (ret != 0) return ret;

    /* Follow pointer fields based on closure type */
    switch (type) {
    /* Standard layout closures: first `ptrs` payload words are pointers */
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
        for (uint32_t i = 0; i < ptrs; i++) {
            ret = walk_rec(p->payload[i], visitor, user_data, visited);
            if (ret != 0) return ret;
        }
        break;
    }

    /* Thunks use StgThunk layout (payload offset differs due to SMP header) */
    case THUNK:
    case THUNK_1_0:
    case THUNK_2_0:
    case THUNK_1_1:
    case THUNK_STATIC:
    {
        StgThunk *t = (StgThunk *)p;
        uint32_t ptrs = info->layout.payload.ptrs;
        for (uint32_t i = 0; i < ptrs; i++) {
            ret = walk_rec(t->payload[i], visitor, user_data, visited);
            if (ret != 0) return ret;
        }
        break;
    }

    /* No pointer fields */
    case CONSTR_0_1:
    case CONSTR_0_2:
    case FUN_0_1:
    case FUN_0_2:
    case THUNK_0_1:
    case THUNK_0_2:
    case ARR_WORDS:
    case CONSTR_NOCAF:
    case COMPACT_NFDATA:
        break;

    /* Selector thunk: follow selectee */
    case THUNK_SELECTOR:
    {
        StgSelector *sel = (StgSelector *)p;
        ret = walk_rec(sel->selectee, visitor, user_data, visited);
        if (ret != 0) return ret;
        break;
    }

    /* AP: follow fun; payload contains stack chunk with mixed ptr/non-ptr.
       TODO: walk AP payload using the function's bitmap for full accuracy.
       For now we follow only the fun field. */
    case AP:
    {
        StgAP *ap = (StgAP *)p;
        ret = walk_rec(ap->fun, visitor, user_data, visited);
        if (ret != 0) return ret;
        break;
    }

    /* PAP: follow fun; payload is mixed like AP.
       TODO: walk PAP payload using the function's bitmap. */
    case PAP:
    {
        StgPAP *pap = (StgPAP *)p;
        ret = walk_rec(pap->fun, visitor, user_data, visited);
        if (ret != 0) return ret;
        break;
    }

    /* AP_STACK: follow fun; payload is a stack chunk.
       TODO: walk payload as stack frames. */
    case AP_STACK:
    {
        StgAP_STACK *aps = (StgAP_STACK *)p;
        ret = walk_rec(aps->fun, visitor, user_data, visited);
        if (ret != 0) return ret;
        break;
    }

    /* BLACKHOLE that wasn't followed (being evaluated) */
    case BLACKHOLE:
        break;

    /* Frozen arrays of pointers: follow all elements */
    case MUT_ARR_PTRS_FROZEN_DIRTY:
    case MUT_ARR_PTRS_FROZEN_CLEAN:
    {
        StgMutArrPtrs *arr = (StgMutArrPtrs *)p;
        for (StgWord i = 0; i < arr->ptrs; i++) {
            ret = walk_rec(arr->payload[i], visitor, user_data, visited);
            if (ret != 0) return ret;
        }
        break;
    }

    /* Small frozen arrays of pointers */
    case SMALL_MUT_ARR_PTRS_FROZEN_DIRTY:
    case SMALL_MUT_ARR_PTRS_FROZEN_CLEAN:
    {
        StgSmallMutArrPtrs *arr = (StgSmallMutArrPtrs *)p;
        for (StgWord i = 0; i < arr->ptrs; i++) {
            ret = walk_rec(arr->payload[i], visitor, user_data, visited);
            if (ret != 0) return ret;
        }
        break;
    }

    /* IND/IND_STATIC already followed above */
    case IND:
    case IND_STATIC:
        break;

    default:
        /* Should not reach here if is_freezable is correct */
        return -1;
    }

    return 0;
}

/* --------------------------------------------------------------------------
   Public API
   -------------------------------------------------------------------------- */

int walk_closure_graph(void *root, ClosureVisitor visitor, void *user_data) {
    if (root == NULL) return 0;

    VisitedSet *visited = visited_new();
    if (!visited) return -1;

    int ret = walk_rec((StgClosure *)root, visitor, user_data, visited);
    visited_free(visited);
    return ret;
}
