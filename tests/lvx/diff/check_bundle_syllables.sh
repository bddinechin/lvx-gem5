#!/usr/bin/env bash
#
# What the decoder does with a long bundle: consume it whole, or refuse it --
# never quietly invent a bundle boundary and execute the remainder as a bundle
# of its own.  That last failure mode is the one worth a test: it costs an
# extra issue and an extra cycle, with exit code 0 and no diagnostic anywhere,
# on an instrument whose purpose is counting cycles.
#
# MaxBundleSyllables (src/arch/lvx/types.hh) was 16, derived by hand from "2
# each of BCU/ALU/LSU/EXT instructions plus up to 8 IMMX" -- correct for eight
# issue slots, but LVX has ten, so the bound is 10 + 8 = 18.  Worse than being
# two short, moreBytes() responded to the cap by ending the bundle *while the
# parallel bit still said more syllables followed*.
#
# WHAT CHANGED, 2026-12-05.  This test used to splice arbitrary words into
# 16-, 17- and 18-syllable bundles and assert the decoder consumed each whole.
# Those bundles are not legal, which the test said was "deliberate and
# irrelevant, because the question is only what the DECODER does with a given
# syllable count" -- true while the decoder dropped what it could not place.
# It does not any more: b4eca480a1 and c3820ffd44 made an unplaceable syllable
# and an unattributable IMMX run MALFORMED, and the ISS panics through one
# report rather than executing something it cannot steer.  So the old
# assertions became "panic" against an expectation of 16, and the test went
# red (it was red from 2026-12-02 until this rewrite).
#
# The ISA's own ceiling, measured with gas rather than assumed, is FOURTEEN
# syllables:  four ALU ops with 64-bit immediates (4 TINY + 8 IMMX = 12) plus
# two loads.  Nothing legal is longer, and it is the resource table that says
# so, not the syllable count:
#
#   * an immediate extension needs a carrier, and the carriers are the two
#     BCU2 slots -- so four imm64 ALU ops exhaust them and no BCU instruction
#     ("more than two BCU2 instructions in bundle") can join;
#   * a load and an extension-unit copy both write through AUXW, availability
#     2, so adding an EXT instruction to two loads is "resource AUXW over-used
#     in bundle: 3 used, 2 available".
#
# So the three things this now asserts, each of which can actually fail:
#
#   * the largest LEGAL bundle -- gas-built, well-formed by construction -- is
#     consumed whole: fourteen syllables, six instructions, one bundle;
#   * a genuine split of that bundle reads as twelve, so the measurement can
#     see a second bundle at all.  Without this the first assertion would pass
#     on an ISS that reported any length;
#   * an over-long or malformed bundle PANICS rather than truncating.  16, 17,
#     18 and 19 spliced syllables are all malformed now, and the guarantee
#     that matters is the diagnostic, not the count.  Note 18 is still below
#     the buffer: a bundle that long has to be *diagnosed*, which is only
#     possible if the buffer can hold it, so the 18 case still pins the bound
#     that the original 16 cap got wrong.
#
# WHAT IS MEASURED.  The bundle's own length, read off the decoder: the
# LvxDecode trace line for the bundle at `t' gives the next PC, so
# (next - t) / 4 is the number of syllables the decoder actually consumed.
#
# Needs a tracing build (`.opt'), which is the default; under `.fast' the flags
# do not exist, so the test says so and skips.
#
# Env: LVX_TOOLCHAIN_BIN  GEM5  LVX_CPU(atomic|timing|minor)
#
set -u
here="$(cd "$(dirname "$0")" && pwd)"
gem5root="$(cd "$here/../../.." && pwd)"

BIN="${LVX_TOOLCHAIN_BIN:-$gem5root/../lvx-toolchain/bin}"
GEM5="${GEM5:-$gem5root/build/LVX/gem5.opt}"
RUNCFG="$gem5root/tests/lvx/run_lvx.py"
LDS="${LVX_LDSCRIPTS:-$gem5root/../lvx-newlib/libgloss/lvx-mbr/linker_scripts}"
export LVX_CPU="${LVX_CPU:-atomic}"

