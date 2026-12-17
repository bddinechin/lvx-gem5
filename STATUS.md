# LVX gem5 targeting — status

Snapshot of the `arch/lvx` SE-mode port. See `PORTING-PLAN.md` for the strategy
and `PHASE0-FINDINGS.md` for the reuse-LAO spike. Updated 2026-08-02 (the body has
been extended well past that date — hosted C and the full scalar-FP surface landed
2026-09-14).

## Where it stands

**SE-mode functional simulation runs `lvx-mbr-gcc`-compiled C, freestanding and
hosted.** The differential harness (`tests/lvx/diff/`, native-x86 oracle) is clean
across its whole matrix — **96/96**: 12 programs × {lvx-1, lvx-2} × {-O0, -O1,
-O2, -Os} — covering loops, shifts, bitwise ops, integer comparisons, branches,
function calls, the LVX prologue/epilogue, integer division and modulo, and
`__int128`, each checked against the same C compiled and run natively on x86.

**A newlib-linked program runs end to end**: `printf` of integers and `%f`,
`malloc`, `fopen`/`fprintf`/`fgets` round-trip, libm (`sqrt`/`pow`/`exp`), and
`__atomic_fetch_add` all behave. The one hosted libc surface that still aborts the
simulator is `<fenv.h>` — see the gaps below.

The architecture is unchanged from the plan: the MDS `BE/GEM5` output
(`behavior_bodies.inc` + `Decode.c`) is compiled verbatim as C (Layer A), over a
hand-written runtime shim (Layer B) and bundle front-end (Layer C). Nothing is
re-derived; regenerate `generated/` via `regen.sh` / `make -C
lvx-mds/build_lvx/BE/GEM5 install`.

## What works

- Bundle de-bundling, IMMX/multi-syllable reassembly, per-instruction PC, at
  the full architectural bundle width of **18 syllables** -- the ten issue slots
  plus IMMX's eight, i.e. `LVX_MAXBUNDLEWORDS`. That bound was 16 until
  2026-10-09, two short because it had been derived by hand from eight issue
  slots instead of ten, and overflow ended the bundle *while the parallel bit
  still said more syllables followed*: a 17- or 18-syllable bundle executed as
  two, one extra issue and one extra cycle, exit code 0, no diagnostic. Past 18
  the words are not an LVX bundle at all and the decoder now panics naming the
  fetch address. `tests/lvx/diff/check_bundle_syllables.sh` pins all of it,
  including a negative control proving `simInsts` can see a split at all.
  Note gas will not assemble such a bundle -- its resource table caps one near
  15 syllables -- so the test splices the syllables itself.
- Decode → fetch/execute/commit with bundle-boundary commit (read-all-then-
  write-all; the register-swap-in-a-bundle hazard is handled structurally).
- Integer ALU, immediates (incl. >32-bit via IMMX), loads/stores, comparisons,
  conditional branches, `call`/`ret`, `get`/`set` of system registers.
- **Scalar floating point** (f16/f32/f64): full IEEE arithmetic, conversions,
  compares, min/max, classify, and reciprocal seeds — see "Behavior helpers".
- **`GUARD` predication**, memory fences, and **atomic compare-and-swap**
  (`ACSWAP*`). `GUARD` sits in a BCU slot and predicates the other units of its
  own bundle, so execute runs the BCU slots first and then skips the guarded
  ones; suppressing commit alone would not work, since a store writes memory
  during execute.
- The 8×8 **bit-matrix** helpers (`SBMM8*`/`SBMMT8*`), which newlib's `memset`
  reaches through its byte-splat.
- **Syscalls**: the set libgloss issues — `exit`, `write`, `read`, `open`,
  `close`, `lseek`, `fstat`, `stat`, `isatty`, `access`, `unlink` — over the LVX
  ABI (see `../docs/lvx-isa.md`), enough for hosted stdio. `close` deliberately
  reports success without acting on fds 0..2: SE-mode passes guest descriptors
  through to the host, and newlib's exit-time stdio cleanup would otherwise close
  the simulator's own stdout. Covered by `tests/lvx/scall.c` (12 checks).

## Behavior helpers implemented in the shim

The generated bodies call operator helpers; those not implemented are panic stubs
(`helper_stubs.inc`, `lvx_behavior_unimpl`). Reaching one now prints *which*
helper is missing and how to implement it, then `abort()`s. It used to be a bare
`__builtin_trap()` — a `ud2`, so SIGILL with no message, no PC and an empty
`stats.txt`; the only clue was the `.cold` section of whichever body had inlined
it, which is why the `wfxl` case below was misdiagnosed as a compiler bug more
than once. A helper is implemented by
listing it in the `BE/GEM5` `shim-helpers` manifest (in `lvx-mds`) and defining
`Behavior_<name>` in the shim — `helper-stubs.pl` then emits a prototype for it
instead of a stub. Implemented:

- **Core + control/system** (`shim.cc`): the operand/register/storage/memory/
  syscall set, plus `branch_info`, `srhpc_update`, `bcucond`, `intcomp_32/64`,
  `ccbcomp`, `get`, and the `get/set/wfxl/wfxm_check_access` permission checks,
  implementing the LVX scalar-integer control/compare semantics.
- **System-register ownership** — **gone** (2026-12-16/17, lvx-gem5
  `25c8e2d`, lvx-mds `0f035eb`). `shim.cc` used to carry a per-bit-field
  privilege check: the current ring (PS.PL) against the ring owning each field,
  with the field's `rerror`/`werror` deciding what a refusal meant (read
  through, read as zero, drop the write, or trap), over three generated tables
  from `generated/ownership.inc`, and reached through four
  `Behavior_*_check_access` entry points. Some 245 lines, mirroring KVX's
  `Behavior_default_check_access`.
  ADR 0008 retired the PL-ring model, and the regenerated behaviour calls none
  of those entry points, so the walk described nothing and nothing read it. It
  is deleted rather than ported; `ownership.pl` and `ownership.inc` with it, and
  `generated/lvx_csrs.h` took the product slot. `Behavior_get` survives because
  the description still routes an SFR read through it, but it no longer masks:
  there is no ring to hide a field from.
  The staged signposts are worth keeping: the description stopped emitting
  owners on 2026-12-13 (lvx-mds `2f96a08`), leaving an empty OWNER table and
  three `-Warray-bounds` warnings, and `tests/lvx/diff/check_ownership.sh` with
  its two PL1 programs went the same day, the check no longer being able to
  engage. What replaces the per-field check belongs to the trap path, which is
  Gate B — see `docs/riscv-privileged-handoff.md`.
