/*
 * LVX ISA support for gem5 — Layer B runtime shim (C++ side).
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Defines the BehaviorContext (the opaque `this`/Processor handed to the
 * MDS-generated behavior bodies) and the phase driver used to run a decoded
 * LVX instruction against gem5 machine state. The core helpers declared in
 * shim.h are implemented in shim.cc in terms of this context.
 */
#ifndef __ARCH_LVX_SHIM_HH__
#define __ARCH_LVX_SHIM_HH__

#include "arch/lvx/behavior_iface.hh"
#include "arch/lvx/int256.h"
#include "arch/lvx/types.hh"
#include "base/types.hh"
#include "sim/faults.hh"

namespace gem5
{

class ThreadContext;
class ExecContext;

namespace LvxISA
{

// Operand SLOTS a single instruction's bodies address, which is NOT the same
// bound as static_inst.hh's MaxOperandsPerInst: that one sizes decoded[], the
// operand FIELDS the decoder extracts (at most 6 in either core's table), while
// a body also stages intermediates in slots of its own and reaches opnd_idx 8.
// Both have headroom and neither is exported by a back end; the decoded[] one
// is checked against the description at build time (operands.c), this one is
// not, because nothing in the description states it -- the slot indices are a
// property of the emitted bodies.
inline constexpr unsigned MaxOperands = 16;

// Operand-slot access flags (our own values; only the WRITE bit is inspected,
// to decide whether a destination slot is committed to its register -- the READ
// bit is recorded by operandRead and read by nothing, which is why there is no
// third flag: the "unmodified" one this once declared was never set either).
enum OperandFlags : unsigned
{
    AccessNone  = 0,
    AccessRead  = 1u << 0,
    AccessWrite = 1u << 1,
};

// One operand slot: the staged 256-bit value plus its access flags. Sources are
// loaded here in fetch; the result is staged here in execute; commit stores
// written slots back to registers.
struct OperandSlot
{
    int256_t value;
    unsigned flags;
};

// Conditional execution within a bundle.
//
// GUARD occupies a BCU slot and evaluates a predicate; its immediate is a mask
// of the execution units that predicate guards, numbered from the first unit
// after the two BCUs, so bit 0 is ALU0, bit 1 is ALU1, and so on.  The
// assembler builds exactly this mask -- gas tc-lvx.c computes
// `1 << (target_exu - LVX_EXU_ALU0)` for the instruction being predicated,
// and ORs the bits of every syllable guarded on the same condition into one
// GUARD (lvx_cond_insn_merge).
//
// A bundle holds up to two GUARDs, one per BCU slot, on different conditions:
// the compiler schedules a then-side and an else-side instruction together
// and gas puts their guards in BCU0 and BCU1.  So what a bundle keeps is not
// the last predicate seen but the union of the units every false GUARD named;
// a true GUARD contributes nothing.  Each GUARD names its own units, so the
// two masks never overlap and the union is exact.  Until 2026-09-20 this held
// one predicate and one mask, and the second GUARD overwrote the first.
struct BundlePredication
{
    unsigned suppressMask = 0;   // units whose GUARD was false, bit b == ALU0 + b

    // What a MASKS or MASKM of this bundle told each unit, in the same
    // numbering as suppressMask.  A prefix names its units in `activate` and
    // supplies one register of enables; the unit reads them back through
    // maskbytes()/lanemask() when it commits, at ITS OWN granularity -- bytes
    // for an access, lanes for an arithmetic instruction (lvx-mds/docs/
    // Lane-masking-design.md §1.4).  So the enables are kept raw here, with
    // the polarity of `lanetodo` already applied, and the consumer takes the
    // part that is its own.
    static constexpr unsigned MaxUnits = 8;   // `activate` is 8 bits wide
    bool masked[MaxUnits] = {};      // a prefix of this bundle named this unit
    uint64_t enables[MaxUnits] = {}; // its enables, already complemented for .mf
    unsigned slice[MaxUnits] = {};   // under .mtd/.mfd, which slice is this
                                     // unit's: its index among the activated
                                     // units, ascending.  Zero otherwise.

