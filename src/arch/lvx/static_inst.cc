/*
 * LVX ISA support for gem5 — LvxStaticInst (Layer C) implementation.
 * SPDX-License-Identifier: BSD-3-Clause
 */
#include "arch/lvx/bundle_resources.hh"
#include "arch/lvx/static_inst.hh"

#include <algorithm>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <vector>

#include <type_traits>

#include "arch/lvx/behavior_iface.hh"
#include "arch/lvx/generated/lvx_enums.h"
#include "arch/lvx/faults.hh"
#include "arch/lvx/isa.hh"
#include "arch/lvx/generated/lvx_stages.h"
#include "arch/lvx/operands.hh"
#include "arch/lvx/pcstate.hh"
#include "arch/lvx/reg_operands.hh"
#include "arch/lvx/regs/int.hh"
#include "arch/lvx/regs/misc.hh"
#include "arch/lvx/regs/vec.hh"
#include "arch/lvx/shim.hh"
#include "base/logging.hh"
#include "base/trace.hh"
#include "cpu/exec_context.hh"
#include "cpu/thread_context.hh"
#include "debug/LvxBundle.hh"
#include "debug/LvxDecode.hh"

namespace gem5
{
namespace LvxISA
{

namespace
{

// Syllable fields. Steering is bits 1..0 and the IMMX tag bits 30..29 (see the
// accessors below); on a main syllable 30..29 is the LSU/ALU/EXT primary opcode
// field. The parallel bit (bit 31) is 1 while more syllables follow in the bundle.
//
// NOTE: the steering values are those of the real encoding / binutils
// disassembler (0=BCU, 1=LSU, 2=ALU, 3=EXT). ALU and EXT were swapped in the
// description on 2026-12-13 -- ALU was 3 and EXT 2 -- so an ISS built from an
// older lvx-opc.c/Decode.c steers every ALU and EXT instruction to the wrong
// unit, silently: the decode tables and this enum must move together.
enum Steering { Steer_BCU = 0, Steer_LSU = 1, Steer_ALU = 2, Steer_EXT = 3 };

// Issue slots, in bundle dispatch / binary order.
//
// The two auxiliary ALUs sit between the main ALUs and the LSUs: since the IMMX
// regrouping the third and fourth TINY slots are AUX0 and AUX1 rather than the
// two LSUs, and EXT is two slots rather than four.
//
// This order is the one everything else derives from.  `activate' -- the eight
// bits a GUARD or MASK prefix names its units with -- numbers slots from here,
// bit b being EXU_ALU0 + b, and being eight bits wide is exactly why there are
// eight predicable slots and so why EXT narrowed from four to two.  The IMMX
// tag groups the same order in pairs: tag t names the pair starting at
// EXU_ALU0 + 2*t, so ALU is tag 0, AUX 1, LSU 2 and EXT 3.
enum Exu
{
    EXU_BCU0, EXU_BCU1, EXU_ALU0, EXU_ALU1, EXU_AUX0, EXU_AUX1,
    EXU_LSU0, EXU_LSU1, EXU_EXT0, EXU_EXT1, EXU__
};

// The predicable slots: every slot but the two BCUs, which no prefix can name.
// `activate' is eight bits wide and bit b is EXU_ALU0 + b, so this is both the
// mask's width and the number of slots a GUARD or MASK can reach -- the same
// eight BundlePredication::MaxUnits sizes its arrays by, asserted below.
inline constexpr unsigned NumPredicableSlots = EXU__ - EXU_ALU0;

// The EXT pair, named rather than written as a 2 at its use below.
inline constexpr unsigned NumExtSlots = EXU_EXT1 - EXU_EXT0 + 1;

// ADR 0009 retired the per-slot extension-capacity rule, and nothing replaced it.
// immxCapacity read, from a main syllable alone, whether an instruction could
// take two extensions; immxAdmissible said which counts a capacity admits ({0},
// {0,1} or {0,2}, never {0,1,2}, which is what made a tagged run of r
// resolvable); immxDecodes put each candidate split to the generated decoders,
// because a capacity read off the main syllable cannot always settle it -- 142
// of the 151 extension-bearing Formats are bit-identical to their unextended
// base; and immxNoExtendTable, generated into immx_capacity.inc by
// BE/GEM5/BIN/immx-capacity.pl, supplied capacity 0, the one case the bits could
// not give.  The whole stack existed to answer "how many extensions does this
// main syllable own" before there was an Opcode to ask.  Ownership is adjacency
// now, so the answer is how many extension syllables follow it, and the
// generator went with the code (lvx-mds).

// This enum and types.hh's MaxBundleIssue are the same ten issue slots counted
// twice.  MaxBundleSyllables is derived from that count, so letting them drift
// is how a bundle-size bound goes stale -- which is exactly what happened to
// the 16 that MaxBundleSyllables used to be.
static_assert(EXU__ == MaxBundleIssue,
              "the Exu enum and MaxBundleIssue must agree: both are the "
              "LVX issue slots, and the bundle syllable bound derives from it");

// And the predication mask covers exactly the non-BCU slots.  BundlePredication
// sizes its per-unit arrays by MaxUnits and the driver indexes them by
// `exu - EXU_ALU0', so a slot added to one side without the other would either
// read past the arrays or leave the new slot unpredicable with no diagnostic.
static_assert(NumPredicableSlots == BundlePredication::MaxUnits,
              "the predicable slots and BundlePredication::MaxUnits must "
              "agree: both are `activate''s eight bits");

// The architectural register files this port models, against the generated
// register enum.  No back end exports a count for them (lvx_registers.h carries
// LVX_SFR_COUNT alone), so unlike the bundle bounds in types.hh these are still
// written by hand -- and an assert is what is available until BE/GEM5 exports
// GRS and XRS counts the way it exports the bundle ones.
static_assert(Register_lvx_R63 - Register_lvx_R0 + 1 == int_reg::NumRegs,
              "int_reg::NumRegs must be the GRS register count");
static_assert(Register_lvx_A63 - Register_lvx_A0 + 1 == vec_reg::NumRegs,
              "vec_reg::NumRegs must be the XVR register count");

// Steering is the BOTTOM two bits of a syllable and the IMMX tag the two just
// under the parallel bit; they were 30..29 and 28..27 before 2026-12-13.
inline unsigned steering(uint32_t s) { return s & 0x3; }
inline unsigned reserved2(uint32_t s) { return (s >> 29) & 0x3; }
inline bool     parallelBit(uint32_t s) { return (s >> 31) & 0x1; }

// An instruction spans at most MaxInstSyllables words, so its extensions are
// one fewer than that -- written as the difference rather than as a 2, which is
// what the IMMX attribution below also bounds itself by.
inline constexpr unsigned MaxInstImmx = MaxInstSyllables - 1;

// One instruction being assembled from the bundle: its main syllable plus up
// to MaxInstImmx extension syllables, and the bundle index of the main syllable
// (for PC-relative operands, which are based on the instruction's first
// syllable's PC).
struct IssuedInsn
{
    uint32_t opcode = 0;
    uint32_t immx[MaxInstImmx] = {};
    unsigned immxCount = 0;
    unsigned nsyll = 0;      // 0 == slot unused
    unsigned opcodeIndex = 0;
};

} // anonymous namespace

// Split a fetched bundle into its constituent instructions and decode each.
// Mirrors binutils' lvx_1_steer_bundle_insns (opcodes/lvx-dis.c): walk the
// syllables in binary order, assign main syllables to issue slots by steering
// (ALU overflow spills into the AUX slots — the TINY ops), and attach IMMX
// syllables (steering 0, beyond the leading BCU pair) to their target
// instruction by tag; a steering-0 tag-0 syllable right after a lone BCU is
// that branch's offset extension. Instructions are then emitted in issue order.
//
// The tag names a GROUP of two slots, not one slot, so an extension cannot be
// attributed during the walk: it needs both of the group's main syllables and
// the second may not have been seen yet. Each group's run is buffered in
// arrival order and split afterwards.
LvxStaticInst::LvxStaticInst(const ExtMachInst &emi)
    // Placeholder OpClass, and it stays one: a bundle macroop is never issued,
    // so each micro-op sets its own from the latency bucket its syllable's
    // stages give (LvxMicroInst's constructor).  IntAluOp here so the object is
    // well-formed before decode.
    : StaticInst("lvx_bundle", IntAluOp), machInst(emi)
{
    // A bundle is a macroop and its syllables are its micro-ops; gem5 reads
    // this flag rather than calling a virtual, so it has to be set here.
    flags[IsMacroop] = true;
    bundleBytes = emi.nsyll * sizeof(uint32_t);
    _size = bundleBytes;

    // RISC-V (PS.RV) mode: the "bundle" is a single fixed 32-bit instruction
    // with no VLIW steering. Route the word to the riscv decode space and emit
    // exactly one sub-instruction (see decoder.cc moreBytes / ADR-0001).
    if (emi.rv) {
        bundleBytes = sizeof(uint32_t);
        _size = bundleBytes;
        uint32_t words[MaxInstSyllables] = { emi.syllables[0] };
        Opcode op = Decode_Decoding_riscv(words);
        SubInst &si = subInsts[numSubInsts++];
        si.opcode = (unsigned)op;
        si.exu = (unsigned)EXU_ALU0;
        si.byteOffset = 0;
        lvx_decode_operands(si.opcode, words, si.decoded);
        buildMicroOrder();
        return;
    }

    IssuedInsn issued[EXU__];
    unsigned bcuInuse = 0, aluInuse = 0, auxInuse = 0, lsuInuse = 0;
    unsigned extInuse = 0;

    // ADR 0009: an extension belongs to the nearest preceding main syllable, so
    // ownership is a cursor set during the walk, not a tagged run split after it.
    int lastMain = -1;

    auto assign = [&](Exu exu, uint32_t syll, unsigned index) {
        issued[exu].opcode = syll;
        issued[exu].nsyll = 1;
        issued[exu].opcodeIndex = index;
        lastMain = exu;              // owner of any extensions that follow
    };

    // A main syllable past its steering class's slots has nowhere to issue.
    // gas refuses such a bundle, so only hand-made bytes reach here; they
    // used to be dropped without a word -- the instruction simply never ran.
    auto overflow = [&](const char *cls, unsigned slots, unsigned index) {
        if (malformed.empty())
            malformed = csprintf("syllable %u is a main %s syllable past the "
                                 "%u %s slots", index, cls, slots, cls);
    };

    for (unsigned i = 0; i < emi.nsyll; i++) {
        uint32_t syll = emi.syllables[i];
        switch (steering(syll)) {
          case Steer_BCU:
            if (i == 0) {
                assign(EXU_BCU0, syll, i);       // first BCU -> BCU0
                bcuInuse++;
                flags[IsControl] = true;         // a BCU slot may redirect the PC
            } else if (i == 1 && bcuInuse == 1) {
                // Bits 30..29 are 00 on a BCU extension (`reserved2', what the
                // retired tag left) while a BCU1 main has bcucode1 there: CB 01,
                // GOTO 10, CALL 11. CCB is 00 but is Bundling BCU0 and cannot be
                // BCU1, so 00 is unambiguous. NOT decidable from BCU0's own bits
                // -- a base and its `.X' differ only in the parallel bit.
                if (reserved2(syll) == 0) {      // BCU offset extension
                    issued[EXU_BCU0].immx[0] = syll;
                    issued[EXU_BCU0].immxCount = 1;
                    issued[EXU_BCU0].nsyll = 2;
                } else {
                    assign(EXU_BCU1, syll, i);
                    flags[IsControl] = true;
                }
                bcuInuse++;
            } else {                             // an extension, owned by the
                                                 // nearest preceding main
                if (lastMain < 0) {
                    if (malformed.empty())
                        malformed = csprintf("syllable %u is an IMMX with no "
                                             "preceding instruction", i);
                } else if (issued[lastMain].immxCount >= MaxInstImmx) {
                    if (malformed.empty())
                        malformed = csprintf("more than %u IMMX syllables on "
                                             "the instruction in slot %d",
                                             MaxInstImmx, lastMain);
                } else {
                    IssuedInsn &own = issued[lastMain];
                    own.immx[own.immxCount++] = syll;
                    own.nsyll++;
                }
            }
            // IsControl marks a bundle holding a BCU *instruction*, and only
            // that: steering 0 is also how an IMMX extension syllable for an
            // ALU/LSU instruction is tagged, and this used to set the flag for
            // those too -- so any bundle with a wide immediate looked like a
            // branch. It costs correctness nowhere (the PC is whatever the
            // behavior wrote) but it is what the taken-branch penalty and the
            // branch predictor key off, so a bundle that cannot branch must not
            // claim it can.
            break;

          // An ALU-steered instruction past the two main ALUs issues on an
          // auxiliary ALU, not on an LSU: the third and fourth TINY slots are
          // AUX0 and AUX1 since the decoupling.
          case Steer_ALU:                        // ALU spills ALU0,ALU1,AUX0,AUX1
            if (aluInuse == 0)       assign(EXU_ALU0, syll, i), aluInuse++;
            else if (aluInuse == 1)  assign(EXU_ALU1, syll, i), aluInuse++;
            else if (auxInuse == 0)  assign(EXU_AUX0, syll, i), auxInuse++;
            else if (auxInuse == 1)  assign(EXU_AUX1, syll, i), auxInuse++;
            else overflow("ALU", 4, i);
            break;

          case Steer_LSU:
            if (lsuInuse == 0)       assign(EXU_LSU0, syll, i), lsuInuse++;
            else if (lsuInuse == 1)  assign(EXU_LSU1, syll, i), lsuInuse++;
            else overflow("LSU", 2, i);
            break;

          // EXT is two slots since the IMMX regrouping: `activate' has eight
          // bits and ten predicable slots do not fit, and the cut forbids
          // nothing -- every EXT-class opcode reserves MISC or AUXW, both of
          // availability 2, so two was already the ceiling.
          case Steer_EXT:
            if (extInuse < NumExtSlots)
                assign((Exu)(EXU_EXT0 + extInuse), syll, i), extInuse++;
            else overflow("EXT", NumExtSlots, i);
            break;
        }
        if (!parallelBit(syll))
            break;
    }

    // No post-walk attribution: ADR 0009 made ownership adjacency, so each
    // extension was attached to its main during the walk.

    // Emit instructions in issue order; assemble each one's syllable buffer
    // (opcode then its IMMX words) and decode opcode + operands.
    for (int exu = 0; exu < EXU__ && numSubInsts < MaxBundleIssue; exu++) {
        IssuedInsn &ins = issued[exu];
        if (!ins.nsyll)
            continue;
        uint32_t words[MaxInstSyllables] = {};
        unsigned n = 0;
        words[n++] = ins.opcode;
        for (unsigned j = 0; j < ins.immxCount && n < MaxInstSyllables; j++)
            words[n++] = ins.immx[j];

        Opcode op;
        switch (n) {
          case 1:  op = Decode_Decoding_simple(words); break;
          case 2:  op = Decode_Decoding_double(words); break;
          default: op = Decode_Decoding_triple(words); break;
        }

        SubInst &si = subInsts[numSubInsts++];
        si.opcode = (unsigned)op;
        si.exu = (unsigned)exu;
        si.byteOffset = ins.opcodeIndex * sizeof(uint32_t);
        si.nsyll = n;
        lvx_decode_operands(si.opcode, words, si.decoded);
    }

    // THE BUNDLING RULE, which nothing in the ISS applied until now: for every
    // resource, what the bundle's instructions reserve must fit its
    // availability.  Here rather than in the decoder because this is where the
    // per-syllable opcodes exist, and free because this constructor IS the
    // decode-cache miss path -- once per distinct bundle encoding, not per
    // execution.  Warns by default; LVX_STRICT_BUNDLES=1 makes it fatal.
    lvxCheckBundleResources(subInsts, numSubInsts);

    buildMicroOrder();
}

// ---------------------------------------------------------------------------
// Register lists
//
// One instruction's sources and destinations, as gem5 wants them, built from
// the generated lvx_reg_deps table. Two callers want different subsets of a
// bundle -- the head micro-op takes the whole bundle's sources, every micro-op
// takes its own syllable's destinations -- so this is a builder rather than a
// method: `add' is called once per syllable with what is wanted from it.
//
// A GPR operand's index is decoded[slot] - R0; an SFR operand's is
// decoded[slot] - PC; a fixed register carries its number directly.
// XACCESSO's run-time-indexed XVR reads (lvx_2, not in this port yet) are why
// the operand path had to carry the block operand: a bufferNReg source expands
// here into its N aligned XVR RegIds -- the dependency the direct storage path
// used to hide.
namespace
{

// One table entry names one operand, and an operand is one register -- except
// PGR and QGR, which are an aligned GPR *pair* and *quad* (a 128- or 256-bit
// value has no file of its own), and expand into their member GPRs. That
// expansion is the granule the scoreboard tracks: a scalar read of one half of
// a vector result has to see the dependency, and a packed write has to be
// visible to a later scalar read of either register.
template <typename F>
void
forEachReg(const LvxRegOperand &o, const uint64_t *decoded, F &&fn)
{
    if (o.file == LVX_RF_SFR) {
        RegIndex i = o.slot >= 0
            ? (RegIndex)(decoded[o.slot] - Register_lvx_PC) : o.fixed;
        fn(miscRegClass[i]);
        return;
    }
    if (o.file == LVX_RF_PGR || o.file == LVX_RF_QGR) {
        const unsigned n = lvxRegFileTupleSize[o.file];
        const unsigned fileBase = o.file == LVX_RF_PGR
                                ? Register_lvx_P0 : Register_lvx_Q0;
        RegIndex t = o.slot >= 0
            ? (RegIndex)(decoded[o.slot] - fileBase) : o.fixed;
        for (unsigned j = 0; j < n; ++j)
            fn(intRegClass[t * n + j]);
        return;
    }
    RegIndex i = o.slot >= 0
        ? (RegIndex)(decoded[o.slot] - Register_lvx_R0) : o.fixed;
    fn(intRegClass[i]);
}

// This syllable's own result latency, which its destinations are stamped with.
// A load's is not a property of its opcode alone: the `variant' modifier moves
// the loaded operand's write stage, so `ld' returns from the L1 at CR (latency
// 3) while `ld.u'/`ld.us' bypass it and return at SR (latency 15). `lq' and
// `lq.u' are one Opcode with one Behavior, so the description carries this per
// modifier *member* (Modifier.yml's LoadedAt, folded into Opcode@timing);
// BE/GEM5 resolves it to a latency per encoded value, which is what the
// decoded modifier field indexes. Before 2026-10-16 the ISS costed every load
// as an L1 hit -- twelve cycles short on exactly the access software
// pipelining and prefetching exist to cover.
unsigned
syllableLatency(const SubInst &si)
{
    if (si.opcode >= (unsigned)Opcode__NUM)
        return 0;
    const LvxRegDeps &d = lvx_reg_deps[si.opcode];
    if (d.varSlot >= 0) {
        uint64_t v = si.decoded[d.varSlot];
        if (v < d.nVarLat)
            return d.varLat[v];
    }
    return d.lat;
}

struct RegLists
{
    RegId src[MaxBundleSrcRegs];
    // Per-source relative latency. A register read by two instructions of the
    // bundle is one dependency, and the binding constraint is the *earliest*
    // of their read stages -- so the relaxation is the minimum, not the
    // maximum: a register that is some store's value but also somebody's
    // address relaxes by nothing.
    unsigned char srcRel[MaxBundleSrcRegs] = {};
    int nsrc = 0;