- **Floating point** (`shim_fp.cc`, over Berkeley SoftFloat in `ext/softfloat`,
  RISC-V specialization): the **complete scalar f16/f32/f64 surface** —
  arithmetic (add/sub/mul/fma/div/sqrt/rint), min/max (all four RISC-V variants),
  `floatcomp`, `classify`, the fW↔integer and fW↔fW' conversions, and the
  `vfrec7`/`vfrsqrt7` reciprocal seeds. All match RISC-V FP exactly (see the
  `lvx-fp-matches-riscv` project-memory note); the three widths are generated
  from width macros. Self-checking tests in `tests/lvx/diff/` (`fp_cmp.s`,
  `conv_cmp.s`, `fcomp_cmp.s`, `fp32_cmp.s`, `fp16_cmp.s`, `fast_cmp.s`, driven by
  `check_*.sh`) pass on both cores. The old `fpu_crash_repro.s` (any FP op used to
  SIGILL the gem5 process via the trap stub) now runs.

## Known gaps / next

### Timing (`LVX_CPU=minor`)

**FP divide and square root cost 13 cycles**, not 11, since 2026-10-19. The
functional units are latency buckets, one per pipeline write stage, and there
was none for FD — so the nine `FDIV*`/`FSQRT*` opcodes, which write there,
fell into SF's bucket and ran two cycles short. A latency with no exact bucket
is charged a lower one silently, the routing having no way to say that none
fits, so the per-destination reduction is now measured against the bucket the
FU will actually charge rather than against the bundle's own maximum: the two
can no longer disagree unnoticed. Measured on self-chained `fsqrtw`/`fdivw`:
11.01 → 13.01 cycles a step, with `faddw` unchanged at 4.01; PolyBench's
`correlation`, which has sqrt on a hot path, moves 279849 → 280664.

**MinorCPU could deadlock in a taken-branch bubble** until 2026-10-19, and the
shape is worth knowing because no micro test could reach it. Issue is held off
until the bubble's release cycle, but that stall was not itself a reason to
tick: when the branch had squashed the front end (so no input) and the
pipeline had drained (so nothing in flight), `need_to_tick` went false, the
CPU slept, and nothing existed to wake it. Simulated time stopped dead at a
fixed cycle count. It took an FP-heavy real kernel — PolyBench's `correlation`
— to coincide those three, which is a coverage gap as much as a bug: the
validation suite is micro tests and the differential harness runs `atomic`, so
nothing in CI runs a kernel of that size under `minor`.

**A bundle's results retire at their own latencies** since 2026-10-19, not all
at the bundle's maximum: a 1-cycle `copyd` sharing a bundle with a 3-cycle
`ld` is readable after 1. This is the mirror of the per-source read stages,
and it did *not* need the micro-op split this file long said it would — a
vector parallel to `destRegIdxArr`, and `markupInstDests` taking a
per-destination reduction, is the whole of it. Verified in the scoreboard: one
bundle issued at cycle 216 marks `$r0` ready at 217 and `$r6` at 219.

**Bundle lengths reach fetch** since 2026-10-19, which was a much larger error
than the one above. A bundle's length is known only at decode, and the PC
state's npc came from the *previous* bundle's, so every change of bundle
length read to Execute as a taken branch and squashed the pipeline — six times
the cycles on a loop that alternates lengths, and wrong in proportion to how
much real code's bundle lengths vary. `divmodvx` re-measures 6.7x faster on
its native route. Every hand-written timing fixture was uniform-length, which
is why nothing caught it; `timing_mixlen.s` exists now.

**The hardware-loop back edge is free**, on both sides, as of 2026-10-18. It
was already exempt from the taken-branch penalty (`freeRedirect`), but it
reached the *fetch* side only through Minor's branch predictor, which Fetch2
consults only for a bundle that is `isControl()` — so a loop whose last bundle
held a branch was free, and one whose last bundle held arithmetic paid a full
front-end refill every trip. `BaseISA::fetchRedirect` (new, false by default)
lets the ISA redirect the fetch stream itself, and Fetch2 follows it exactly as
it follows a correct prediction, so Execute later sees a correctly predicted
branch and does not squash. A seven-bundle body went from 10.17 cycles a trip
to 7.18, and costs the same now whether or not its last bundle holds a branch.

Residual: a one- or two-bundle body still floors at ~4.1 cycles a trip rather
than 1 or 2, which is Fetch2's redirect turnaround — the same floor a correctly
predicted branch has, so no longer something peculiar to hardware loops. Taking
it to 1 would need a loop buffer.

**The branch cost model** is complete as of 2026-10-18: a not-taken branch
costs nothing, a taken unconditional one `minTaken`, and a taken conditional
one `minTaken + 1` — the extra being `Opcode@timing`'s `%0: Transfer.<c>`,
now exported per opcode, which says `cb`/`ccb`/`igoto`/`icall` settle the next
PC a stage later than `goto`/`call`/`ret`. All three are measured exactly by
`tests/lvx/diff/check_timing.sh`.

**Per-operand read stages** landed 2026-10-17 too: a store's stored value, an
atomic's, and the integer MAC's accumulator are read at E1 rather than RR, so
the dependence into them is a cycle shorter — what lvx-gcc writes as a
`define_bypass`. An `fmulw` feeding a store is now 3 cycles away, not 4, and a
self-accumulating `maddw` chain costs 1 a step, not 2.

The **load shadow** landed 2026-10-17: `LvxMinorCPU` sets MinorCPU's new
`nonBlockingFuncUnits`, so an instruction leaves its functional unit when its
own latency expires instead of holding it against everything behind it. Work
placed in a long operation's shadow now costs nothing, which it could not
before — see `docs/register-buffer-deps.md`, *Implementing a load shadow*,
for why two other candidate fixes do not work.