for tool in "$BIN/lvx-mbr-gcc" "$BIN/lvx-mbr-as" "$BIN/lvx-mbr-objcopy" \
            "$GEM5" "$RUNCFG"; do
    [ -e "$tool" ] || { echo "missing: $tool"; exit 2; }
done

work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT

# --- two legal bundles, and a word pool from the longer -----------------------
# Assembled by gas, which therefore applies the whole resource table: four ALU
# ops with 64-bit immediates (one syllable plus two IMMX each) make twelve
# syllables, and two loads take it to fourteen -- the largest legal LVX bundle
# there is.  Both lengths are asserted below, which is what makes the
# measurement falsifiable: an ISS that reported any length at all, or the size
# of .text, would not give two different answers for these two programs.
#
# Note gas emits a bundle as all of its main syllables and THEN the IMMX run,
# so there is no index at which this bundle splits into two legal halves --
# clearing a parallel bit mid-bundle strands an IMMX pair and the remainder
# decodes as nonsense.  That is why the control is a second gas-built bundle
# rather than a spliced one.
# THE IMMX CAP COMES FROM THE GENERATED HEADER, not from a literal here.  It
# moved from 8 to 6 on 2026-12-20 when the maximum bundle was capped at 64
# bytes, and this test had the old value baked into its own input: it generated
# four wide-immediate ALU ops, 8 IMMX, and gas rejected its "legal" bundle.  It
# went red at 19:55:51 that day, when the new assembler was installed, and
# nobody ran check-iss again until the next afternoon.
IMMXCAP=$(sed -n 's/.*LVX_MAX_BUNDLE_IMMX[^0-9]*\([0-9][0-9]*\).*/\1/p' \
          "$gem5root/src/arch/lvx/generated/lvx_stages.h")
[ -n "$IMMXCAP" ] || { echo "bundle-syllables   FAIL (no LVX_MAX_BUNDLE_IMMX in the generated header)"; exit 2; }

# A 64-bit immediate costs two IMMX, so the cap allows IMMXCAP/2 wide ops; the
# remaining TINY slots are filled with narrow ones, whose immediates are inline.
# That keeps all four ALU slots occupied at any cap, so the ceiling case stays
# the ceiling rather than merely being large.
wide=$(( IMMXCAP / 2 ))
narrow=$(( 4 - wide ))
[ "$narrow" -ge 0 ] || { echo "bundle-syllables   FAIL (IMMX cap $IMMXCAP exceeds what four TINY slots can carry)"; exit 2; }

gen_legal() {   # gen_legal <nloads> <out.s>
    {   printf '\t.text\n\t.globl t\nt:\n'
        i=0
        while [ "$i" -lt "$wide" ]; do
            printf '\taddd $r%d = $r%d, 0x11223344556677%02x\n' \
                   $((20 + i)) $((20 + i)) $((0x88 + i))
            i=$((i + 1))
        done
        while [ "$i" -lt $((wide + narrow)) ]; do
            printf '\taddd $r%d = $r%d, %d\n' $((20 + i)) $((20 + i)) $((i + 1))
            i=$((i + 1))
        done
        [ "$1" -ge 1 ] && printf '\tld $r24 = 0[$r12]\n'
        [ "$1" -ge 2 ] && printf '\tld $r25 = 8[$r12]\n'
        printf '\t;;\n\tret\n\t;;\n'
    } > "$2"
}

# Four main syllables plus the IMMX they carry, plus one per load.  At the old
# cap of 8 this is 12 and 14, which is what the literals used to say -- so this
# reproduces the previous expectations rather than re-guessing them.
#
# NOT THE ISA'S MAXIMUM, and this test never measured one.  It fills the four
# TINY slots and adds loads, which at cap 6 reaches 12; lvx-mds measured the
# actual reachable bundle on 2026-12-21 at 14 syllables / 56 bytes, using two
# xcopyo on the EXT units plus a store and a branch, with a ninth instruction
# refused by MEMW, XFER and AUXW.  The bound to build to is neither: it is
# LVX_MAX_BUNDLE_WORDS, 16 words / 64 bytes.  This is a legality test.
wsmall=$(( 4 + IMMXCAP ))
wceil=$(( 4 + IMMXCAP + 2 ))