    RegId dst[MaxBundleDestRegs];
    // And per destination, the latency of the instruction that writes it.
    // Where two instructions of one bundle write the same register the later
    // write is what a consumer must wait for, so this takes the max.
    unsigned char dstLat[MaxBundleDestRegs] = {};
    int ndst = 0;

    unsigned lat = 0;   // max over the syllables added

    // Dedup: a register read or written by two instructions of the bundle is
    // one dependency, and dropping the duplicate keeps a valid WAW off the
    // list. Overflow panics rather than truncating: a dropped dependency is a
    // missing stall, so the symptom would be a cycle count that is quietly too
    // low. The bounds are the architectural worst case (static_inst.hh), so
    // this is unreachable unless an operand kind grows.
    void
    addSrc(const RegId &r, unsigned char rel)
    {
        for (int i = 0; i < nsrc; ++i)
            if (src[i] == r) {
                if (rel < srcRel[i]) srcRel[i] = rel;
                return;
            }
        panic_if(nsrc >= (int)MaxBundleSrcRegs,
                 "LVX bundle has more than %u source registers",
                 MaxBundleSrcRegs);
        srcRel[nsrc] = rel;
        src[nsrc++] = r;
    }

    void
    addDst(const RegId &r, unsigned char rel)
    {
        for (int i = 0; i < ndst; ++i)
            if (dst[i] == r) {
                if (rel > dstLat[i]) dstLat[i] = rel;
                return;
            }
        panic_if(ndst >= (int)MaxBundleDestRegs,
                 "LVX bundle has more than %u destination registers",
                 MaxBundleDestRegs);
        dstLat[ndst] = rel;
        dst[ndst++] = r;
    }

