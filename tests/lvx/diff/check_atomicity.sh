#!/usr/bin/env bash
#
# Bundle atomicity: a THROW discards the bundle's pending writes.
#
# ADR 0010: no architectural write of a bundle takes effect until every fault
# condition in that bundle has been determined.  The test is the ADR's own
# example -- an increment paired in ONE bundle with a misaligned atomic.  If
# writes applied as they were computed, the increment would survive the trap,
# and a handler returning to mepc would re-execute the bundle and add twice.
#
# Writes apply immediately in this port, so atomicity is achieved by UNDOING
# rather than by deferring: BundleWriteLog records each register's pre-bundle
# value and the throw path restores them.  That choice keeps the behaviour code
# untouched, which is the same argument the operand snapshot was chosen on.
#
# Memory needs no undo, and that is architectural rather than a gap: MEMW
# ("memory write or memory read-modify-write", availability 1) admits at most
# one memory writer per bundle, so a bundle holding a faulting atomic holds no
# store, and the atomic's alignment check is emitted ahead of its access.
#
# It asserts the FULL round trip, which is the whole of the ADR's claim: the
# handler sees the increment undone, repairs the alignment, returns with rfe,
# and the re-executed bundle increments exactly once.  Asserting only the
# rollback would be half of it -- and that weaker form PASSED while mepc was
# recording the syllable PC instead of the bundle's, so rfe resumed mid-bundle
# and the bundle never re-executed at all.
#
# MUTATION-VERIFIED: with the GPR rollback removed from rollbackBundle this
# reports exit 4 rather than passing, so it fails for the reason it exists.
#
# Env: LVX_TOOLCHAIN_BIN  GEM5
#
set -u
here="$(cd "$(dirname "$0")" && pwd)"
gem5root="$(cd "$here/../../.." && pwd)"

BIN="${LVX_TOOLCHAIN_BIN:-$gem5root/../lvx-toolchain/bin}"
GEM5="${GEM5:-$gem5root/build/LVX/gem5.opt}"
RUNCFG="$gem5root/tests/lvx/run_lvx.py"

for f in "$BIN/lvx-mbr-as" "$BIN/lvx-mbr-ld" "$GEM5" "$RUNCFG"; do
    [ -e "$f" ] || { echo "missing: $f"; exit 2; }
done

work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
"$BIN/lvx-mbr-as" -march lvx-2 "$here/atomicity.s" -o "$work/a.o" || exit 2
"$BIN/lvx-mbr-ld" -e _start -Ttext=0x10000 -nostdlib "$work/a.o" -o "$work/a.elf" || exit 2

names=(. "the trap never fired: the misaligned atomic did not throw" \
         "the write survived the trap: the bundle was NOT atomic" \
         "the bundle did not re-execute after rfe" \
         "the handler saw a non-zero \$r1: no rollback happened")

rc=0
for cpu in atomic minor; do
    out="$(LVX_CPU="$cpu" timeout 120 "$GEM5" --outdir="$work/m5-$cpu" \
            "$RUNCFG" "$work/a.elf" 2>&1)"
    code="$(printf '%s' "$out" | sed -n 's/.*code=\([0-9]*\).*/\1/p' | head -1)"
    if [ "${code:-x}" = 0 ]; then
        printf '%-44s PASS\n' "$cpu: bundle rolled back on the throw"
    else
        printf '%-44s FAIL (exit %s: %s)\n' "$cpu: bundle atomicity" \
            "${code:-<none>}" "${names[${code:-0}]:-unknown}"
        rc=1
    fi
done

[ $rc -eq 0 ] && echo "check_atomicity: PASS" || echo "check_atomicity: FAIL"
exit $rc
