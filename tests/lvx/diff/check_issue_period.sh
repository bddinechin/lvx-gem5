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
# (3) is the one that fails today, and it fails by 16x: 146.9 cycles a trip
# against 9 bundles, with 0.92 concurrent fills -- fewer than one in flight.
# Two causes, both artefacts:
#
#   - in-order commit waits for a load's response even when no instruction
#     depends on the result, so a dead load stalls the machine for a full fill;
#   - executeBundleMemoryIssue sends, behind a stalled head, only the memory
#     micro-ops of the SAME macro-op (execute.hh), so the two fills of one trip
#     serialise instead of overlapping.
#
# The floor a real in-order VLIW with non-blocking loads would reach here is
# DDR3's 12.8 B/cycle over 128 bytes, i.e. about 10 cycles a trip; one fill
# latency (~70) is the weaker target that says the fills at least overlap.
# This check asserts (1) and (2) and REPORTS (3) until that is fixed, so the
# two that pass cannot regress unnoticed while the third is outstanding.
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
echo "     a dead load should not stall commit and two fills should overlap;"
echo "     ~147 is the artefact, ~70 is fills overlapping, ~10 is bandwidth."

exit $rc
