/* A vectorized loop whose destination registers are reused across iterations.
 *
 * TSVC2's s132 reduced: aa[0][i] = aa[1][i-1] + b[i] * c[1].  Row 0 is written
 * and row 1 only read, so the references never alias and the loop vectorizes;
 * the loaded value feeds an FP add whose result is stored, which puts a load's
 * destination and a later write of the same register in flight together.
 *
 * This shape was missing from every gate, and on 2027-01-01 MinorCPU's load
 * retirement (executeMaxRetiredMemRefs) computed the wrong answer for a loop
 * of this shape while all 31 checks here and all 85 validation programs
 * passed -- those checks being hand-written assembly and those programs
 * scalar.
 *
 * HONEST LIMIT: this program does NOT reproduce that defect, and it was
 * checked rather than assumed.  With the feature forced on
 * (LVX_MINOR_PARAMS=executeMaxRetiredMemRefs=31, LVX_CPU=minor) it returns
 * the same answer at N=64/REPS=8 and at N=256/REPS=64.  So this is COVERAGE
 * for a shape nothing else here covers, not a gate for that bug.
 *
 * WHY it does not reproduce, now that the defect is root-caused (2027-01-01,
 * lvx-gem5 8681d0ff2e): not the register reuse this file was written for, and
 * not the software pipeliner either -- an earlier version of this comment
 * guessed the pipeliner and was wrong.  The defect needs a load whose access
 * CROSSES A CACHE LINE, because only a split request has a second translation,
 * and that second translation is the only window in which a retired load could
 * still be aborted.  Here `aa' is 32-byte aligned and N is a power of two, so
 * the vectorized aa[1][i-1] loads land on 32-byte boundaries and never split.
 * In the hosted -O3 build they land at offset 40 of a 64-byte line (40 + 32 =
 * 72) and do.  The -O3 cell this matrix lacks was a real gap too, but it was
 * the second one, not the first.
 *
 * The reproducer is ../retire_depth.c, gated by ../check_retire_depth.sh, and
 * the analysis is in lvx-csw/docs/iss-memory-level-parallelism.md Sec.8.
 *
 * The answer is the result row's BIT PATTERNS folded to a byte, not a
 * comparison of doubles: one wrong lane must change it, and a tolerance would
 * hide exactly the corruption this exists to catch.  No memcpy -- the C tests
 * here are built -ffreestanding -fno-builtin.
 */
#ifndef N
#define N    64
#endif
#ifndef REPS
#define REPS 8
#endif

static double aa[N][N], b[N], c[N];

/* The kernel carries its OWN optimisation level.  The differential matrix
   builds at -O0/-O1/-O2/-Os and this loop only vectorizes at -O3, so without
   this the program compiles scalar in every cell and cannot see the defect it
   exists for -- which is how the first version of this file passed all eight
   cells with the broken feature forced on. */
__attribute__((optimize("O3", "tree-vectorize"), noinline))
static void kernel(void)
{
    for (int r = 0; r < REPS; r++) {
        for (int i = 1; i < N; i++)
            aa[0][i] = aa[1][i - 1] + b[i] * c[1];
        /* One translation unit, so say plainly that the arrays may have moved
           and the next pass must re-read them. */
        __asm__ volatile("" ::: "memory");
    }
}

int main(void)
{
    for (int i = 0; i < N; i++) {
        b[i] = (double)((i % 7) + 1) * 0.5;
        c[i] = (double)((i % 5) + 1) * 0.25;
        for (int j = 0; j < N; j++)
            aa[i][j] = (double)((i * 3 + j) % 11) * 0.125;
    }

    kernel();

    union { double d; unsigned long long u; } v;
    unsigned long long h = 1469598103934665603ULL;
    for (int i = 0; i < N; i++) {
        v.d = aa[0][i];
        h = (h ^ v.u) * 1099511628211ULL;
    }

    /* Fold every byte in, so a difference anywhere reaches the exit code. */
    int out = 0;
    for (int i = 0; i < 8; i++) out ^= (int)((h >> (8 * i)) & 0xFF);
    return out & 0xFF;
}