Three timing defects were fixed on 2026-10-16 and one named, all in
`docs/register-buffer-deps.md` (the description side: `Written.<member>.<cycle>`
in `lvx-mds/MDS/DOC/MDD.dtd`, `Opcode@timing`); `tests/lvx/diff/check_timing.sh`
pins what was fixed. Fixed: the **GPR tuples** `PGR`/`QGR` were untracked, so
599 lvx_2 opcodes — `lq`, `lo` and every packed SIMD result — had no
destination register and therefore no latency; an **uncached load** (`ld.u`,
`ld.us`) returns at SR, a latency of 15, not the L1's 3; and a **taken branch**
now costs `Processor@minTaken`, charged as a bubble on issue that a pending
result latency elapses against rather than adding to.

Still open, in order of size:

- **A mispredicted branch pays Minor's refill on top of the architectural
  penalty.** The predictor is kept on deliberately, and *not* as a speculation
  mechanism: it stands in for an LVX fetch engine that keeps up with a taken
  branch, and since the penalty is a hard release floor it can only ever make
  a branch cost *more* than the architecture says, never less. Steady-state it
  costs nothing measurable — the directed loops come out at exactly
  `bundles + minTaken(+1)`, with 0.17 cycles a trip of cold start over 1000
  trips. The residue is the first execution of each branch and each loop exit.

  Turning prediction off is not the improvement it sounds like, and the number
  says why: an *unpredicted* redirect costs **5.13 cycles** of front-end refill
  (measured on a hardware loop, whose back edge is never predicted), against
  the 2 or 3 the architecture charges. Minor's refill is structural —
  `executeBranchDelay` plus the three forward delays, each hard-floored at 1
  (`fatal: fetch1ToFetch2ForwardDelay must be >= 1`) — so it cannot be tuned
  below the architectural penalty, and disabling prediction would replace a
  cost LVX does not have with a bigger one it also does not have. Making the
  penalty genuinely independent of prediction needs the front end restructured,
  not a parameter.
- **`XVR` and the RISC-V `RV` register file are still untracked**, so an
  extension-unit or RV64G dependence stalls nothing.

### What the ISS suite now covers under the pipeline model

Three of this week's timing bugs were reachable only by code larger than the
suite, and two of them were introduced with twenty-odd timing assertions
passing over them. `tests/lvx/diff/check_kernel.sh` closes that with two
kernels, both `-O2` so bundle lengths vary and hardware loops appear: a
`stencil` with `fsqrtw`/`fdivw` inside the recurrence, and `seidel` —
PolyBench's seidel-2d shape in double, updated in place, a tight chain of
short-latency work with `fdivd`. Each asserts that it *completes* under
`minor`, computes a host build's answer, and that `atomic` and `minor` agree
on it. ~62k and ~70k bundles, a few seconds a core.

Worth recording: `seidel` is *not* the harder case by divergence from the
functional model — 2.25x against the stencil's 3.92x — which is the argument
for having both rather than against. A single ratio does not say which shapes
a model gets wrong.

That answer check is new coverage in its own right: `run_diff.sh` compares
results against the host but runs the atomic CPU, so until now nothing checked
that the pipeline model computes correctly at all.

Still thin, and in a specific way: two shapes, both stencils, both FP, both
tiny working sets so neither touches the memory system. Nothing here has a
pointer chase, an indirect branch, or a working set past the L1.

### Parallel bundle semantics are now tested, and one of them was wrong

A bundle is not a short sequence: its instructions read their sources at the
same cycle and write afterwards, so a reader beside a writer sees the value
being replaced and two instructions can exchange registers with no temporary.
`LvxStaticInst::execute` gets this structurally -- every sub-instruction's
fetch phase, then every execute phase, then every commit phase -- and nothing
tested it until `tests/lvx/diff/parallel.s` (the swap, a reader beside a
writer of the same register, a three-way rotate, and two `cmoved` writes to
one register under disjoint predicates in both orders). It is worth testing
now because it is exactly what the micro-op split would break: gem5 executes
micro-ops in sequence, so one `StaticInst` per syllable makes syllable k+1
observe k's writes, and the symptom is a wrong answer rather than a crash.

