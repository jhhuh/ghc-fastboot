#include "Rts.h"
#include "closure_walk.h"

#include <stdio.h>

// Count visitor — just counts closures and total bytes for now
typedef struct {
    size_t n_closures;
    size_t total_bytes;
} CountState;

static int count_visitor(void *closure, uint32_t type,
                         size_t size, void *user_data) {
    CountState *state = (CountState *)user_data;
    state->n_closures++;
    state->total_bytes += size;
    (void)closure;
    (void)type;
    return 0;
}

// Called from Cmm stg_freeze primop.
StgWord fastboot_freeze_closure(Capability *cap, StgClosure *root, const char *path) {
    (void)cap;  // TODO: use for stopAllCapabilities in future

    CountState state = {0, 0};
    int ret = walk_closure_graph(root, count_visitor, &state);

    fprintf(stderr, "fastboot_freeze: path=%s closures=%zu bytes=%zu ret=%d\n",
            path, state.n_closures, state.total_bytes, ret);

    if (ret != 0) {
        fprintf(stderr, "fastboot_freeze: walk failed (non-freezable closure encountered)\n");
        return 1;
    }

    // TODO: serialize to file (Task 7)
    return 0;
}
