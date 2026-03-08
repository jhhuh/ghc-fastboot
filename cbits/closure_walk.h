#ifndef CLOSURE_WALK_H
#define CLOSURE_WALK_H

#include <stdint.h>
#include <stddef.h>

// Callback invoked for each closure visited.
// Return 0 to continue, non-zero to abort.
typedef int (*ClosureVisitor)(void *closure, uint32_t closure_type,
                              size_t closure_size, void *user_data);

// Walk the closure graph reachable from `root`.
// Calls `visitor` for each closure encountered.
// Returns 0 on success, -1 if a non-freezable closure type is found.
int walk_closure_graph(void *root, ClosureVisitor visitor, void *user_data);

// Check if a closure type is freezable (safe to snapshot).
int is_freezable(uint32_t closure_type);

#endif /* CLOSURE_WALK_H */