    void
    add(const SubInst &si, bool wantSrc, bool wantDst)
    {
        if (si.opcode >= (unsigned)Opcode__NUM)
            return;
        const LvxRegDeps &d = lvx_reg_deps[si.opcode];
        const unsigned opLat = syllableLatency(si);
        if (opLat > lat) lat = opLat;

        if (wantSrc) {
            for (unsigned k = 0; k < d.nsrc; ++k) {
                const unsigned char rel = d.src[k].relLat;
                forEachReg(d.src[k], si.decoded,
                           [&](const RegId &r) { addSrc(r, rel); });
            }
        }
        if (wantDst) {
            for (unsigned k = 0; k < d.ndst; ++k)
                forEachReg(d.dst[k], si.decoded,
                           [&](const RegId &r) { addDst(r, opLat); });
        }
    }
};

// Route an instruction to the MinorCPU functional unit whose opLat equals its
// result latency, so a dependent instruction stalls the right number of
// cycles. A result written at pipeline stage S has latency S - RR
// (lvx_stages.h); the distinct write stages are E1..E4, SF, FD, SR, so the
// buckets are exactly those latencies. The OpClasses are latency-bucket
// routing keys matched by LvxFUPool (LvxCPU.py), not semantics -- deliberately
// non-memory while the shim still serves loads and stores functionally inside
// the behaviour. The per-opcode lat already distinguishes e.g. FP16 (E3) from
// FP32/FP64 (E4) FADD/FMUL/FFMA, so no per-class label is needed.
//
// There must be a bucket for every latency the description produces: a lat
// with no exact bucket silently falls into a lower one and is modelled too
// cheap, which is what happened to FD (13) until 2026-10-19 -- the
// FDIV*/FSQRT* family landed in SF's and ran two cycles short. effLat is what
// the FU will actually charge, so the two can no longer disagree unnoticed.
struct FuBucket
{
    OpClass opClass;
    unsigned effLat;
};

FuBucket
bucketFor(unsigned lat)
{
    if (lat >= LVX_STAGE_SR - LVX_STAGE_RR)
        return { IntDivOp,    LVX_STAGE_SR - LVX_STAGE_RR };
    if (lat >= LVX_STAGE_FD - LVX_STAGE_RR)
        return { FloatSqrtOp, LVX_STAGE_FD - LVX_STAGE_RR };
    if (lat >= LVX_STAGE_SF - LVX_STAGE_RR)
        return { FloatDivOp,  LVX_STAGE_SF - LVX_STAGE_RR };
    if (lat >= LVX_STAGE_E4 - LVX_STAGE_RR)
        return { FloatMultOp, LVX_STAGE_E4 - LVX_STAGE_RR };
    if (lat >= LVX_STAGE_E3 - LVX_STAGE_RR)
        return { FloatAddOp,  LVX_STAGE_E3 - LVX_STAGE_RR };
    if (lat >= LVX_STAGE_E2 - LVX_STAGE_RR)
        return { IntMultOp,   LVX_STAGE_E2 - LVX_STAGE_RR };
    return { IntAluOp,        LVX_STAGE_E1 - LVX_STAGE_RR };
}

// Does this syllable modify memory? The atomics count here rather than with
// the loads because their read and their write are one indivisible access: a
// plain load beside one has to observe memory before it, and there is no order
// that also puts the load before a second atomic's read -- which is why a
// bundle holding two accesses to the same address, at least one of them
// atomic, is not a legal bundle. Cache maintenance (LVX_MEM_MAINT) writes no
// data and stays with the readers.
bool
writesMem(unsigned opcode)
{
    if (opcode >= (unsigned)Opcode__NUM)
        return false;
    unsigned m = lvx_reg_deps[opcode].mem;
    return m == LVX_MEM_STORE || m == LVX_MEM_ATOMIC;
}

// Does this syllable hand control to the host -- `scall', or `ecall' in RISC-V
// mode? The SE-mode system call reads and writes guest memory itself (a
// write(2) reads its buffer), so to MinorCPU it is a memory access outside the
// LSQ, exactly as an atomic is. The description has no flag for it, so it is
// read off the mnemonic, through operands.c's generated table.
//
// That table replaced a switch over every Opcode.def row -- one case per
// opcode, each with the same pair of strcmps against its own MNEMONIC -- which
// answered the same question by expanding the table into this function instead
// of indexing it. Null is an opcode the description emits no row for, and
// answers false exactly as that switch's `default' did.
bool
entersHost(unsigned opcode)
{
    if (opcode >= (unsigned)Opcode__NUM)
        return false;
    const char *mn = lvx_opcode_mnemonic[opcode];
    return mn && (std::strcmp(mn, "scall") == 0
                  || std::strcmp(mn, "ecall") == 0);
}

bool isBcuSlot(unsigned exu) { return exu == EXU_BCU0 || exu == EXU_BCU1; }

// Does this syllable transfer control -- i.e. write NPC? Not a question
// `xfer' can answer: it is the *cycle* of the transfer, so its 0 means both
// "transfers in ID" and "does not transfer", and `goto' and `guard' are both
// BCU opcodes with xfer 0. The generator reads this out of the bodies'
// writeToStorage_NPC calls for exactly this caller.
bool
transfersControl(unsigned opcode)
{
    if (opcode >= (unsigned)Opcode__NUM)
        return false;
    return lvx_reg_deps[opcode].ctl != 0;
}

} // anonymous namespace

// The order the bundle's syllables execute in. It is not slot order, and all
// three boundaries are load-bearing.
//
//   1. non-transfer BCU slots first. GUARD is one of them, and the union of
//      the bundle's GUARD predicates has to be known before any syllable it
//      suppresses runs. (A BCU slot is itself never guarded.)
//   2. then the syllables that do not modify memory, the loads among them,
//      before those that do: a bundle's two LSU slots can hold a load and a
//      store to the same address and they issue together, so the load must
//      read what memory held before the bundle. Without this the answer
//      depended on which slot the assembler picked. tests/lvx/diff/memorder.s.
//   3. the control transfer last. Minor squashes younger instructions when a
//      branch is taken, and a micro-op of the same bundle is younger than the
//      branch -- so a transfer anywhere but last would kill the rest of its
//      own bundle. Its own syllable's state is unaffected either way, every
//      register read having happened in the head's snapshot.
void
LvxStaticInst::buildMicroOrder()
{
    unsigned m = 0;
    // group, in order: non-transfer BCU, non-mem-writer, mem-writer, transfer
    for (unsigned g = 0; g < 4; ++g) {
        for (unsigned i = 0; i < numSubInsts; ++i) {
            const unsigned op = subInsts[i].opcode;
            const bool bcu = isBcuSlot(subInsts[i].exu);
            const bool xfer = bcu && transfersControl(op);
            unsigned mine;
            if (xfer)                        mine = 3;
            else if (bcu)                    mine = 0;
            else if (writesMem(op))          mine = 2;
            else                             mine = 1;
            if (mine == g)
                microOrder[m++] = i;
        }
    }
    panic_if(m != numSubInsts,
             "LVX bundle at micro-op ordering: %u of %u syllables placed",
             m, numSubInsts);
}

StaticInstPtr
LvxStaticInst::fetchMicroop(MicroPC upc) const
{
    panic_if(upc >= numSubInsts,
             "LVX bundle has %u micro-ops, asked for %u", numSubInsts, upc);
    // Built on first use rather than in the constructor: a bundle that is
    // decoded and then squashed never pays for them, and the decode cache
    // means a bundle that does run pays once.
    if (!microops[upc])
        microops[upc] = new LvxMicroInst(mnemonic,
            const_cast<LvxStaticInst *>(this), upc);
    return microops[upc];
}

// The macroop itself never executes: both CPU models replace it with
// fetchMicroop before anything runs (BaseSimpleCPU::preExecute,
// Decode::evaluate). Say so loudly rather than quietly doing nothing, since
// the alternative -- a bundle whose syllables never ran -- would look like a
// miscompile.
Fault
LvxStaticInst::execute(ExecContext *xc, trace::InstRecord *traceData) const
{
    panic("LVX bundle at %#x (%u syllable(s), %u instruction(s)): the macroop "
          "was executed directly; gem5 should have fetched its micro-ops "
          "(isMacroop/fetchMicroop)",
          xc->pcState().instAddr(), (unsigned)machInst.nsyll, numSubInsts);
}

// Take the bundle's operand snapshot if this is the head micro-op, check that
// the snapshot in hand is this bundle's, and say whether a GUARD in the bundle
// suppressed this syllable.
//
// The snapshot is the whole of the bundle's parallel read semantics: the head
// micro-op runs *every* syllable's fetch phase, which is every register read
// the bundle makes, into the thread's BundleExec.  Each micro-op then executes
// and commits out of that, so a register written by one syllable is invisible
// to the next -- which is what makes `copyd $r1 = $r2 ; copyd $r2 = $r1' an
// exchange (tests/lvx/diff/parallel.s).
//
// Why a snapshot and not deferred writes: both work, and this one leaves the
// behaviour code exactly as it was. Note that functional correctness does not
// depend on the timing model at all -- gem5 executes at *commit* and commits
// in order, so every older instruction has already written its registers
// before the head micro-op snapshots them, whatever the scoreboard said.
bool
LvxStaticInst::prepareMicro(ExecContext *xc, unsigned mi) const
{
    ThreadContext *tc = xc->tcBase();
    ISA *isa = static_cast<ISA *>(tc->getIsaPtr());
    const Addr base = xc->pcState().instAddr();

    // Decoded without complaint, because the decoder cannot know whether
    // these bytes will run; they are about to.
    panic_if(!malformed.empty(), "LVX bundle at %#x: %s", base, malformed);

    // The head micro-op is what takes a slot; the rest of the bundle runs
    // against the one it took.  Taking this reference before deciding that
    // would hand a starting bundle its PREDECESSOR's context, which is the
    // one failure mode the be.live check below exists to catch.
    BundleExec &be = (mi == 0) ? isa->beginBundleExec() : isa->bundleExec();

    if (mi == 0) {
        const Addr fallThrough = base + bundleBytes;
        be.predication.reset();
        be.writeLog.reset();
        for (unsigned k = 0; k < numSubInsts; k++) {
            be.ctx[k].reset(tc, base + subInsts[k].byteOffset, fallThrough);
            be.ctx[k].predication = &be.predication;
            // GUARD's immediate is a mask of guarded execution units, so a
            // masked instruction has to know which unit it landed on. Bit 0
            // is ALU0, the first unit after the two BCUs, matching what the
            // assembler encodes; a BCU slot gets ~0u, no prefix naming one.
            be.ctx[k].maskUnit = subInsts[k].exu >= EXU_ALU0
                               ? subInsts[k].exu - EXU_ALU0 : ~0u;
            be.ctx[k].bundlePC = base;
            be.ctx[k].syllable = k;
            be.ctx[k].writeLog = &be.writeLog;
        }
        be.base = base;
        be.n = numSubInsts;
        be.live = true;
        be.finished = false;
        DPRINTF(LvxBundle, "LVXS pc=%#x slot=%u retained=%u inuse=%u\n",
                base, isa->currentSlot(), be.retained, isa->retainedCount());
        for (unsigned k = 0; k < numSubInsts; k++)
            runPhase(be.ctx[k], subInsts[k].opcode, BehaviorFetch,
                     subInsts[k].decoded);

        // The bundle trace, once per bundle execution, at the head micro-op:
        // this is the point the bundle is known to run (a trapped bundle
        // re-executes and is traced again, as a fetch unit would refetch it).
        //
        //   LVXB pc=<hex> n=<syllables> w=<syll0>,<syll1>,... s=<exu>:<idx>:<len>:<opcode>,...
        //
        // w lists the bundle's syllables in memory order; each s= entry is one
        // instruction: the issue slot it was steered to (Exu, 0 BCU0 .. 9 EXT1),
        // the index of its main syllable in w, how many syllables it spans
        // (main + extensions), and its Opcode enum value (lvx_enums.h -- the
        // generated SystemVerilog decoders are held to the same numbering).
        // Redirects are implicit in the PC sequence.  The bundle's writes
        // follow on an LVXW line when it commits (finishBundle).
        // Native bundles only -- an RV-mode word is not a bundle.
        if (debug::LvxBundle && !machInst.rv) {
            std::ostringstream ss;
            ss << "LVXB pc=" << std::hex << base << std::dec
               << " n=" << (unsigned)machInst.nsyll << " w=";   // nsyll is 8-bit
            for (unsigned k = 0; k < machInst.nsyll; k++)
                ss << (k ? "," : "") << std::hex << std::setw(8)
                   << std::setfill('0') << machInst.syllables[k] << std::dec;
            ss << " s=";
            for (unsigned k = 0; k < numSubInsts; k++)
                ss << (k ? "," : "") << subInsts[k].exu << ':'
                   << subInsts[k].byteOffset / sizeof(uint32_t) << ':'
                   << subInsts[k].nsyll << ':' << subInsts[k].opcode;
            DPRINTF(LvxBundle, "%s\n", ss.str());
        }
    }

    // The snapshot has to be this bundle's. It cannot not be -- commit is in
    // order and a micro-op sequence is never interleaved -- so this is here to
    // make a future violation a panic instead of a wrong answer, which is the
    // one failure mode of the whole scheme.
    panic_if(!be.live || be.base != base || be.n != numSubInsts,
             "LVX bundle at %#x micro-op %u: operand snapshot is for %#x "
             "(%u syllables, live=%d)", base, mi, be.base, be.n, be.live);

    // A syllable is suppressed when a GUARD in this bundle evaluated false and
    // named that syllable's unit (either GUARD: the bundle keeps the union).
    // Every GUARD has run by now -- buildMicroOrder puts the non-transfer BCU
    // slots first, and a BCU slot is itself never guarded.
    const int bit = (int)subInsts[microOrder[mi]].exu - (int)EXU_ALU0;
    return bit >= 0 && bit < (int)NumPredicableSlots &&
        ((be.predication.suppressMask >> bit) & 1u) != 0;
}

// Run micro-op `mi' of this bundle: its syllable's execute and commit phases
// out of the snapshot, then the bundle-level work if it is the last.
Fault
LvxStaticInst::executeMicro(ExecContext *xc, trace::InstRecord *traceData,
                            unsigned mi) const
{
    ISA *isa = static_cast<ISA *>(xc->tcBase()->getIsaPtr());

    // An armed execute trigger on this bundle's address, tested at the HEAD
    // micro-op and before prepareMicro, so before any syllable of the bundle
    // has read or written anything.
    //
    // That placement is the whole reason an execute trigger is the cheapest
    // trap to implement.  Writes apply immediately in this port
    // (commitRegFiles is a no-op by design), so a trap raised part way through
    // a bundle would leave earlier syllables' writes standing -- which ADR
    // 0010's bundle atomicity forbids, because a handler returning to mepc
    // re-executes the bundle and `add $r1 = $r1, 1' adds twice.  Here nothing
    // has run, so the write buffer is not a prerequisite for this trap.
    if (mi == 0) {
        const Addr pc = xc->pcState().instAddr();

        // A pending interrupt, taken BETWEEN bundles -- which is what this
        // point is: the head micro-op, before any syllable of the bundle has
        // read or written.  So mepc is this bundle's PC, the one that has not
        // run, and no bundle undo is needed.
        //
        // RAISED HERE AND NOT THROUGH BaseInterrupts, which is where it belongs
        // and where it cannot work: BaseCPU::checkInterrupts is
        // `FullSystem && interrupts[tid]->checkInterrupts()', so gem5 never
        // polls an interrupt controller in SE mode whatever drives its pins.
        // LvxISA::Interrupts implements the same decision for the day this port
        // runs full-system; until then the ISS asks for itself.
        // A debugger watchpoint that tripped during the PREVIOUS bundle.
        // Reported here, at the head micro-op before anything of this bundle
        // has run, which is after-timing from the watched access's point of
        // view: the write committed, and gdb resumes at this bundle.  See
        // ISA::PendingWatch for why the debugger's timing is the opposite of
        // the guest trigger's.
        auto &pw = isa->pendingWatch();
        if (pw.armed) {
            pw.armed = false;
            return std::make_shared<LvxWatchFault>(pc, pw.address, pw.slot);
        }

        const unsigned irq = isa->pendingInterrupt();
        if (irq != ~0u)
            return std::make_shared<LvxInterruptFault>(irq);

        if (isa->matchingExecuteTrigger(pc) != ~0u) {
            return std::make_shared<LvxTrapFault>(
                pc, /*cause*/ 3 /*breakpoint*/, /*tval*/ pc);
        }
    }

    // After prepareMicro, not before: the head micro-op may have just taken a
    // different slot (see beginBundleExec).
    const bool suppressed = prepareMicro(xc, mi);
    BundleExec &be = isa->bundleExec();
    const unsigned i = microOrder[mi];

    if (!suppressed) {
        runPhase(be.ctx[i], subInsts[i].opcode, BehaviorExecute,
                 subInsts[i].decoded);
        runPhase(be.ctx[i], subInsts[i].opcode, BehaviorCommit,
                 subInsts[i].decoded);
    }

    // A trap raised from inside the body (throw_MISALIGN).  ADR 0010: no
    // architectural write of a bundle takes effect until every fault condition
    // in it has been determined, and a THROW discards the bundle's pending
    // writes -- so undo them, and do NOT finish the bundle.  The handler
    // returns to mepc and re-executes it, which is only correct because the
    // undo ran.
    //
    // Returned rather than acted on here: the CPU invokes it, which is what
    // makes this work on both models.
    if (be.ctx[i].trapFault != NoFault) {
        Fault f = be.ctx[i].trapFault;
        be.ctx[i].trapFault = NoFault;
        rollbackBundle(&be.ctx[i]);
        return f;
    }

    if (mi + 1 == numSubInsts)
        finishBundle(xc, be);

    return NoFault;
}

// First half of a micro-op served through the load/store queue: compute the
// address and issue the request. Nothing is committed here, and nothing may
// be: Execute::executeMemRefInst restores the thread's PC afterwards, so the
// bundle-level work has to wait for completeMicro.
//
// A suppressed syllable issues nothing and says so through the memory-access
// predicate, which rides on the MinorDynInst (ExecContext's constructor loads
// it from there and its destructor stores it back). Minor then pushes a failed
// request and calls completeAcc with a null packet, which is where the
// bundle's remaining work gets done.
Fault
LvxStaticInst::initiateMicro(ExecContext *xc, trace::InstRecord *traceData,
                             unsigned mi) const
{
    ISA *isa = static_cast<ISA *>(xc->tcBase()->getIsaPtr());
    const bool suppressed = prepareMicro(xc, mi);
    BundleExec &be = isa->bundleExec();
    const unsigned i = microOrder[mi];

    if (suppressed) {
        xc->setMemAccPredicate(false);
        return NoFault;
    }

    be.ctx[i].xc = xc;
    be.ctx[i].memPhase = MemIssue;
    runPhase(be.ctx[i], subInsts[i].opcode, BehaviorExecute,
             subInsts[i].decoded);
    be.ctx[i].memPhase = MemFunctional;

    // A dismissed `.s'/`.us' load: the fault is gone and no request is in
    // flight, so Minor must be told there is no access to wait for. Saying
    // so with the memory-access predicate is what makes Execute call
    // completeAcc(nullptr) at all -- it only does for a *disabled* access
    // (execute.cc, the `!packet' arm) -- and completeMicro then writes the
    // zero. Without this the destination keeps its old value, which is what
    // every faulting load used to do.
    if (be.ctx[i].memDismissed)
        xc->setMemAccPredicate(false);

    // Whatever the access raised. Minor's contract: a fault returned here is
    // the instruction's, and NoFault after a failed translation means the
    // instruction suppressed it deliberately. Returning NoFault
    // unconditionally -- which this did until 2026-10-29 -- suppressed every
    // page-table fault in the port, so a load from an unmapped address left
    // its destination untouched and execution carried on.
    return be.ctx[i].memFault;
}

bool
LvxStaticInst::anyTransfersControl() const
{
    for (unsigned i = 0; i < numSubInsts; i++) {
        if (isBcuSlot(subInsts[i].exu) && transfersControl(subInsts[i].opcode))
            return true;
    }
    return false;
}

// Settle the bundle's end now rather than when its last micro-op's access
// completes.  Only called for a bundle that transfers no control, so
// finishBundle's next PC is the fall-through and depends on nothing the
// access returns; what it would otherwise do late -- after younger bundles
// had set their own PC -- is rewind execution to this bundle's successor.
//
// The bundle write trace (LVXW) is emitted from here too, so under retirement
// it does not carry the loaded value: the write happens later, at completion.
// That is a debug-flag-only fidelity loss and the reason retirement is a
// timing-model option rather than the default.
void
LvxStaticInst::finishBundleNow(ExecContext *xc) const
{
    BundleExec &be =
        static_cast<ISA *>(xc->tcBase()->getIsaPtr())->bundleExec();

    if (be.finished)
        return;

    panic_if(anyTransfersControl(),
             "LVX bundle at %#x: finishing early though it transfers control",
             be.base);

    finishBundle(xc, be);
    be.finished = true;
}

bool
LvxMicroInst::canFinishMacroopEarly() const
{
    const LvxStaticInst *m = static_cast<LvxStaticInst *>(macro.get());

    return isLastMicroop() && !m->anyTransfersControl();
}

void
LvxMicroInst::finishMacroopEarly(ExecContext *xc) const
{
    static_cast<LvxStaticInst *>(macro.get())->finishBundleNow(xc);
}

// A ThreadContext and not an ExecContext: these need only the ISA, and
// constructing an ExecContext SETS THE THREAD'S PC to the instruction's
// (minor/exec_context.hh) -- which is why executeMemRefInst saves and restores
// it around one.  Building one here just to reach the ISA left the PC at a
// retired micro-op's address with nothing to put it back, and execution
// eventually branched to 0.
void
LvxMicroInst::retainMacroopState(ThreadContext *tc) const
{
    static_cast<ISA *>(tc->getIsaPtr())->retainBundleExec();
}

void
LvxMicroInst::releaseMacroopState(ThreadContext *tc) const
{
    ISA *isa = static_cast<ISA *>(tc->getIsaPtr());

    // The same slot completeMicro just ran against.
    isa->releaseBundleExec(isa->completingBundleExec());
}

// Second half: the response has arrived, so re-run the execute phase with the
// data in hand and commit for real. The two passes differ only in what the
// memory helper returns -- a load or store body touches nothing else (see
// MemPhase, and the check in BE/GEM5's reg-operands.pl).
Fault
LvxStaticInst::completeMicro(PacketPtr pkt, ExecContext *xc,
                             trace::InstRecord *traceData, unsigned mi) const
{
    ISA *isa = static_cast<ISA *>(xc->tcBase()->getIsaPtr());
    // Not bundleExec(): this access's bundle may have retired and a younger
    // one be executing.  Responses arrive in the order the LSQ was given
    // them, so the one completing is the oldest still waiting.
    BundleExec &be = isa->completingBundleExec();
    // INSTRUMENTATION (2027-01-01): is the slot this completion got actually
    // its own bundle's?  completingBundleExec answers "the oldest retained
    // slot", which assumes retired accesses complete in retirement order AND
    // that nothing else completes meanwhile.  prepareMicro has a be.live/base
    // panic for exactly this class of error; completeMicro never calls it, so
    // a wrong slot here is silent.
    panic_if(be.base != xc->pcState().instAddr(),
             "LVX completeMicro: slot is for bundle %#x, completing %#x",
             be.base, xc->pcState().instAddr());
    DPRINTF(LvxBundle, "LVXC pc=%#x mi=%u slot=%u retained=%u inuse=%u\n",
            be.base, mi, isa->completingSlot(), be.retained,
            isa->retainedCount());
    const unsigned i = microOrder[mi];
    // prepareMicro is not called again: the snapshot is the one initiateMicro
    // took, and re-running the head's fetch phase here would read registers
    // that older syllables of this same bundle have since committed.
    //
    // A dismissed load reaches here with the predicate false -- that is how
    // Execute was persuaded to call completeAcc with no packet -- but it is
    // not suppressed: a Dismissible load that faults still completes and
    // still writes its destination, with the zero initiateMicro staged in
    // memData. GUARD suppressing a syllable writes nothing, and these two
    // must not be confused.
    const bool suppressed = !xc->readMemAccPredicate()
                         && !be.ctx[i].memDismissed;

    if (!suppressed) {
        if (pkt && pkt->getSize() > 0) {
            const unsigned n = std::min<unsigned>(pkt->getSize(),
                                                  sizeof(be.ctx[i].memData));
            std::memcpy(be.ctx[i].memData.bytes,
                        pkt->getConstPtr<uint8_t>(), n);
            // What the packet delivered into this completion's context.  The
            // same instruction's responses are byte-identical with retirement
            // on and off, so a difference HERE is the packet reaching the
            // wrong context, and a difference only in the register afterwards
            // is the write being misdirected.  LVXD separates those two.
            if (debug::LvxBundle) {
                std::ostringstream ds;
                ds << "LVXD pkt=" << (void *)pkt
                   << " pc=" << std::hex << be.base << " mi=" << std::dec
                   << mi << " addr=" << std::hex << pkt->getAddr()
                   << " size=" << std::dec << pkt->getSize() << " d=";
                for (unsigned k = 0; k < n; k++)
                    ds << std::hex << std::setw(2) << std::setfill('0')
                       << (unsigned)be.ctx[i].memData.bytes[k];
                DPRINTF(LvxBundle, "%s\n", ds.str().c_str());
            }
        }
        be.ctx[i].xc = xc;
        be.ctx[i].memPhase = MemComplete;
        runPhase(be.ctx[i], subInsts[i].opcode, BehaviorExecute,
                 subInsts[i].decoded);
        be.ctx[i].memPhase = MemFunctional;
        runPhase(be.ctx[i], subInsts[i].opcode, BehaviorCommit,
                 subInsts[i].decoded);
    }

    // Where the bundle decides its next PC, so it has to happen in program
    // order.  That is why Execute must not retire a bundle's LAST micro-op
    // with its access in flight: this would then run after younger bundles
    // had already set the PC.  Execute::canRetireMemRef enforces it; retiring
    // an EARLIER micro-op is fine, because the rest of the bundle still
    // commits in order behind it and pins the slot meanwhile.
    if (mi + 1 == numSubInsts && !be.finished)
        finishBundle(xc, be);

    return NoFault;
}

// The bundle-level work, done by the last micro-op: where execution goes next.
// It is the last and not the first because a taken branch squashes everything
// younger, and a micro-op of this bundle is younger than the branch -- so the
// transferring syllable is ordered last (buildMicroOrder) and this runs with
// it.
void
LvxStaticInst::finishBundle(ExecContext *xc, BundleExec &be) const
{
    ThreadContext *tc = xc->tcBase();
    const Addr base = be.base;
    const Addr fallThrough = base + bundleBytes;

    // Next PC: fall-through unless a (BCU) instruction wrote NPC.
    //
    // A bundle holds two BCU slots and both may transfer -- two taken
    // conditional branches are a legal bundle (BCU availability is 2) -- so
    // this is a priority mux, not a search: **BCU0 wins over BCU1**, taken or
    // not, so the first slot that transfers is the one that does. Hence the
    // break. Only a syllable that actually transferred has npcWritten set (a
    // conditional branch writes NPC inside its own `if', so a not-taken one
    // leaves it clear), which is what makes "first that wrote" mean "first
    // taken" and lets BCU1 win when BCU0 falls through.
    //
    // subInsts is in ascending issue-slot order -- the constructor emits by
    // Exu, and EXU_BCU0 is 0 -- so ascending i *is* BCU0 before BCU1. Note
    // this is not the order the syllables executed in: buildMicroOrder puts
    // every transfer last, and within that group in this same slot order.
    // Every opcode that writes NPC is a BCU one, so no higher slot competes.
    //
    // Without the break the *last* writer won, i.e. BCU1 -- so a bundle with
    // two taken branches went to the wrong one. tests/lvx/diff/brprio.s.
    Addr next = fallThrough;
    bool branched = false;
    unsigned xfer = 0;
    for (unsigned i = 0; i < numSubInsts; i++)
        if (be.ctx[i].npcWritten) {
            next = be.ctx[i].nextPC;
            branched = true;
            // The cycle *this* instruction settled the next PC at, which is
            // what its taken branch costs beyond minTaken. A bundle may hold
            // two BCU slots with different answers, so it has to be the one
            // that actually transferred, not a property of the bundle.
            xfer = subInsts[i].opcode < (unsigned)Opcode__NUM
                 ? lvx_reg_deps[subInsts[i].opcode].xfer : 0;
            break;
        }

    // Hardware-loop back-edge (the fetch-engine mechanism, not any
    // instruction's behavior). LOOPDO merely loaded LS/LE/LC; the loop-back
    // happens here, when the *sequential* next bundle PC reaches LE. A branch
    // taken in this bundle wins over the loop-back (and jumps out of the
    // loop). Mirrors the LVX rule: if LC-1 != 0 -> continue at LS, else fall
    // through past LE; decrement LC unless already zero. With LC = trip count,
    // count 0 is skipped at LOOPDO setup, so the zero-count infinite loop of
    // KVX cannot arise here.
    bool loopBack = false;
    bool lcDecremented = false;        // for the LVXW line below
    if (misc_reg::hwloop::enabled(tc->readMiscRegNoEffect(misc_reg::MLVXLOOP)) &&
        !branched &&
        fallThrough == tc->readMiscRegNoEffect(misc_reg::LE)) {
        uint64_t lc = tc->readMiscRegNoEffect(misc_reg::LC);
        if (lc > 1) {
            next = tc->readMiscRegNoEffect(misc_reg::LS); // back to loop top
            loopBack = true;
        }
        if (lc != 0) {
            tc->setMiscReg(misc_reg::LC, lc - 1);
            lcDecremented = true;
        }
    }

    std::unique_ptr<PCStateBase> pcp(xc->pcState().clone());
    PCState &pc = pcp->as<PCState>();
    pc.bundleSize(bundleBytes);
    pc.npc(next);
    // The loop engine's back edge costs nothing, so a timing model must not
    // charge it a taken-branch penalty -- and must not let it run down a
    // latency still in flight either, since no cycles pass. Set on every
    // bundle, not only the looping one, so the flag never reads stale.
    pc.freeRedirect(loopBack);
    // goto/call/ret decide in ID and cost minTaken; cb/ccb/igoto/icall wait
    // for a comparison or a register, decide in RR, and cost one more.
    pc.redirectExtraCycles(branched ? xfer : 0);
    xc->pcState(*pcp);

    be.live = false;

    // The bundle's writes, once it has committed -- the LvxBundle trace's
    // second line (lvx-rtl checks them at the bundle's write-back):
    //
    //   LVXW pc=<hex> r=<gpr>:<value>,... c=<sfr>:<value>,... m=<addr>:<size>:<bytes>,...
    //
    // r lists each GPR the bundle wrote with its final value (the write log's
    // entries, one per register); c each SFR it wrote, by SFR index, with its
    // value now -- the hardware-loop LC decrement above included; m each memory
    // write as address, byte count and the bytes in address order (a byte
    // mask with gaps is split into runs).  A bundle that trapped never gets
    // here, so it has an LVXB line and no LVXW line.
    if (debug::LvxBundle && !machInst.rv) {
        const BundleWriteLog &log = be.writeLog;
        std::ostringstream ss;
        ss << "LVXW pc=" << std::hex << base << " r=";
        for (unsigned i = 0; i < log.count; i++)
            ss << (i ? "," : "") << std::dec << log.entries[i].reg << ':'
               << std::hex << std::setw(16) << std::setfill('0')
               << log.entries[i].value;
        ss << " c=";
        unsigned nc = 0;
        for (unsigned i = 0; i < log.undoCount; i++)
            if (log.undo[i].kind == BundleWriteLog::UndoSfr)
                ss << (nc++ ? "," : "") << std::dec << log.undo[i].index << ':'
                   << std::hex << std::setw(16) << std::setfill('0')
                   << tc->readMiscRegNoEffect(log.undo[i].index);
        if (lcDecremented)
            ss << (nc++ ? "," : "") << std::dec << (unsigned)misc_reg::LC << ':'
               << std::hex << std::setw(16) << std::setfill('0')
               << tc->readMiscRegNoEffect(misc_reg::LC);
        ss << " m=";
        unsigned nm = 0;
        for (unsigned i = 0; i < log.storeCount; i++) {
            const BundleWriteLog::Store &st = log.stores[i];
            for (unsigned b = 0; b < 64; ) {
                if (!((st.mask >> b) & 1)) { b++; continue; }
                unsigned start = b;
                while (b < 64 && ((st.mask >> b) & 1)) b++;
                ss << (nm++ ? "," : "") << std::hex << (st.addr + start) << ':'
                   << std::dec << (b - start) << ':' << std::hex;
                for (unsigned k = start; k < b && k < 32; k++)
                    ss << std::setw(2) << std::setfill('0') << (unsigned)st.bytes[k];
            }
        }
        if (log.storeOverflow)
            ss << (nm ? "," : "") << "...";
        DPRINTF(LvxBundle, "%s\n", ss.str());
    }

    DPRINTF(LvxDecode, "execute bundle @ %#x: %u insn(s), next=%#x\n",
            base, numSubInsts, next);
}

// ---------------------------------------------------------------------------
// LvxMicroInst

LvxMicroInst::LvxMicroInst(const char *mnem, StaticInstPtr macroop,
                           unsigned idx)
    : StaticInst(mnem, No_OpClass), macro(macroop), index(idx)
{
    const LvxStaticInst &b = *static_cast<LvxStaticInst *>(macroop.get());
    const SubInst &si = b.subInsts[b.microOrder[idx]];

    setRegIdxArrays(
        reinterpret_cast<RegIdArrayPtr>(
            &std::remove_pointer_t<decltype(this)>::srcRegIdxArr),
        reinterpret_cast<RegIdArrayPtr>(
            &std::remove_pointer_t<decltype(this)>::destRegIdxArr));

    flags[IsMicroop] = true;
    flags[IsFirstMicroop] = (idx == 0);
    flags[IsLastMicroop] = (idx + 1 == b.numSubInsts);
    // Every micro-op but the last is mid-instruction: the bundle is not an
    // architectural state the machine may be interrupted in. Minor does not
    // consult this today (SE mode takes no interrupts), the simple CPUs do.
    flags[IsDelayedCommit] = !flags[IsLastMicroop];
    // Only the syllable that writes NPC is a control instruction -- which is
    // why it is ordered last. The taken-branch penalty and the squash both
    // key off this.
    flags[IsControl] = transfersControl(si.opcode);
    // Does this access go through the load/store queue? The generator
    // decides, because the answer needs more than the memory class: the port
    // runs a split access's execute phase twice, so only one that touches
    // nothing else qualifies. See lvx_reg_deps[].lsq. Everything excluded --
    // the atomics, lvx_2's extension accesses -- keeps the functional path,
    // as does every access under the simple CPU models, which have no queue.
    const bool lsq = si.opcode < (unsigned)Opcode__NUM
                   && lvx_reg_deps[si.opcode].lsq;
    const unsigned mem = si.opcode < (unsigned)Opcode__NUM
                       ? lvx_reg_deps[si.opcode].mem : LVX_MEM_NONE;
    flags[IsLoad]  = lsq && (mem == LVX_MEM_LOAD);
    flags[IsStore] = lsq && (mem == LVX_MEM_STORE);
    // An access that keeps the functional path reaches memory at commit,
    // beside the LSQ rather than through it, so Minor must be told to order
    // it: a full barrier holds every younger memory reference back until it
    // has committed (a younger load sent early would read memory before the
    // atomic wrote it), and Execute::commitInst holds the barrier itself until
    // the LSQ has drained (an older store still in the store buffer would be
    // missed by its read, then land on top of its write). Without it an
    // atomic's answer depended on the schedule around it. A system call is
    // the same case -- the host reads the guest's buffer at commit -- and
    // without it a write(2) printed a digit its last store had not yet
    // delivered. The simple CPUs ignore the flags.
    if ((!lsq && mem != LVX_MEM_NONE) || entersHost(si.opcode)) {
        flags[IsReadBarrier] = true;
        flags[IsWriteBarrier] = true;
    }

    RegLists lists;
    // The head carries the *bundle's* sources, so a bundle cannot stall
    // mid-issue: every later micro-op's sources are a subset of these with a
    // read stage no earlier. The others carry none.
    if (idx == 0)
        for (unsigned k = 0; k < b.numSubInsts; ++k)
            lists.add(b.subInsts[k], true, false);
    // Destinations are this syllable's own, stamped with its own latency.
    lists.add(si, false, true);

    _numSrcRegs = 0;
    _numDestRegs = 0;
    for (int k = 0; k < lists.nsrc; ++k)
        setSrcRegIdx(_numSrcRegs++, lists.src[k]);
    for (int k = 0; k < lists.ndst; ++k)
        setDestRegIdx(_numDestRegs++, lists.dst[k]);

    // This micro-op's own functional unit, from its own syllable's latency --
    // not the bundle's. The head's aggregated sources say *when* the bundle
    // may issue; this says what each result costs, so a 1-cycle copyd beside
    // a 15-cycle uncached load is readable after one cycle.
    const unsigned ownLat = syllableLatency(si);
    const FuBucket bucket = bucketFor(ownLat);
    _opClass = bucket.opClass;

    // Publish the relaxations only when there are any, so an ordinary
    // micro-op keeps the default (null) path and allocates nothing.
    bool anyRelaxed = false;
    for (int k = 0; k < lists.nsrc; ++k)
        if (lists.srcRel[k]) anyRelaxed = true;
    if (anyRelaxed) {
        srcRelLats.resize(lists.nsrc);
        for (int k = 0; k < lists.nsrc; ++k)
            srcRelLats[k] = Cycles(lists.srcRel[k]);
    }

    // And per destination, how much *earlier* than this micro-op's FU end the
    // result is readable. Mostly nothing now that the FU is per syllable; it
    // still matters where one syllable writes two registers at different
    // stages. Measured against effLat, not against the raw latency: the retire
    // time the scoreboard is given comes from the FU.
    bool anyEarly = false;
    for (int k = 0; k < lists.ndst; ++k)
        if (lists.dstLat[k] < bucket.effLat) anyEarly = true;
    if (anyEarly) {
        destRelLats.resize(lists.ndst);
        for (int k = 0; k < lists.ndst; ++k)
            destRelLats[k] = Cycles(bucket.effLat -
                std::min<unsigned>(lists.dstLat[k], bucket.effLat));
    }

    if (debug::LvxRegs) {
        std::stringstream ss;
        for (int k = 0; k < _numSrcRegs; ++k)
            ss << " " << srcRegIdxArr[k];
        ss << " ->";
        for (int k = 0; k < _numDestRegs; ++k)
            ss << " " << destRegIdxArr[k];
        DPRINTF(LvxRegs, "micro-op %u of bundle: src[%d]%s\n",
                index, _numSrcRegs, ss.str());
    }
}

Fault
LvxMicroInst::execute(ExecContext *xc, trace::InstRecord *traceData) const
{
    return static_cast<LvxStaticInst *>(macro.get())
        ->executeMicro(xc, traceData, index);
}

Fault
LvxMicroInst::initiateAcc(ExecContext *xc, trace::InstRecord *traceData) const
{
    return static_cast<LvxStaticInst *>(macro.get())
        ->initiateMicro(xc, traceData, index);
}

Fault
LvxMicroInst::completeAcc(PacketPtr pkt, ExecContext *xc,
                          trace::InstRecord *traceData) const
{
    return static_cast<LvxStaticInst *>(macro.get())
        ->completeMicro(pkt, xc, traceData, index);
}

// All but the last micro-op step the micro-PC; the last ends the bundle and
// takes the next PC finishBundle staged.
//
// uEnd(), not advance(): advance() is SimplePCState's and moves only the PC,
// leaving the micro-PC where the last uAdvance() put it -- so the next bundle
// would be asked for the micro-op index this one stopped at. uEnd() is the
// one that both advances and resets.
void
LvxMicroInst::advancePC(PCStateBase &pcState) const
{
    if (isLastMicroop())
        pcState.as<PCState>().uEnd();
    else
        pcState.as<PCState>().uAdvance();
}

std::string
LvxMicroInst::generateDisassembly(Addr pc,
                                  const loader::SymbolTable *symtab) const
{
    const LvxStaticInst &b = *static_cast<LvxStaticInst *>(macro.get());
    std::stringstream ss;
    ss << mnemonic << " op" << b.subInsts[b.microOrder[index]].opcode
       << " [slot " << index + 1 << "/" << b.numSubInsts << "]";
    return ss.str();
}

void
LvxStaticInst::advancePC(PCStateBase &pcState) const
{
    pcState.as<PCState>().advance();
}

std::string
LvxStaticInst::generateDisassembly(Addr pc,
                                   const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << " [";
    for (unsigned i = 0; i < numSubInsts; i++)
        ss << (i ? ", " : "") << "op" << subInsts[i].opcode;
    ss << "]";
    return ss.str();
}

} // namespace LvxISA
} // namespace gem5