    void
    reset()
    {
        suppressMask = 0;
        for (unsigned i = 0; i < MaxUnits; i++) {
            masked[i] = false;
            enables[i] = 0;
            slice[i] = 0;
        }
    }
};

// Register writes within a bundle.
//
// A bundle may carry two syllables that write the same register under
// disjoint predicates -- the if-converted diamond `cmoved.weqz $r3? $r5 = $r63`
// / `cmoved.wnez $r3? $r5 = $r62`, which the compiler emits and the KVX
// allows.  The description spells a conditional move as an unconditional
// SELECT of the new or the old value (a real read of the destination, so the
// tied operand is an ACCESS -- lvx-mds ac8c58e), so the syllable whose
// predicate is false still commits: it writes the register's own pre-bundle
// value back.  Committing in syllable order would then let that no-op write
// land after the real one and undo it.
//
// This log, shared by the syllables of one bundle like BundlePredication,
// applies the architectural rule at commit: at most one syllable effectively
// writes a register per bundle.  A write of the pre-bundle value is not a
// write and never overrides another; two writes of different new values are
// an illegal bundle and panic, since nothing can order them.
struct BundleWriteLog
{
    static constexpr unsigned MaxEntries = 32;
    struct Entry
    {
        int reg;         // GPR number
        uint64_t old;    // its value before the bundle
        uint64_t value;  // what has been committed so far
    };
    Entry entries[MaxEntries];
    unsigned count = 0;

    // The bundle's UNDO list, which is what makes a bundle atomic.
    //
    // ADR 0010: no architectural write of a bundle takes effect until every
    // fault condition in it has been determined, and a THROW discards the
    // bundle's pending writes.  Writes here apply immediately -- the bundle's
    // parallel READ semantics come from the operand snapshot, not from deferred
    // writes -- so atomicity is achieved by undoing rather than by deferring.
    // That keeps the behaviour code exactly as it was, which is the same
    // argument the snapshot was chosen on.
    //
    // Without it, a trap raised part way through a bundle leaves earlier
    // syllables' writes standing, and a handler returning to mepc re-executes
    // the bundle: `add $r1 = $r1, 1' in syllable 0 then adds twice.
    //
    // GPRs are not listed here -- `entries' above already records each one's
    // pre-bundle value for the one-effective-write rule, so the undo reads that.
    // This covers the rest: the system registers and the three vector files.
    // writeToStorage_CS and _PRV need no entry because both are no-ops in SE
    // mode, and NPC needs none because it lives on the per-syllable context and
    // is discarded with it.
    //
    // MEMORY NEEDS NO UNDO, and that is architectural rather than a gap: MEMW
    // ("memory write or memory read-modify-write", availability 1) admits at
    // most one memory writer per bundle, so a bundle holding a faulting atomic
    // holds no store -- and the atomic's alignment check is emitted ahead of its
    // MEM_atomic_* call, so it faults before writing.
    // Two kinds, not four: the vector undo is at XVR granularity whatever
    // view wrote it (an XBR or XCR write is a write of cells of one XVR), so
    // the narrower kinds this once declared were never produced and never
    // restored -- they would have reached rollbackBundle's default panic.
    enum UndoKind : unsigned char { UndoSfr, UndoVec };
    struct Undo
    {
        UndoKind kind;
        unsigned index;     // SFR address, or the register number in its file
        uint64_t old64;     // UndoSfr
        int256_t old256;    // the vector kinds
    };
    static constexpr unsigned MaxUndo = 32;
    Undo undo[MaxUndo];
    unsigned undoCount = 0;
    bool undoOverflow = false;   // more writes than MaxUndo: cannot be exact

    // The memory writes the bundle made, for the LvxBundle trace (lvx-rtl
    // checks them at the bundle's commit): address, byte mask, the bytes as
    // stored.  Not an undo list -- memory needs none, see above -- and small
    // because MEMW admits one memory writer per bundle.
    struct Store
    {
        uint64_t addr;
        uint64_t mask;
        uint8_t bytes[32];
    };
    static constexpr unsigned MaxStores = 4;
    Store stores[MaxStores];
    unsigned storeCount = 0;
    bool storeOverflow = false;