Writing the same test one level down, for memory, found a live bug.
`MEM_load` and `MEM_store` both run from the behaviour *execute* phase, and
execute() ran the non-BCU syllables in slot order -- so a bundle holding a
load and a store to the same address gave an answer that depended on the
assembler's steering: `sd ... ; ld ...' let the load see the stored value,
`ld ... ; sd ...' did not. execute() now runs every syllable that only reads
memory before every syllable that modifies it, reading the generated memory
classification (`lvx_reg_deps[].mem`); the atomics count as modifiers, since
their read and write are one indivisible access and no order can also put a
load before a second atomic's read. Pinned by `check_memorder.sh`, five cases,
each verified by mutation to report its own number.

No compiled code reaches it -- of 50,631 bundles across libc and the
validation binaries, none holds two memory accesses -- which is why it went
unnoticed, and is no reason for the ISS to disagree with the architecture.
Both are the invariants the micro-op split has to preserve, which is why they
are tests and not comments.

Writing it a third time, for *control*, found the third bug of the same shape.
A bundle has two BCU slots, so two taken branches in one bundle is a legal
bundle, and the architecture resolves it by slot: **BCU0 has priority over
BCU1**, conditional or not, so the first slot that transfers is the one that
does. `finishBundle` scanned every syllable for a written NPC and kept
assigning with no `break`, so the *last* writer won -- BCU1 -- and a bundle
with two taken branches went to the wrong target. One taken branch in either
slot was already right, which is what hid it: it needs both slots taken at
once, and GCC's bundler puts at most one transfer in a bundle, so no compiled
code emits one. The loop is now a priority mux, and the comment says that
`subInsts` is in ascending issue-slot order -- which is *not* the order the
syllables executed in, `buildMicroOrder` having put every transfer last.
Pinned by `check_brprio.sh`, five cases: the two with one slot taken catch the
over-correction ("BCU0 wins whenever BCU0 is a branch"), the three with both
taken catch the bug, two of those with one slot unconditional for the
"conditional or not" half of the rule. Each verified by mutation.

So all three levels of the same question -- registers, memory, control -- were
wrong in the same direction, each because a bundle's syllables run in sequence
here and the architecture says they do not. Only the *control* one is a
priority rather than a parallel-read rule, which is why it needed its own
test rather than falling out of the other two.

### The micro-op split landed, and the model was issuing two bundles a cycle

A bundle is now a gem5 macroop whose syllables are micro-ops, one per occupied
issue slot -- what a memory syllable needs in order to be an `isMemRef()` of
its own and go through the load/store queue, which is the remaining step. The
parallel semantics come from a snapshot: the head micro-op runs every
syllable's fetch phase into the thread's `BundleExec` and each micro-op
executes and commits out of that, so a register written by one syllable is
invisible to the next. Functional correctness turns out not to depend on the
timing model at all -- gem5 executes at commit and commits in order -- which
is why the model could be wrong while every answer stayed right. It was.

**A bundle used to be one instruction, so it occupied one functional unit, and
`executeIssueLimit` is 2.** Two consecutive bundles whose syllables landed in
*different* latency buckets issued in the same cycle; two in the same bucket
serialised on `MinorFU::alreadyPushed`. So the issue rate was a function of
functional-unit variety, which is not an LVX property -- one bundle issues per
cycle, always -- and every multi-bundle dependence chain was understated. Ten
unrolled `fmulw` into an ALU consumer measured 42 cycles a trip against the 55
the machine costs, 24% optimistic. **Any `LVX_CPU=minor` figure for code with
mixed-latency bundles, taken before 2026-10-19, is optimistic by up to that
much.** The uniform-latency fixtures were unaffected, which is why 24 timing
assertions passed over it.

Six of those assertions encoded the old behaviour; they now encode the
derivation instead, as exact cycles a trip, and the pre-split binary fails all
six. One bundle per cycle is enforced at *issue*
(`executeOneMacroopPerCycle`), not by narrowing the front end -- doing the
latter also stops the front end running ahead, so a redirect's turnaround
never closes and the hardware loop went from 7 cycles a trip to 10.

The split also surfaced a gap in Minor's own macroop support: `Decode` carried
`predictedTaken` onto the last micro-op but not `triedToPredict`, so a branch
predicted *not* taken reached Execute looking unpredicted -- which both
squashed the front end and told the predictor nothing, so the BTB never
learned and every taken branch paid a full refill. Invisible to an ISA whose
macroops do not contain branches.

Cost: the atomic CPU is unaffected (766k inst/s on the seidel kernel, against
770k on record). Under `minor` that kernel runs 1.72 micro-ops per bundle, so
Minor does that much more per-instruction work; it measures 73k inst/s, with
no like-for-like pre-split figure to compare.

See `docs/register-buffer-deps.md` for the micro-op order's three load-bearing
boundaries and what the LSQ step still needs.

### `gem5.fast` is available, and buys less than one might hope

`VARIANT=fast ./build-cores.sh` builds `gem5-lvx-<N>.fast` beside the `.opt`
binaries. Both are -O3; `.fast` adds NDEBUG and `TRACING_ON=0`, so it drops
the asserts and the whole DPRINTF machinery, and `.opt` adds `-g`.

Measured on the seidel kernel, best of five: **1.12x under `atomic`** (807k ->
906k inst/s) and **1.06x under `minor`** (77.0k -> 82.0k). Worth having, and
not the answer to ISS speed -- the cost is in the generated behaviour and the
pipeline's own data structures, both already optimised in `.opt`, not in trace
checks. The binary is 37 MB against 780 MB, which is the other reason to want
it.

Cycle-identical to `.opt`, which is the test: 277,253 cycles from both on the
kernel, and `run_checks.sh` passes 22/22 on `.fast` (it honours
`GEM5_LVX1`/`GEM5_LVX2`). Note `--debug-flags` is *rejected* there rather than
ignored -- "fatal: Tracing is not enabled" -- so `.opt` stays the one to
develop against. Every harness defaults to the `.opt` name, so `.fast` is
opt-in and is therefore the one that can go stale unnoticed; `build-cores.sh`
says so at the top.

### The hardware loop's prefetch buffer is modelled

`LOOPDO`'s own behaviour invalidates one -- `(EFFECT.ID.invalpfb)` in
`Instruction.yml` -- so the machine replays a hardware loop's body from a
prefetch buffer and the back edge costs no fetch. The ISS made the back edge
free in the *branch* sense (`freeRedirect`, no `minTaken`) but still re-fetched
the body every trip, and paid for that twice:

- a body of 2, 3 or 4 bundles all cost **4.09** cycles a trip, 5 or 6 cost
  **6.12**, and only from 7 up did a trip cost its bundles. The floor is the
  pipeline between Fetch2 deciding the redirect and Execute issuing the
  target -- three forward delays and the signal back.
- the *same* 4-bundle body cost **4.07** inside one 64-byte line and **6.09**
  across two.

Together they cost lvx-mlir's software-pipelined VEC=4 `mymma` its entire
gain: 6.03 cycles a trip against the 4 its scheduler had planned, so
pipelining that kernel looked worthless (`../lvx-mlir/docs/SoftwarePipelining.md`
§11, "On the ISS, 2026-10-21"). lvx-mlir reported two symptoms -- that 6, and
two VEC=8 bodies identical instruction for instruction measuring 0.73 a trip
apart -- and they were one bug, the second the cause of the first.

**It was not a latency, though the commit trace said it was.** On lvx-gem5
`2c12fd73c4` an `Exec` trace of that loop (four bundles: `splatwq`; `lwz`;
`ffmawq`; `lq`) committed the `ffmawq` bundle 4 cycles after the `lwz` bundle,
every trip. Every edge into it was exactly tight against the description
(accumulator 4, from `ffmawq`'s `%3: Read.1;Written.5`; `lq` and `lwz` 3;
`splatwq` 2), so any one of them running two cycles long would also have given
6. The suspects were, in order: `splatwq`'s pair result; `lq`'s pair result,
in the LSQ since 2026-10-20; the accumulator's read/write stages; and two
loads in flight around an FP operation. VEC=8 argued against the accumulator:
it loads its broadcast with `lwso` instead of `splatwq`, its `ffmawq` chain is
five apart, and it did not stall. None of the four was the cause. Read off the
functional units, each edge was charged what the description says (`lwz`->E3=3,
`ffmawq`->E4=4, `lq`->E3=3), and the four bundles issued one per cycle. The two
lost cycles fell between the last bundle of one trip and the first of the
next, with nothing to issue. A fetch bubble appears in commit ticks on
whichever bundle commits next. Issue times (`MinorExecute`) are what separate
a fetch bubble from a dependence stall.

`Fetch2` now holds the body: captured on one trip, emitted from the buffer on
the rest with no redirect and no line fetch, so nothing drains and a trip
costs its bundles. The instruction ending each trip still claims a correct
prediction to the loop top, which is what stops Execute squashing when it
resolves the architectural back edge. Only a straight line between `LS` and
`LE` is taken -- each instruction must start where the last ended -- and a
stream change, a branch out or a body past 32 bundles drops it and the next
trip recaptures, falling back to the fetch-every-trip path.

Measured after: every body length from 2 to 8 costs its bundle count, and the
straddling body costs what the aligned one does (`check_hwloop_fetch.sh`).
`mymma-vec4-pipe` runs at **4.00 cycles a trip against its schedule's 4**, and
the auto-vectorised and hand-written VEC=8 kernels -- identical instruction
for instruction, 0.73 apart before because one straddled a line -- now agree
exactly.

On the kernel that is 5733 -> 4317 cycles at K=48, a 1.52x gain from
pipelining VEC=4 `mymma` (the buffer is lvx-gem5 `bbc1223394`; measured on
`099523f2cf`, 2026-10-21).

**There is no alignment rule for a compiler to follow.** Aligning a loop body
worked around this artefact; the architecture does not require it, and nothing
should teach lvx-gcc or lvx-mlir to do it. On an ISS older than `bbc1223394`
the stopgap is `.balign 64` *before the `loopdo`*, not before the body: `LS` is
the bundle after LOOPDO, so padding placed there lands inside the loop and
reads as a longer body. Aligned by hand that way, VEC=4 measured 3.97.

One thing it cost: those two VEC=8 kernels now measure 19.82 cycles a trip
where the better-placed one measured 19.00, against a schedule of 19. Their
bodies are five bundles with 15-cycle `.u` loads, so fetch is nowhere near the
limit and the 0.8 is something else the buffer introduced on a long body. It
is not alignment any more -- the two agree -- and it is worth finding.
Still open after the 2026-11-03 re-measure (`81c61f43f8`, with the compiler of
that date): the auto-vectorised `VEC=8` `.u` plain kernel is at 19.38 against
19, and `HAND=1` at 19.00 (`../lvx-mlir/docs/SoftwarePipelining.md` §11). The
frozen 2026-10-21 assembly reproduces the case without an lvx-mlir build:
`../validation/iss-kernels/run.sh trip mymma-vec8-unc mymma-vec8hand-unc`
(both 19.82 on `099523f2cf`).

**One trap worth keeping.** The first attempt was functionally wrong, not just
slow: on the cycle the replay starts, Fetch2 carried on decoding the line
sequentially past `LE` and handed Execute instructions from *after* the loop,
which were then committed -- `run_diff`'s oracle caught it as a wrong answer.
The old redirect was saved from that by the `BranchData` it signalled; the
buffer signals none, because not redirecting the front end is the whole point.
The replay has to end the cycle's decoding itself.

**And a second one, found 2026-11-21 (fixed the same day).** The replay path
had a sibling of that bug, four weeks in the tree and reachable only from a
particular micro-state. `fetchEngineRedirect` asked the fetch engine
`fetchRedirect(next_pc)` with `next_pc` being `fetch_info.pc` itself -- the
label the next instruction decoded from the input line will carry -- and the
engine wrote `LS` into it as its answer. On the fetch-every-trip path that is
the redirect; on the replay path the function returns early, no redirect is
signalled and the line at `LE` is deliberately kept, so the label was moved and
the bytes were not. It did no harm as long as the replay ended by a squash from
Execute (the usual case: fetch runs ahead, emits trips the architectural LC
will not honour, and the real exit comes back as a badly predicted branch,
which dumps the input and re-derives the PC from the new line). It did harm
when the replay ended on its own -- `fetchRedirect` saying no because commit
had caught up and the architectural LC was already spent -- because decoding
then resumed on the bytes at `LE` with labels counting from `LS`. The committed
stream carried PCs `LE - LS` bytes too low, invisible to Execute (nothing
compares a PC label with the bytes it labels), until the first PC-relative
branch in it landed `LE - LS` bytes short. In TSVC2 under `LVX_CPU=minor` that
was `set_1d_array`'s 16x-unrolled initialisation loop: its drain chain's exit
`cb.deqz` jumped 448 bytes short back into the chain, which ran twice,
stored the pipelined values at shifted indices, never stored `a[31999]`, and
`s3112` summed the previous test's value there -- a one-element MISMATCH that
only showed with the whole suite's warm-up in front of it, that the same ELF
on `atomic` does not have, and that cost two days of bisecting a compiler bug
that did not exist (`lvx-csw/docs/cms-foundations.md`, 7tricies.241-.246).
The engine is now asked on a clone, and `fetch_info.pc` moves only when the
front end is actually redirected.
Verified on the rebuilt binaries (2026-11-22): the same TSVC2 ELF gives 151
rows identical between `atomic` and `minor`, `s3112` included.

### Loads and stores now go through the load/store queue

Which is what the split was for. A load or store syllable is an `isMemRef()`
of its own, so MinorCPU's queue carries the access and **the data cache sees
it** -- on the seidel kernel, 25,537 accesses and 413 misses where every
counter used to read zero whatever the program did. `check_dcache.sh` pins
that, as the difference between two runs of one fixture.

The access is split across two passes of the syllable's execute phase: one to
compute the address and hand the request to the queue, one to consume the
response. MDS emits one function per phase and there is no seam inside it, so
the phase runs twice -- sound only while a load or store body touches nothing
but its operand slots and the memory helper. BE/GEM5 now decides that rather
than the port assuming it: `lvx_reg_deps[].lsq` is set for an access whose
execute phase has no storage write, trap or branch hint **and** makes exactly
one access, since the queue is one per instruction. 75 of 75 accesses qualify
on lvx_1; 91 of 215 on lvx_2, the other 124 being the extension accesses
(`XLO`, `XSO`, `XPL*`), which also update `$cs.XMF` and the XVR file. Those
and the atomics keep the functional path -- correct, but invisible to the
cache.

LVX's byte masks map straight onto gem5's `byte_enable`, so a `MASKM`-prefixed
access goes out as one request with its gaps simply not enabled, rather than
as the several the functional path splits it into.

**The ISA still states the dependence latency, deliberately.**
`executeMemRefsAssumeFixedLatency` marks a memory reference's destinations at
its functional unit's latency -- `ld` 3 cycles, `ld.u` 15 -- instead of making
dependents wait for the response. The access can still take longer, since
in-order commit waits for the response too, so the hierarchy is a floor rather
than a replacement.

**A miss is not free, and an earlier version of this said so wrongly.** On the
seidel kernel the 413 misses carry 13,085 cycles of miss latency and move the
total by 18, which is what "nearly free" was generalised from -- but that
kernel has independent work to hide them behind. A loop whose next address
depends on the load it just made hides nothing: 2,000 such misses measured
53.7 cycles a trip for a five-bundle body, so about 48 cycles each, because
in-order commit waits for the response and everything behind commit waits for
that. Misses are hidden when there is work to hide them behind and exposed
when there is not, which is the behaviour one wants; what the fixed latency
buys is that *dependents* do not wait, not that misses are cheap.

### Memory accesses issue per bundle, and at E1 (2026-11-09)

Two limits made a memory-dense pipelined kernel run at about one D-cache
access per cycle. SAXPY at II=2 is 34 cycles per 16-iteration trip
statically, and took 48-51:

- **One access per head commit.** A memory micro-op went to the LSQ only at
  the head of in-order commit, so even the two loads of one bundle were sent
  serially. `executeBundleMemoryIssue` sends the rest of a bundle's memory
  micro-ops in the cycle its first one reaches the head, in micro-op order.
  Responses still commit in order. Steady-state trips are now exactly 34.
- **The access waited for the result latency.** With
  `executeMemRefsAssumeFixedLatency`, a load's FU opLat is its result stage,
  so `ld.u` reached memory at issue+15, and everything younger, a loop's exit
  branch included, waited behind it at commit. `executeMemRefAddressLat`
  (E1-RR) sends the access from E1 instead, and the scoreboard keeps the
  result's return cycle when the load commits early
  (`Scoreboard::keepReturnCycle`), so consumers still wait the architectural
  latency. `.us` SAXPY's loop exit now costs what plain's does: the first
  epilogue bundle issues at cycle 172 against 171, where it was 192.

**Plain-load runs got ~12 cycles slower per SAXPY call, and that is the fix
showing, not a regression.** `takenBranchBubble` is anchored at the branch's
issue but applied at its commit. While commit trailed issue by a load's 15
cycles, the bubble had already expired when the branch committed, so taken
branches behind loads cost ~1 cycle instead of the intended ~4. Cycle counts
from before this change undercharge taken branches that follow loads.

The load return queue is 32 deep: `executeLSQTransfersQueueSize` and
`executeMaxAccessesInMemory` are 32, and the L1 D-cache has 32 MSHRs
(`run_lvx.py`).

**Open: the D-cache returns at most one response per CPU cycle.** gem5's
generic `PacketQueue` sends one packet per event and pushes the next to
`curTick()+1` (`src/mem/packet_queue.cc:167`, "@todo Revisit the +1"). Two
loads sent in the same cycle therefore return 1 tick apart, and the second
misses the clock edge and is seen a cycle late. SAXPY hides it (its store
bundle commits in that cycle anyway), but back-to-back two-load bundles would
fall back to about one load per cycle. Fixing it means changing the shared
memory system, or giving the D-cache's CPU side a queue that sends every
ready packet per tick.

**Fixed 2026-11-12: `validation/tests/micro/maskwiden.c` failed under
`LVX_CPU=minor` on both cores** (x86 4242, ISS 1024) and passed under atomic.
The failure predated the changes above, and validation normally runs under
atomic, which is why nobody noticed. The cause was the timing path of a
`maskm`'d load. gem5's `byte_enable` keeps the hierarchy off the disabled
bytes, but the response packet still carries all `size` bytes, and the
disabled ones hold whatever the line held. `Behavior_MEM_load` returned them
as loaded. The functional path starts from zero and reads only the enabled
runs. So the test's 0x0F0F mask over four i32 lanes read lane 1 back as 22
instead of 0. Lane 3 escaped, because it lies past the request's extent. The
`MemComplete` pass now clears every byte the mask does not enable.

### There are two levels now, and the second one costs what the ISA says

The description's two load latencies describe two levels: `ld` writes at CR, 3
cycles after RR, which is an L1 hit; `ld.u` carries `MemoryLevel=2` and writes
at SR, 15 cycles, which is the next level reached without touching L1. The
configuration had an L1 and then DRAM, so an L1 miss cost about 48 cycles
where the architecture has something at 15, and the ISS asserted the 15 out of
the description rather than producing it.

With a 256kB 16-way L2 (lvx-gem5 `099523f2cf`, 2026-10-21; tag/data/response
10/10/2 since `2f488ad506`, 2026-10-29, first 11/11/3) **an L1 miss that hits it
costs 15 cycles**, against the description's SR − RR of 15, and a miss past it
costs 67. `check_hierarchy.sh` pins that -- the middle assertion being the one
that matters, since a configuration whose second level has drifted from SR − RR
is no longer describing this machine. The latencies are a modelling choice;
what is not a choice is that there are two levels and roughly what each costs,
which the description fixes.

**This is also the decision on the I-side/D-side asymmetry.** With
`executeMemRefsAssumeFixedLatency` on (decided 2026-10-20), a data access's
*dependents* wait the ISA's latency. Fetch has no such option, so an I-cache
miss always cost the hierarchy's real latency: about 51 cycles each before the
L2. On lvx-mlir's `vtail`, a four-trip loop run once from cold, the pipelined
build was 81 cycles slower (1,548 against 1,467), and its two extra I-cache
misses (17 against 15) account for 102. The 18 D-cache misses, carrying 784 ns
of latency, appear in no cycle count. The alternative was to let the hierarchy
price the D side too; instead the second level makes the hierarchy produce
the architectural numbers, so the fixed D-side latency and `.u`'s 15 agree
with the configuration rather than being asserted beside it. This narrows the
asymmetry without removing it: a dependent still waits the ISA's latency and
not the response (commit does wait for it; see the load/store queue section).

**What the `.u` bypass is worth: no cycles, and that follows from the two
latencies rather than from a measurement.** An L1 hit is CR - RR = 3 and a
`MemoryLevel=2` access is SR - RR = 15; a `.u` load is already charged 15 by
its functional unit, so bypassing L1 to hit L2 at 15 costs exactly what it
costs today. The `check_hierarchy.sh` loop shows the three latencies -- 7
bundles with the value used 4 bundles later, so `ld` at 9.75 cycles a trip
hides its 3 entirely, `ld.u` at 20.92 exposes 11 of its 15, and either load
from L2 costs 20.93.

Those last two agree **by construction** since 2026-10-29, and that is the
point. They did not before: the L2 was tuned to about 15.4 cycles rather than
the architectural 15, a dependent loop with queueing turned that 0.4 into
about 1.15 a trip, and an earlier version of this file read the resulting
22.07 against the 20.92 and called the difference the price of bypassing. It
was a calibration residual. Tightening the L2 to 10/10/2 (`2f488ad506`) removed it, so a
load sourced from level 2 and a `.u` load now cost the same thing -- which is
what the description says they are, and what makes that misreading impossible
to repeat.

So the bypass is a correctness fix with no cycle effect on the access itself.
Its effect is on *other* loads whose lines `.u` should not be evicting.

**It is modelled since 2026-10-29** (lvx-gem5 `9cfc7770ab`; lvx-mds `63d6011` exports the variant mask). The
delay was that the wanted behaviour is narrower than "bypass": Modifier.yml is
explicit that the bypass path *snoops* the L1, so a `.u` load must still see
an earlier cached store to the same line -- the `PCR_L1CE` bit is coherency
against other agents, not against the core's own stores. So it is not
`Request::UNCACHEABLE`, which every level forwards without allocating and
which therefore lands in DRAM at three times what the description gives a
`MemoryLevel=2` access. It is "do not allocate on a miss, serve a hit
normally", and gem5 already does precisely that internally -- `handleFill`
with `allocate=false` completes out of `tempBlock` and installs nothing. What
was missing was a way to ask for it per request at one level:

- `Request::NO_ALLOCATE`, a generic hint and not an LVX flag in `ARCH_BITS`,
  since the architecture-neutral cache is what honours it;
- `allocOnFill()` takes the packet rather than the command, which is forced --
  a `.u` load and an ordinary one are both a `ReadReq`, so the command cannot
  tell them apart, and this is the one point where the question is asked;
- `BaseCache.honour_no_allocate`, **per cache**: the L1 honours it and the L2
  must not, or the access falls through the hierarchy and the hint is
  `UNCACHEABLE` again.

Which variants are MemoryLevel=2 comes from the description as
`LVX_VARIANT_NOALLOC_MASK` (0x0c on both cores), and the generated bodies were
already handing the decoded `variant` value to `MEM_load` as an argument the
shim ignored. `check_noalloc.sh` pins both halves -- 67 D-cache misses against
131 over two passes of 64 lines, the difference exactly the line count, and
the value checks still passing when the allocation assertions are mutated off.

**`Dismissible` is modelled since 2026-10-29 too**, which completes the
modifier: `.s` and `.us` load all-zero bits where they would have faulted, so
a compiler may hoist one above the test that guards it. On the functional path
that is `tryReadBlob` in place of the fatal `readBlob`; through the LSQ it is
a dismissal flag on the syllable's context, because the memory-access
predicate cannot say it -- a predicate-false syllable writes nothing, while a
dismissed load completes and writes zero. It does need the predicate false all
the same, that being the only way `Execute` calls `completeAcc` with no packet
(`execute.cc`'s `!packet` arm), so `completeMicro` keys on the flag instead.
`LVX_VARIANT_DISMISS_MASK` is 0x0a against 0x0c, overlapping on `.us` alone.

**Implementing it found that there were no faults to dismiss.** Minor's
contract is that whatever `initiateAcc` returns is the instruction's fault,
and `NoFault` after a failed translation means the instruction suppressed one
deliberately -- the hook exists for architectures with non-faulting loads.
This port returned `NoFault` unconditionally and dropped
`initiateMemRead`'s return value, so **every** page-table fault was silently
suppressed: a load from an unmapped address left its destination untouched and
execution carried on, which made `ld` and `ld.s` indistinguishable and both
wrong. A plain `ld` from an unmapped address is now a SEGV under `minor`. The
whole ISS check suite is unchanged by that, so nothing was relying on it.

**And "let the hierarchy decide" is not one flag away.** Turning
`executeMemRefsAssumeFixedLatency` off adds exactly one cycle to a load, not a
cache round trip: `ld` goes from 4 to 5 and `ld.u` from 16 to 17. The reason is
that the access initiates at *commit*, which is already the functional unit's
latency into the instruction's life, so the memory time is serialised after
the ISA's rather than being it. For the hierarchy to decide, a load's
functional unit would have to be the address path (one cycle) with the access
issued then -- which is `executeAllowEarlyMemoryIssue`, and that is the one
thing `nonBlockingFuncUnits` cannot be combined with, because the early path
reaches for the instruction at its FU's end and a non-blocking unit has
released it. Load shadow or hierarchy-priced loads: today the model can have
either, and reworking the early path onto the `fuCompleted` stamp is what
would let it have both.

### Simulation speed

`Decoder::decode` used to build a fresh `LvxStaticInst` on **every fetch** --
splitting the bundle by steering, reassembling IMMX, running the generated
operand decode per instruction and building the bundle's register lists -- so
a loop paid for its body's decode on every trip, and anything added to that
constructor was paid per dynamic instruction. Since 2026-10-17 it goes through
`GenericISA::BasicDecodeCache`, keyed on `ExtMachInst`, whose `operator==` and
`std::hash` the port had carried unused since it was written. Worth
**1.14-1.28x** of host instruction rate, measured under the atomic CPU on both
microbenchmarks and real compiled code (`divmodvx`: 603k -> 770k inst/s), and
it changes no cycle count -- verified identical on twelve programs.
`tests/lvx/diff/check_decode_cache.sh` pins the property that makes the
sharing sound.

### Behavior helpers

**25 helpers remain panic stubs on `lvx_2`** (the superset core), 22 on `lvx_1`
— measured 2026-10-08 from `lvx-mds`'s `lvx-refs/BE/GEM5/<core>/helper_stubs.inc`,
which is per core and independent of whichever core `generated/` currently holds.
(35 stub *lines* on lvx_2: a few helpers appear at more than one signature, so
the grep below counts lines, not names.)

This said 60, which was the sum of the groups below when they were written. Two
groups have since been implemented in full and three are partly done, so the
counts in them are upper bounds; each now says what actually remains. Get the
live inventory with:

```sh
grep -B0 lvx_behavior_unimpl src/arch/lvx/generated/helper_stubs.inc |
  grep -oE 'HELPER\([a-z0-9_]+\)'