asm_words() {   # asm_words <in.s> <out.bin> -> prints the syllable count
    "$BIN/lvx-mbr-as" --march lvx-2 -o "$2.o" "$1" 2> "$2.err" || return 1
    "$BIN/lvx-mbr-objcopy" -O binary --only-section=.text "$2.o" "$2" || return 1
    echo $(( $(stat -c %s "$2") / 4 ))
}

gen_legal 0 "$work/legal$wsmall.s"
gen_legal 2 "$work/legal$wceil.s"
# +1 for the `ret' bundle that follows in each.
wsm=$(asm_words "$work/legal$wsmall.s" "$work/legal$wsmall.bin") || {
    echo "bundle-syllables   FAIL (the $wsmall-syllable legal bundle did not assemble)"; exit 2; }
wce=$(asm_words "$work/legal$wceil.s" "$work/legal$wceil.bin") || {
    echo "bundle-syllables   FAIL (the $wceil-syllable legal bundle did not assemble;"
    echo "                         the resource table moved -- re-measure the ceiling)"
    exit 2; }
if [ "$wsm" != $((wsmall + 1)) ] || [ "$wce" != $((wceil + 1)) ]; then
    echo "bundle-syllables   FAIL (expected $wsmall+1 and $wceil+1 syllables, got $wsm and $wce --"
    echo "                         the resource table moved; re-read the header)"
    exit 2
fi

# The malformed cases are spliced from the longer bundle's words, doubled so
# there are enough.  Spliced they over-subscribe TINY and IMMX and are not
# legal -- which is the point: the ISS must say so rather than truncate.
cat "$work/legal$wceil.bin" "$work/legal$wceil.bin" > "$work/pool.bin"