    void reset()
    {
        count = 0; undoCount = 0; undoOverflow = false;
        storeCount = 0; storeOverflow = false;
    }
};

// How the memory helpers behave on this pass over a syllable's execute phase.
//
// A load or a store served through MinorCPU's load/store queue cannot be one
// pass: the request goes out at initiateAcc and the data comes back at
// completeAcc, an unknown number of cycles later. MDS emits one function per
// phase and there is no seam inside it to stop at, so the execute phase runs
// twice -- once to compute the address and issue, once to consume the
// response. That is sound because a load or store body touches nothing but
// its operand slots and the memory helper: no storage write, no trap, no
// branch hint. BE/GEM5's reg-operands.pl checks that and says so if it ever
// stops being true.
enum MemPhase
{
    // Serve the access immediately, through the SE port proxy. Every
    // non-memory syllable, and the accesses not routed through the queue:
    // the atomics, and every access under the functional CPU models.
    MemFunctional,
    // Compute the address and hand the request to the queue; the helper
    // returns zero and whatever the body computes from it is discarded.
    MemIssue,
    // The response has arrived in `memData'; the helper returns it and this
    // pass is the one whose results are committed.
    MemComplete,
};

// The per-syllable execution context.  This is what the generated bodies see as
// `void *this`, and it is deliberately a plain aggregate: one per issue slot
// lives in the bundle's BundleExec (below), which lives on the ISA object
// because the decode cache shares one StaticInst between every address holding
// the same bundle encoding.
//
// Register writes take effect in the commit phase, but the bundle's parallel
// READ semantics do not come from that -- they come from the head micro-op
// running every syllable's FETCH phase into these contexts before any syllable
// executes (LvxStaticInst::prepareMicro).
struct BehaviorContext
{
    ThreadContext *tc = nullptr;

    // Only set for the two load/store-queue passes, which need the
    // ExecContext's initiateMemRead/writeMem rather than a port proxy.
    ExecContext *xc = nullptr;
    MemPhase memPhase = MemFunctional;
    // What the queue returned, byte i of the access at byte i of the value --
    // the same placement the functional path uses.
    int256_t memData = int256_zero;

    // The fault the access raised, for initiateMicro to hand back to Minor.
    // It has to travel out of the helper rather than be returned by it,
    // because the helper's return value is the loaded data.
    //
    // Minor's contract (Execute::executeMemRefInst): whatever initiateAcc
    // returns is the instruction's fault, and returning NoFault after a
    // failed translation *suppresses* it -- which is the hook architectures
    // with non-faulting loads use. This port returned NoFault unconditionally
    // and so suppressed every one of them, silently: a load from an
    // unmapped address left its destination untouched and the program ran on.
    Fault memFault = NoFault;

    // A trap raised from INSIDE a behaviour body -- throw_MISALIGN,
    // throw_OPCODE -- which cannot be returned, the helper having no return
    // value to carry it.  Same reason memFault travels this way.  executeMicro
    // rolls the bundle back and returns it.
    Fault trapFault = NoFault;

    // Set when a `.s'/`.us' load's fault was dismissed. Distinct from the
    // memory-access predicate being false, which is GUARD suppressing the
    // whole syllable and writing nothing: a dismissed load is NOT suppressed,
    // it completes and writes its destination -- with zero.
    bool memDismissed = false;

    // Shared with the other syllables of the bundle; owned by the caller.
    BundlePredication *predication = nullptr;
    BundleWriteLog *writeLog = nullptr;   // null outside a bundle: plain writes

    // This syllable's unit in the numbering `activate` uses -- 0 is ALU0, the
    // first unit after the two BCUs -- or ~0u for a BCU slot, which no prefix
    // can name.  GUARD needs the unit only in the driver, since suppression
    // skips a whole syllable; a masked instruction asks for its OWN enables,
    // so the helper it calls has to know who is asking.
    unsigned maskUnit = ~0u;

    // The BUNDLE's PC -- its first syllable -- which is what a trap records as
    // mepc (ADR 0010).  Distinct from instPC, which is this SYLLABLE's PC,
    // bundle base plus its offset: returning to a syllable PC resumes mid-bundle
    // and the bundle never re-executes.  The pair is deliberate -- mepc names
    // the bundle and $mlvxtsp.SYL says which syllable within it, because mtval
    // is spent on an address.
    Addr bundlePC = 0;

    // This syllable's POSITION in the bundle, which is what $mlvxtsp.SYL
    // reports on a trap: mepc names the bundle's first syllable, and mtval is
    // spent on an address, so without the position a handler could not tell
    // which of a bundle's two LSU slots faulted (ADR 0010).  Distinct from
    // maskUnit, which is the execution UNIT and is ~0u for a BCU slot.
    unsigned syllable = 0;

