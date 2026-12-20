#!/usr/bin/env bash
#
# Interrupt acceptance: a pending, enabled machine interrupt traps to mtvec
# with mcause's interrupt bit set.
#
# Gate B's third test.  What it covers end to end: the interrupt pins, mie
# gating, mstatus.MIE, PRV as real state, Event: interrupt -- which differs
# from trap entry in four ways ADR 0010 forces (mepc is the NEXT bundle's PC,
# mcause sets bit 63, mtval is 0, $mlvxtsp is not written) -- and delivery as
# a Fault, so it works on both CPU models.
#
# TWO THINGS THAT DO NOT WORK THE OBVIOUS WAY, both recorded because each cost
# a build to find:
#
#   - gem5 never polls an interrupt controller in SE mode.
#     BaseCPU::checkInterrupts is `FullSystem && interrupts[tid]->
#     checkInterrupts()', so LvxISA::Interrupts cannot deliver here whatever
#     drives its pins.  The ISS asks ISA::pendingInterrupt itself at the head
#     micro-op of each bundle, which is also exactly "between bundles", so mepc
#     is the bundle that has not run and no undo is needed.  Interrupts keeps
#     the same decision for the day this port runs full-system.
#   - the pins are therefore a parameter of LvxISA, not of LvxInterrupts.
#     Nothing in SE mode drives them: no CLINT, and mtime is platform rather
#     than core (ADR 0011).
#
# DISCRIMINATION, checked rather than assumed: with no pin raised this reports
# exit 1, and with MSI raised while mie enables only MTI it also reports 1, so
# the mie gating is doing work rather than the test passing on any pin.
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
"$BIN/lvx-mbr-as" -march lvx-2 "$here/interrupt.s" -o "$work/i.o" || exit 2
"$BIN/lvx-mbr-ld" -e _start -Ttext=0x10000 -nostdlib "$work/i.o" -o "$work/i.elf" || exit 2

names=(. "the interrupt was never taken: the spin ran to its limit" \
         "taken, but mcause's interrupt bit was clear" \
         "taken, but the cause code was not 7 (machine timer)")

run() { LVX_CPU="$1" LVX_POST_PINS="$2" LVX_POST_TICK="$3" timeout 120 \
          "$GEM5" --outdir="$work/m5-$1-$2" "$RUNCFG" "$work/i.elf" 2>&1 \
        | sed -n 's/.*code=\([0-9]*\).*/\1/p' | head -1; }

rc=0
for cpu in atomic minor; do
    code="$(run "$cpu" 0x80 50000)"
    if [ "${code:-x}" = 0 ]; then
        printf '%-44s PASS\n' "$cpu: MTI taken, interrupt bit and cause 7"
    else
        printf '%-44s FAIL (exit %s: %s)\n' "$cpu: interrupt acceptance" \
            "${code:-<none>}" "${names[${code:-0}]:-unknown}"
        rc=1
    fi
done

# The gating must do work: no pin, and the wrong pin, must both NOT trap.
for case in "0 0:no pin raised" "0x8 50000:MSI raised while mie enables only MTI"; do
    spec="${case%%:*}"; what="${case#*:}"
    set -- $spec
    code="$(run atomic "$1" "$2")"
    if [ "${code:-x}" = 1 ]; then
        printf '%-44s PASS\n' "atomic: $what"
    else
        printf '%-44s FAIL (exit %s, expected 1)\n' "atomic: $what" "${code:-<none>}"
        rc=1
    fi
done

[ $rc -eq 0 ] && echo "check_interrupt: PASS" || echo "check_interrupt: FAIL"
exit $rc
