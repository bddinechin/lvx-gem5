#!/usr/bin/env bash
#
# II vs iteration period on the MinorCPU model.
#
# On a VLIW the static schedule IS the machine's behaviour: there is no
# dynamic scheduling to absorb a stall or invent one, so a loop of N bundles
# must cost N cycles a trip.  Any difference is a modelling artefact, not a
# property the ISS is entitled to.  check_timing's assertion 2 pins that for a
# loop of independent `addd', where nothing reaches the LSQ; these two
# fixtures pin it for a loop that is nothing BUT memory accesses.
#
# Measured as the difference between TRIPS and 2*TRIPS runs of one fixture,
# which cancels the startup and the cold first trip.
#
#   1. resident, two loads a bundle: 8 bundles and 16 loads a trip, into 16
#      registers nothing reads, from two lines resident after the first trip.
#      Must be 8.0 cycles a trip -- the two LSU slots issuing together.
#   2. resident, one load a bundle: the same 16 loads over 16 bundles. Must be
#      16.0.  Together with (1) this is what says pairing two accesses into one
#      bundle is actually free, rather than the pair costing two cycles
#      somewhere that the bundle count hides.
#   3. streaming, two loads a bundle: the same 8-bundle body with the address
#      advancing 128 bytes a trip, so every trip takes two COLD fills and
#      nothing is reused.  NOTHING CONSUMES THE LOADED VALUES.
#
# (3) was 146.9 cycles a trip against 9 bundles -- 16x -- with 0.92 concurrent
# fills, fewer than one in flight, from two artefacts:
#
#   - in-order commit waited for a load's response even when no instruction
#     depended on the result, so a dead load stalled the machine for a full
#     fill.  Fixed by executeMaxRetiredMemRefs: a sent load leaves the
#     in-flight queue and its destination stays marked in the scoreboard, so
#     dependents wait and nothing else does.
#   - the D-cache then blocked on its MSHR target list instead: a 64-byte line
#     holds EIGHT doubles and tgts_per_mshr was 8, so the ninth reference --
#     the first touch of the NEXT line -- blocked the whole cache.  130.7 of
#     those 136.7 cycles.  run_lvx.py now sets 16.  This was invisible until
#     commit stopped blocking first, which is why raising it alone once
#     changed nothing.
#
# Together: 146.9 -> 44.3 cycles a trip, concurrent fills 0.92 -> 3.26.
#
# BUT 44.3 IS A HISTORICAL FIGURE, NOT THE CURRENT ONE, and the difference is
# the whole reason the streaming arm is reported rather than asserted.  Both
# of those fixes need executeMaxRetiredMemRefs non-zero, and it is back to 0
# (the wrong answer of 2027-01-01, root-caused and fixed in lvx-gem5
# 8681d0ff2e but still not re-enabled).  Measured 2027-01-01 on this fixture:
#
#     depth  0   146.931     <- the default, and the original artefact exactly
#     depth  2   144.281
#     depth  8   146.931
#     depth 31    70.142
#
# So at the DEFAULT this machine cannot express cross-bundle memory-level
# parallelism at all, which matters to anyone measuring a transformation whose
# mechanism IS that parallelism -- unfold, for one: the cycles would come back
# "does not pay" and the reason would be the model, not the compiler.
#
# And even fully on it reaches 70, not 44.3.  The gap is the retirement gates
# added since 44.3 was measured -- the in-flight reader scan, the
# write-after-write writer scan, and instPastAbortPoint -- each of which
# declines retirements the earlier figure took.  Do not plan against 44.3.
#
# The depth curve on THIS fixture, with retirements counted (the DPRINTF in
# Execute::retireSentMemRefs) so that "the knob did nothing" and "the knob
# fired and cycles did not move" are told apart:
#
#     depth   retirements   cycles      depth   retirements   cycles
#         0             0   146749         9         14976    79612
#         1             6   146749        10         14000    78543
#         2         12000   144311        11         15000    78543
#         4         12000   142534        12         14001    77191
#         6         12000   140211        16         16000    70028
#         7         14000   140211        31         16000    70028
#         8            98   146399
#
# Two things to read off it.  First, the cycle benefit has a THRESHOLD near 9
# and saturates at 16: depths 2-7 retire twelve to fourteen thousand accesses
# and barely move the cycles, because what matters is not how many retire but
# how many are outstanding AT ONCE to overlap fills.  So 0 and 31 are the
# endpoints to compare; nothing between them is a gradient.
#
# Second, depth 8 is a sharp reproducible collapse -- 98 retirements where 7
# gives 14000 and 9 gives 14976.  It is NOT the feature failing to fire (98 is
# not 0, so it is not depth 0 wearing another label) and it is NOT a defect in
# canRetireMemRef: on a compiled vectorized kernel (the s132 reproducer,
# retire_depth.c) depths 7, 8 and 9 are IDENTICAL, 38637 retirements and the
# same cycle count. So it is a resonance between this limit and this
# hand-written 9-bundle loop's structure, and correctness is unaffected --
# check_retire_depth.sh passes at depth 8.  Worth knowing before reading a
# cycle number off any single depth on a synthetic fixture.
#
# THE REMAINING GAP IS NOT REACHED BY WITHDRAWING THE PROMISE, or at least not
# cheaply, and the line below saying "the rest needs the fixed-latency promise
# withdrawn" should be read as a hypothesis rather than a plan.  Measured
# 2027-01-02 with executeMemRefsAssumeFixedLatency=False (which additionally
# requires executeMemRefAddressLat=0, a fatal otherwise) at depth 31:
#
#   - the run does NOT complete.  3000s of wall budget produced no output at
#     all, not even the resident arms;
#   - it is NOT hung and NOT a livelock: CPU time is 89.98s of 90s wall, and
#     simulated time advances -- 247,498,000 ticks after 45s of CPU;
#   - 247k cycles is already MORE than this fixture's ENTIRE run at the default
#     (146,749), and it had not finished.  So withdrawing the promise makes
#     this fixture much slower in simulated time, which is the opposite
#     direction from the ~10-cycle floor.
#
# That is consistent with the mechanism rather than surprising: without the
# fixed-latency promise, markupInstDests marks a memory destination
# UNPREDICTABLE at issue, so a CONSUMER cannot issue until the data actually
# arrives.  More loads become retirable, and every load-use stalls.  Whether
# the first outweighs the second is exactly what is unmeasured -- and on this
# fixture, whose loop is two loads and an add, almost every load has an
# immediate consumer, so it is the worst case for the trade rather than a
# neutral probe of it.
#
# AN EARLIER VERSION OF THIS NOTE SAID THE MEASUREMENT COULD NOT BE TAKEN
# BECAUSE THE RUNS WERE SLOW.  The conclusion was right and the reason was
# asserted rather than established: `timeout' counts WALL CLOCK, and this
# machine has spent 434 of 785 hours SUSPENDED (CLOCK_BOOTTIME against
# CLOCK_MONOTONIC; /proc/uptime reports the boottime figure), so a killed job
# here may have had a fraction of its budget in CPU.  Elapsed time is not a
# measure of work on this machine.  A claim about PROGRESS wants CPU time or a
# progress signal from the job -- never elapsed.
#
# STILL SHORT of II, and knowingly.  The floor a real in-order VLIW with
# non-blocking loads reaches here is DDR3's 12.8 B/cycle over 128 bytes, about
# 10 cycles a trip.  What holds it at 44 is that a load whose CONSUMER is
# already in flight is still not retired: executeMemRefsAssumeFixedLatency
# promises the data at the ISA's stated cycle, so such a consumer may have
# issued on that promise and would read a stale register.  On real pipelined
# code that is most of the benefit -- s452 declines 2515 retirements against
# 2793 taken and barely moves (21.82 -> 21.67 cycles an iteration).  Lifting it
# needs the fixed-latency promise withdrawn, which collides with the
# executeMemRefAddressLat guard in execute.cc and is a further modelling step.
#
# So this asserts (1) and (2) and REPORTS (3): the two that pass cannot
# regress unnoticed, and the third records how far the remaining gap is.
#
# Env: LVX_TOOLCHAIN_BIN  GEM5
set -u
here="$(cd "$(dirname "$0")" && pwd)"
gem5root="$(cd "$here/../../.." && pwd)"
BIN="${LVX_TOOLCHAIN_BIN:-$gem5root/../lvx-toolchain/bin}"
GEM5="${GEM5:-$gem5root/build/LVX/gem5.opt}"
RUNCFG="$gem5root/tests/lvx/run_lvx.py"
TRIPS=1000          # must match .equ TRIPS in the fixtures (un-doubled arm)

