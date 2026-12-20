#!/usr/bin/env bash
#
# Sdtrig data trigger: a watched address traps on the access touching it.
#
# The other half of ADR 0011's uniform eight -- any of the same comparators can
# watch a DATA address, which is the argument for eight uniform triggers over
# the inherited 4 breakpoints + 4 watchpoints.
#
# Two things it pins beyond "a watchpoint fires", each mutation-checked:
#
#  - THE ACCESS IS NOT PERFORMED.  The check runs before the store -- Sdtrig's
#    "before" timing, and the only one implemented.  It has to be: a trap
#    discards the bundle's PENDING writes and a store already in memory is not
#    among them, memory having no undo.  The handler reads the watched word back
#    and requires it unchanged.
#  - THE ADDRESS RANGE.  tdata2 names one address; the store covers eight bytes.
#    The test watches target+4 and stores to target, so a base-address
#    comparison misses it: mutating the match to `t.tdata2 == addr' makes this
#    report exit 1 rather than passing.
#
# Env: LVX_TOOLCHAIN_BIN  GEM5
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
"$BIN/lvx-mbr-as" -march lvx-2 "$here/watchpoint.s" -o "$work/w.o" || exit 2
"$BIN/lvx-mbr-ld" -e _start -Ttext=0x10000 -nostdlib "$work/w.o" -o "$work/w.elf" || exit 2

names=(. "the watchpoint never fired: the store completed" \
         "it fired, but the store had already been performed" \
         "it fired, but mtval did not name the accessed address")

rc=0
for cpu in atomic minor; do
    out="$(LVX_CPU="$cpu" timeout 120 "$GEM5" --outdir="$work/m5-$cpu" \
            "$RUNCFG" "$work/w.elf" 2>&1)"
    code="$(printf '%s' "$out" | sed -n 's/.*code=\([0-9]*\).*/\1/p' | head -1)"
    if [ "${code:-x}" = 0 ]; then
        printf '%-44s PASS\n' "$cpu: trapped before the store, mtval right"
    else
        printf '%-44s FAIL (exit %s: %s)\n' "$cpu: data watchpoint" \
            "${code:-<none>}" "${names[${code:-0}]:-unknown}"
        rc=1
    fi
done

[ $rc -eq 0 ] && echo "check_watchpoint: PASS" || echo "check_watchpoint: FAIL"
exit $rc