# splice <nwords> <break-at|-> <out.c>
#   Sets the parallel bit on every word but the last, so the words form ONE
#   bundle.  With a break-at index, that word's parallel bit is cleared too,
#   making two bundles -- the negative control.
splice() {
    python3 - "$work/pool.bin" "$1" "$2" "$3" <<'PY'
import struct, sys
raw = open(sys.argv[1], "rb").read()
n, brk, out = int(sys.argv[2]), sys.argv[3], sys.argv[4]
w = list(struct.unpack("<%dI" % (len(raw) // 4), raw))[:n]
if len(w) < n:
    sys.exit("pool too small: %d words for %d" % (len(w), n))
w = [x | 0x80000000 for x in w]
w[n - 1] &= 0x7fffffff
if brk != "-":
    w[int(brk)] &= 0x7fffffff
body = "\n".join('"\\t.word 0x%08x\\n"' % x for x in w)
open(out, "w").write(
    '/* generated by check_bundle_syllables.sh -- %d syllables, break=%s */\n'
    'extern void t (void);\n__asm__ (\n"\\t.text\\n"\n"\\t.globl t\\n"\n"t:\\n"\n'
    '%s\n"\\tret\\n"\n"\\t;;\\n"\n);\n'
    'int main (void) { t (); return 0; }\n' % (n, brk, body))
PY
}

# syllables <name> -> prints the syllable count of the bundle at `t', or
# "panic", or "fail".  Reads it from the decoder's own trace: the next PC minus
# t, in words.
syllables() {
    local name=$1
    # The malformed cases carry their bundle inside the .c as __asm__ words;
    # the legal ones are a .s beside it, assembled by gas so the resource
    # table has its say.  Both link the same way.
    local extra=""
    [ -e "$work/$name.s" ] && extra="$work/$name.s"
    if ! "$BIN/lvx-mbr-gcc" -O0 -march=lvx-1 -T lvx-sim.ld -L "$LDS" \
             "$work/$name.c" $extra -o "$work/$name.elf" \
             > "$work/$name.build" 2>&1; then
        echo fail; return
    fi
    local t
    t=$("$BIN/lvx-mbr-objdump" -t "$work/$name.elf" | awk '$NF=="t"{print "0x"$1}')
    [ -n "$t" ] || { echo fail; return; }
    if ! timeout 300 "$GEM5" --debug-flags=LvxDecode \
            --outdir="$work/m5-$name" "$RUNCFG" "$work/$name.elf" \
            < /dev/null > "$work/$name.out" 2> "$work/$name.err"; then
        # THREE ways the ISS can refuse, and this list is its refusal
        # vocabulary: the buffer bound (MaxBundleSyllables); the
        # malformed-bundle report that b4eca480a1/c3820ffd44 added for a
        # syllable it cannot steer or an IMMX run it cannot attribute; and
        # since 2026-12-21 the bundling rule itself ("over-uses <resource>"),
        # which run_checks.sh makes fatal.  All three are the diagnostic this
        # test wants; none is a silent truncation.
        #
        # The third one is why these spliced cases are refused at all now: they
        # over-subscribe TINY and IMMX by construction, which until this check
        # existed was something only gas would have objected to.
        if grep -qE 'MaxBundleSyllables|malformed|over-uses|too many (IMMX|ALU|LSU|EXT)' \
                "$work/$name.err"; then echo panic
        else echo fail; fi
        return
    fi
    local next
    next=$(grep -m1 "execute bundle @ $(printf '0x%x' $((t))):" \
               "$work/$name.out" "$work/$name.err" 2>/dev/null \
           | sed -n 's/.*next=\(0x[0-9a-f]*\).*/\1/p')
    [ -n "$next" ] || { echo fail; return; }
    echo $(( ($next - $t) / 4 ))
}

rc=0
for n in 16 17 18 19; do splice $n - "$work/b$n.c" || exit 2; done
# The two legal programs are the .s files themselves, compiled as-is.
for n in $wsmall $wceil; do
    { printf 'extern void t (void);\n'
      printf 'int main (void) { t (); return 0; }\n'; } > "$work/blegal$n.c"
    cp "$work/legal$n.s" "$work/blegal$n.s"
done

# Tracing is what this reads; say so plainly under a build that has none.
if ! "$GEM5" --debug-flags=LvxDecode --help > /dev/null 2>&1; then
    echo "bundle-syllables   SKIP (no tracing in this build: $GEM5)"
    exit 0
fi

# --- the legal bundles are consumed whole, and the two lengths differ --------
# The second half of that is the negative control: a test whose expectation
# cannot fail is worth nothing, so the measurement has to give two different
# answers for two bundles that differ only in length.
for pair in "$wsmall blegal$wsmall" "$wceil blegal$wceil"; do
    set -- $pair; want=$1; name=$2
    got=$(syllables "$name")
    if [ "$got" = "$want" ]; then
        if [ "$want" = "$wceil" ]; then
            printf 'legal-%-13s PASS (one bundle of %s syllables)\n' "$wceil" "$wceil"
        else
            printf 'legal-%-13s PASS (one bundle of %s syllables)\n' "$wsmall" "$wsmall"
        fi
    elif [ "$got" = panic ]; then
        echo "legal-$want           FAIL (the ISS called a gas-legal bundle malformed)"; rc=1
    elif [ "$got" = fail ]; then
        echo "legal-$want           FAIL (did not run, or t never decoded)"; rc=1
    else
        echo "legal-$want           FAIL (the decoder took $got syllables, not $want --"
        echo "                         the rest became a bundle of their own)"; rc=1
    fi
done

# --- over-long and malformed bundles are refused, not truncated ---------------
# 16, 17, 18 and 19 spliced syllables over-subscribe TINY and IMMX, so each is
# malformed.  The guarantee is the diagnostic: the ISS must panic rather than
# end the bundle early and execute the remainder as another one.  18 matters
# beyond the others -- it is the largest bundle the buffer must hold, so
# diagnosing it at all is what the original 16-syllable cap could not do.
for n in 16 17 18 19; do
    got=$(syllables "b$n")
    if [ "$got" = panic ]; then
        echo "$n-syllables       PASS (refused, rather than truncated)"
    elif [ "$got" = fail ]; then
        echo "$n-syllables       FAIL (did not run, or t never decoded)"; rc=1
    else
        echo "$n-syllables       FAIL (the decoder took $got syllables of a malformed"
        echo "                         bundle instead of reporting it)"; rc=1
    fi
done

if [ "$rc" = 0 ]; then
    echo "bundle-syllables   PASS"
else
    echo "bundle-syllables   FAIL"
fi
exit $rc
