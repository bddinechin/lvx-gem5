#!/usr/bin/env bash
#
# Sdtrig execute trigger: arming one makes a bundle trap to mtvec.
#
# The first architectural trap this ISS can take, and the one the privileged
# hand-off note says to write before any other -- for a reason, not an
# ordering preference.  Writes apply immediately in this port (commitRegFiles
# is a no-op by design), so a trap raised part way through a bundle leaves
# earlier syllables' writes standing, which ADR 0010's bundle atomicity
# forbids: a handler returning to mepc re-executes the bundle and
# `add $r1 = $r1, 1' adds twice.  An EXECUTE trigger fires on the ADDRESS,
# before any syllable has run, so it needs no write buffer.
#
# What it covers end to end:
#   - tselect/tdata1/tdata2 windowing onto a bank of eight triggers
#   - tdata1's WARL keeping TYPE legal and ACTION 0
#   - mtvec's WARL, which every handler installation goes through
#   - an armed mcontrol6 execute trigger matching one address and not its
#     neighbours
#   - Event: trap -- the description's own trap entry, compiled -- recording
#     mepc as the bundle that did NOT execute, and mcause 3
#   - delivery as a gem5 Fault, which is why this runs on BOTH CPU models.
#     The first implementation raised the trap from ISA::fetchRedirect and
#     passed on neither: the atomic CPU never calls it, and Minor's caller is
#     the hardware-loop redirect specialised with loop-buffer capture and
#     replay.  Running both models is what catches that class of mistake.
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
"$BIN/lvx-mbr-as" -march lvx-2 "$here/trigger.s" -o "$work/t.o" || exit 2
"$BIN/lvx-mbr-ld" -e _start -Ttext=0x10000 -nostdlib "$work/t.o" -o "$work/t.elf" || exit 2

names=(. "the trigger never fired: .target executed" \
         "the handler ran but mcause was not 3 (breakpoint)" \
         "the handler ran but mepc was not .target")

rc=0
for cpu in atomic minor; do
    out="$(LVX_CPU="$cpu" timeout 120 "$GEM5" --outdir="$work/m5-$cpu" \
            "$RUNCFG" "$work/t.elf" 2>&1)"
    code="$(printf '%s' "$out" | sed -n 's/.*code=\([0-9]*\).*/\1/p' | head -1)"
    if [ "${code:-x}" = 0 ]; then
        printf '%-44s PASS\n' "$cpu: trap taken, mepc and mcause right"
    else
        printf '%-44s FAIL (exit %s: %s)\n' "$cpu: execute trigger" \
            "${code:-<none>}" "${names[${code:-0}]:-unknown}"
        rc=1
    fi
done

[ $rc -eq 0 ] && echo "check_trigger: PASS" || echo "check_trigger: FAIL"
exit $rc