for f in "$BIN/lvx-mbr-as" "$BIN/lvx-mbr-ld" "$GEM5" "$RUNCFG"; do
    [ -e "$f" ] || { echo "missing: $f"; exit 2; }
done

wd=$(mktemp -d); trap 'rm -rf "$wd"' EXIT
rc=0

# cycles <fixture.s> <extra-defsym...>  -> cycles/trip over the doubled pair
period() {
    local src=$1; shift
    local c=()
    for dbl in "" "--defsym DOUBLE=1"; do
        local o=$wd/$RANDOM
        # shellcheck disable=SC2086
        "$BIN/lvx-mbr-as" --march lvx-2 "$@" $dbl -o "$o.o" "$here/$src" || return 1
        "$BIN/lvx-mbr-ld" -o "$o.elf" "$o.o" || return 1
        LVX_CPU=minor "$GEM5" --outdir="$o.d" "$RUNCFG" "$o.elf" >/dev/null 2>&1 || return 1
        c+=("$(awk '$1=="system.cpu.numCycles"{print $2}' "$o.d/stats.txt")")
    done
    awk -v a="${c[0]}" -v b="${c[1]}" -v t=$TRIPS 'BEGIN{printf "%.3f", (b-a)/t}'
}

assert_period() {
    local what=$1 src=$2 want=$3; shift 3
    local got; got=$(period "$src" "$@") || { echo "FAIL $what: run error"; rc=1; return; }
    if awk -v g="$got" -v w="$want" 'BEGIN{exit !(g>w-0.05 && g<w+0.05)}'; then
        echo "ok   $what: $got cycles/trip (schedule $want)"
    else
        echo "FAIL $what: $got cycles/trip, schedule says $want"
        rc=1
    fi
}

assert_period "resident, 8 bundles x 2 loads" issue_period.s 8 
assert_period "resident, 16 bundles x 1 load" issue_period.s 16 --defsym NOPAIR=1

got=$(period issue_period_stream.s)
echo "note streaming, 9 bundles x (2 loads + addd): $got cycles/trip (schedule 9)"
echo "     147 is the original artefact AND the current default (retirement"
echo "     is off); 70.1 is where executeMaxRetiredMemRefs=31 reaches today,"
echo "     44.3 is historical and predates the retirement gates, ~10 is the"
echo "     DDR3 bandwidth floor.  The rest needs the fixed-latency promise"
echo "     withdrawn so a load with an in-flight consumer can retire too."

exit $rc