    // PC of this instruction (bundle base + this syllable's offset). Read by
    // readFromStorage_PC and used as the fall-through base for nextPC.
    // The opcode whose body is running, set by runPhase.  A helper is handed
    // only `this', so a helper that has to know something about its own opcode
    // -- throw_MISALIGN needs the memory direction for cause 4 against 6 --
    // can reach it no other way.
    unsigned opcode = ~0u;

    Addr instPC = 0;

    // Staged architectural next PC. Defaults to fall-through (set by the
    // driver); a taken branch overrides it via writeToStorage_NPC.
    Addr nextPC = 0;
    bool npcWritten = false;

    OperandSlot operands[MaxOperands] = {};

    void
    reset(ThreadContext *t, Addr inst_pc, Addr fall_through)
    {
        tc = t;
        instPC = inst_pc;
        nextPC = fall_through;
        npcWritten = false;
        // The memory pass is set per pass, after this; a bundle's snapshot
        // resets it to the functional default so a stale MemComplete cannot
        // make the next bundle's load return the last one's data.
        xc = nullptr;
        memPhase = MemFunctional;
        memData = int256_zero;
        memFault = NoFault;
        memDismissed = false;
        for (auto &s : operands) { s.value = int256_zero; s.flags = AccessNone; }
    }
};

// The state the syllables of one bundle share while it executes.
//
// A bundle is a gem5 macroop and its syllables are micro-ops, which gem5
// executes one at a time and in sequence -- so the thing that makes the
// bundle parallel cannot live in any one of them. The first micro-op runs
// every syllable's fetch phase into these contexts, and the rest execute and
// commit out of them: once the operands are snapshotted, a register write by
// one syllable is invisible to the next, which is the whole of VLIW parallel
// read semantics (tests/lvx/diff/parallel.s).
//
// It cannot live on the StaticInst either: the decode cache shares one of
// those between every address holding the same bundle encoding, and execute()
// is const. So it lives on the ISA object, which is per thread -- which is
// also the right lifetime, there being exactly one bundle in flight per
// thread. Minor and the simple CPUs both execute at commit and commit in
// order, so a bundle's syllables never interleave with another's.
struct BundleExec
{
    BundlePredication predication;
    BundleWriteLog writeLog;
    BehaviorContext ctx[MaxBundleIssue];

    // What the snapshot was taken for, so a micro-op executing against a
    // snapshot that is not its bundle's is a panic rather than a wrong
    // answer. `live' is false between bundles.
    Addr base = 0;
    unsigned n = 0;
    bool live = false;

    // How many of this bundle's memory accesses were RETIRED ahead of their
    // response, and so still have to be completed against this snapshot after
    // the bundle itself has committed.  Not "accesses in flight": an access
    // the CPU waits for at commit needs nothing preserved, because nothing
    // younger can have started.
    //
    // Moved only by the CPU, at retirement and at completion -- the two points
    // it accounts for exactly.  Counting it in initiateMicro instead looks
    // equivalent and is not: an access can fail to reach completeMicro at all
    // (a behaviour fault, or a translation fault Minor reports itself), and
    // the slot then leaks, after which completingBundleExec answers with a
    // bundle that has gone.  That cost a silently-lost store watchpoint.
    unsigned retained = 0;

    // finishBundle has already run for this bundle.  It normally runs with the
    // last micro-op, but a bundle whose last micro-op is a retiring memory
    // access has to settle its next PC before younger bundles set theirs, so
    // the CPU asks for it early (finishMacroopEarly) and completion must not
    // repeat it.
    bool finished = false;
};

// Run one behavior phase (fetch/execute/commit) of `opcode` against `ctx`.
// `decoded` holds the instruction's extracted operand fields (filled by the
// Layer C operand decoder, operands.c). Missing bodies (e.g. pseudo-opcodes)
// are no-ops.
void runPhase(BehaviorContext &ctx, unsigned opcode, BehaviorPhase phase,
              const OperandDecoded *decoded);

// Undo every architectural write this bundle has made (BundleWriteLog above).
void rollbackBundle(BehaviorContext *ctx);

} // namespace LvxISA
} // namespace gem5

#endif // __ARCH_LVX_SHIM_HH__
