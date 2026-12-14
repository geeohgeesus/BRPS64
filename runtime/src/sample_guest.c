#include "runtime.h"

/* A stand-in for one recompiled function. The real lift registers the game's
 * functions the same way and calls them through rt_call. */
void sample_guest(CPUState *ctx) {
    ctx->x[0] = 0x53415250ull; /* 'SARP' */
    ctx->x[1] = guest_heap_size();
}
