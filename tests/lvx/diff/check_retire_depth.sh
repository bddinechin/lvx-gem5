#!/usr/bin/env bash
#
# The ISS answer must not depend on executeMaxRetiredMemRefs.
#
# Retirement depth is a MICRO-ARCHITECTURAL knob: it lets Execute commit a
# load ahead of its response so the pipeline need not stall on it.  It may
# change cycle counts.  It must not change the result, and for a while it did
# -- silently, on vectorized floating point, while every gate here passed.
#
# Why no existing gate caught it.  The check_*.sh beside this one are
# hand-written assembly and validation/'s programs are scalar, so neither can
# produce the line-crossing 32-byte vector load the defect needed; and the
# differential matrix (run_diff.sh) builds at -O0/-O1/-O2/-Os, with no -O3
# cell, so no fixture in c/ can reach an -O3-only code path.  c/vecreuse.c was
# added for the shape and, checked rather than assumed, does not reproduce it.
# Hence a check that builds its own fixture at real -O3 and links it hosted.
#
# The oracle is this host's gcc, not a constant: a hardcoded hash would go
# stale the first time the fixture or the initialisation changed, and would
# then assert yesterday's answer.  Depth 0 is included as its own arm so that
# "every depth agrees" cannot be satisfied by every depth being equally wrong.
#
# Expected to FAIL before lvx-gem5 8681d0ff2e and pass after:
#   depth 0  8044339458831945603   depth 2  5518399645686012355
#   depth 1  8044339458831945603   depth 4  1408282033664352707
# (at NL=400; the wrong values differ with NL, the right one does not.)
#
# Env: LVX_TOOLCHAIN_BIN  GEM5  HOSTCC
#
set -u
here="$(cd "$(dirname "$0")" && pwd)"
gem5root="$(cd "$here/../../.." && pwd)"

BIN="${LVX_TOOLCHAIN_BIN:-$gem5root/../lvx-toolchain/bin}"
GEM5="${GEM5:-$gem5root/build/gem5-lvx-2.opt}"
RUNCFG="$gem5root/tests/lvx/run_lvx.py"
HOSTCC="${HOSTCC:-gcc}"
LDS="$BIN/../lvx-mbr/lib/lvx-sim.ld"

# The vectorized kernel is lvx-2; on an lvx-1 binary the loop is scalar, the
# access is not split, and the check would pass by not reaching the feature.
CORE="-march=lvx-2"

for f in "$BIN/lvx-mbr-gcc" "$GEM5" "$RUNCFG" "$LDS" \
         "$here/retire_depth.c" "$here/retire_depth_sink.c"; do
    [ -e "$f" ] || { echo "missing: $f"; exit 2; }
done
command -v "$HOSTCC" >/dev/null || { echo "missing host compiler: $HOSTCC"; exit 2; }

work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
rc=0

hash_of() { grep -o 'hash=[0-9]*' | head -1 | cut -d= -f2; }

# The oracle.
"$HOSTCC" -O2 "$here/retire_depth.c" "$here/retire_depth_sink.c" \
    -o "$work/native" || { echo "host build failed"; exit 2; }
want="$("$work/native" | hash_of)"
[ -n "$want" ] || { echo "host run produced no hash"; exit 2; }
printf '%-46s %s\n' "oracle ($HOSTCC)" "$want"

"$BIN/lvx-mbr-gcc" -O3 $CORE -T "$LDS" \
    "$here/retire_depth.c" "$here/retire_depth_sink.c" -o "$work/t.elf" \
    || { echo "LVX build failed"; exit 2; }

# 0 is the default (feature off); 1 is the shallowest that retires anything;
# 2 is where the abort window first opened; 8 is deep enough that several
# loads are outstanding at once.
for depth in 0 1 2 4 8; do
    got="$(LVX_CPU=minor \
           LVX_MINOR_PARAMS="executeMaxRetiredMemRefs=$depth" \
           "$GEM5" --outdir="$work/m$depth" "$RUNCFG" "$work/t.elf" \
           2>/dev/null | hash_of)"
    if [ "$got" = "$want" ]; then
        printf '%-46s PASS (%s)\n' "retire depth $depth" "$got"
    else
        printf '%-46s FAIL (got %s, want %s)\n' \
            "retire depth $depth" "${got:-<none>}" "$want"
        rc=1
    fi
done

exit $rc
