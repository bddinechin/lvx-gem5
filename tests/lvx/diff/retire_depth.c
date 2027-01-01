/* TSVC2's s132, whole-file at -O3: aa[0][i] = aa[1][i-1] + b[i] * c[1].
 *
 * THE POINT OF THE i-1.  Row 0 is written and row 1 only read, so the loop
 * vectorizes; and because the store aa[0][i] is what gets aligned, the load
 * aa[1][i-1] lands 8 bytes off a 32-byte boundary.  Its 32-byte vector loads
 * therefore CROSS a 64-byte cache line (offset 40 + size 32 = 72 > 64), which
 * makes them SplitDataRequests -- two translations instead of one.  That
 * second translation is the whole reason this file exists: it is the only
 * window in which MinorCPU's load retirement could commit a load that was
 * then aborted, and a correctly-aligned access has no such window.
 *
 * What that defect was, in one line: canRetireMemRef gated on inst->inLSQ
 * under the comment "only something already sent", but inLSQ is set when the
 * request is PUSHED, before translation.  A load retired between its two
 * fragments' translations is still in the LSQ's `requests' queue, so a branch
 * squashing its stream makes tryToSendToTransfers abort the request --
 * completing it SKIPPED, carrying the packet's untouched allocate() buffer,
 * which the retirement path then read as data.  The destination came back
 * holding a freed std::string ("pu.execute.lsq").  See
 * lvx-csw/docs/iss-memory-level-parallelism.md Sec.8.
 *
 * DO NOT "SIMPLIFY" THIS FILE.  c/vecreuse.c is the same kernel reduced, and
 * it does NOT reproduce: made freestanding and given its optimisation level
 * by an attribute, it gets vector code but not the line-crossing access, and
 * it passed every cell with the broken feature forced on.  The properties
 * that matter here and were each checked by measurement:
 *   - real -O3 on the whole file (the differential matrix has no -O3 cell,
 *     so no fixture in c/ can reach an -O3-only code path at all);
 *   - hosted link, because that is the configuration measured;
 *   - the i-1, for the misalignment above;
 *   - sink() in a SEPARATE translation unit, or GCC proves the call harmless
 *     and hoists the whole nl loop away -- upstream tsvc splits it for the
 *     same reason.
 * NL only scales the run: the answer is the same at 20, 40 and 400, because
 * the kernel is idempotent after the first pass.  20 keeps a run at ~5s.
 */
#include <stdio.h>
#include <string.h>
#ifndef N
#define N 256
#endif
#ifndef NL
#define NL 20
#endif
typedef double real_t;
real_t aa[N][N], b[N], c[N];
int sink(real_t *p, real_t s);
int main(void)
{
    for (int i = 0; i < N; i++) {
        b[i] = (real_t)((i % 7) + 1) * 0.5;
        c[i] = (real_t)((i % 5) + 1) * 0.25;
        for (int j = 0; j < N; j++) aa[i][j] = (real_t)((i * 3 + j) % 11) * 0.125;
    }
    for (int nl = 0; nl < NL; nl++) {
        for (int i = 1; i < N; i++)
            aa[0][i] = aa[1][i-1] + b[i] * c[1];
        sink(&aa[0][0], 0.);
    }
    /* exact bit pattern, so no formatting can hide a difference */
    unsigned long long h = 1469598103934665603ULL;
    for (int i = 0; i < N; i++) {
        unsigned long long w; memcpy(&w, &aa[0][i], 8);
        h = (h ^ w) * 1099511628211ULL;
    }
    printf("s132 hash=%llu\n", h);
    return 0;
}