```

- **`wfxl`/`wfxm` — reachable from hand-written assembly only, as of
  2026-10-08.** These are the general-purpose system-register field writes. Until
  today they were *the* stub a hosted C program reached: newlib's `fenv` was plain
  C over `wfxl $cs`, so `fesetround`/`feclearexcept` aborted the simulator and all
  rounding-mode and exception-flag testing was blocked.
  **That is fixed, and not by implementing this stub.** newlib now uses the ISA's
  dedicated native accessors — `frrm`/`fsrm` for the rounding mode,
  `frflags`/`fsflags` for the exception flags (format `BCU_CSR`,
  `encoding: simple`; of that family only `csrrw`/`csrrs`/`csrrc` are *also*
  RISC-V, so this is no RISC-V dependency). Their generated bodies call **no
  helper at all**, so they need nothing here. Using a generic SFR write where a
  dedicated instruction exists was the actual defect; see
  `lvx-csw/validation/SIMDE.md` and lvx-newlib `d4a84ad`.
  So these are **no longer the highest-value stub** — nothing in C reaches them —
  but still worth implementing, since hand-written assembly touching `$cs` will
  abort. Note the implemented `wfxl_check_access`/`wfxm_check_access` listed above
  are the permission checks, not the operations themselves.
- **Atomics beyond CAS** — ***all implemented, none remain*** (was 12): `MEM_atomic_{add,and,eor,ior,max,maxu,min,minu,
  swap,dus,load,store}` — the `ALADD*`/`ASWAP*` families. CAS is done, and GCC's
  `__atomic_fetch_add` expands without reaching these, so today they are only
  reachable from hand-written assembly.
- **SIMD / vector helper bodies** — **5 remain** of 12 (`bits2bytes`,
  `insert_64`, `join_64_x4`, `reflect_32`, `crc32_be_u32`; `blend`,
  `lanecond_*` and `intcomp_*` are done): `blend`, `lanecond_{8,16,32}`,
  `intcomp_{8,16,128}`, `bits2bytes`, `insert_64`, `join_64_x4`, `reflect_32`,
  `crc32_be_u32`. Note GCC does not use `intcomp_128` — it expands `__int128`
  compares into 64-bit pieces, which `tests/lvx/diff/c/i128.c` pins.
- **Cache and TLB maintenance** — **7 remain** of 17 (`probetlb`, `readtlb`,
  `writetlb`, `invaldtlb`, `invalitlb`, `dinvallsw_owner`, `mmi_owner`; the
  `MEM_d*`/`MEM_i1inval*` family is done): `MEM_d{1inval,flushl,flushlsw,invall,
  invallsw,purgel,purgelsw,touchl}`, `MEM_i1inval{,s}`, `probetlb`, `readtlb`,
  `writetlb`, `invaldtlb`, `invalitlb`, `dinvallsw_owner`, `mmi_owner`. Bare-metal
  concerns with no SE-mode meaning.
- **Privileged / system** — **8 remain** of 10 (`throw_OPCODE` and
  `throw_PRIVILEGE` are done): `rfe`, `waitit`, `idle`, `break`,
  `throw_OPCODE`, `throw_PRIVILEGE`, `syncgroup`, and the `rfe_owner`,
  `stop_owner`, `syncgroup_owner` variants — full-system, out of scope here.
- **Complex FP** — **all 3 remain**, but the `lvx_2`-only packed f16<->i16
  conversions noted with them are ***implemented***: `fmulc_32_32`/`ffmac_32_32`/`fconj_32_32` (FMULWC/FFMAWC,
  both cores), plus the **`lvx_2`-only packed f16↔i16 conversions** (4):
  `f16_to_i16`/`_ui16`, `i16_to_f16`/`ui16_to_f16`. All decompose into standard
  ops and are implementable RISC-V-conformantly.
- Timing/O3, full-system mode: out of scope (SE functional only).

When implementing a helper, the KVX behavior-helper runtime is the reference the
LVX behaviors were generated against: `kv4-csw/lao/LAO/kvx/Behavior.c` and
`kv4-csw/lao/LAO/kvx/kv4/Behavior.c`. LVX signatures take their arguments already
unboxed, so the `Int256_toUInt64` calls at entry that the KVX versions carry are
not needed; only the result is boxed. Port it, then verify against an independent
host-side model rather than merely checking that it stops trapping — that is how
the bit-matrix operand order (`sbmm8d $d = s1, s2` calls `_BMM_8(s2, s1)`) was
pinned.

### Fixed since the last snapshot

- Integer `/` and `%` used to lower to an FP-reciprocal sequence whose mnemonics
  the assembler rejected. lvx-gcc emits the hardware divmod family now;
  `tests/lvx/diff/c/divmod.c` covers it, 8/8 across the matrix.
- Atomics were listed here wholesale as panic stubs; compare-and-swap is in.

## Fixes landed reaching this milestone (2026-07-18)

1. Implemented the control/compare/system-register helpers above (they were panic
   stubs, so `call`/`ret`/branches/`get $ra`/compares crashed with SIGILL).
2. **`operands.c` register decode**: a register operand's raw field is its
   position *within its file*, so it must decode as `filebase + raw`. The compact
   `rc_<class>[raw]` lookup only works for full-file-in-order classes; the
   `onlysetReg` view omits the non-settable PC, so `set $ra` wrote the wrong SFR
   (misc reg 4/CS instead of 3/RA), looping every function epilogue. Fixed with a
   per-class file base (SFR → PC; other files keep the compact table).
