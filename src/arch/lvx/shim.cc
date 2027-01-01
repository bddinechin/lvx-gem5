/*
 * LVX ISA support for gem5 — Layer B runtime shim (implementation).
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Implements the core helpers (declared C-linkage in shim.h) that the
 * MDS-generated behavior bodies call, mapping the operand-slot / register-file
 * / control-storage model onto a gem5 ThreadContext. Semantics mirror Kalray's
 * ISS helpers_core.h where the two still agree; the per-bit-field
 * system-register ownership walk it also carried is gone with the PL-ring
 * model (ADR 0008 -- see the note where it used to live).
 *
 * The floating-point half is shim_fp.cc and the unimplemented remainder is
 * generated as panic stubs (generated/helper_stubs.inc); what is exercised
 * end to end is tests/lvx/diff's matrix and the validation suite.
 */
#include "arch/lvx/shim.hh"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <vector>

#include "arch/lvx/generated/lvx_stages.h"
#include "arch/lvx/faults.hh"
#include "arch/lvx/isa.hh"
#include "arch/lvx/operands.hh"
#include "arch/lvx/regs/int.hh"
#include "arch/lvx/reg_operands.hh"
#include "arch/lvx/regs/misc.hh"
#include "arch/lvx/regs/vec.hh"
#include "arch/lvx/se_workload.hh"
#include "arch/lvx/shim.h"
#include "base/logging.hh"
#include "cpu/base.hh"
#include "cpu/exec_context.hh"
#include "mem/request.hh"
#include "sim/system.hh"
#include "base/trace.hh"
#include "cpu/thread_context.hh"
#include "debug/LvxDecode.hh"
#include "mem/se_translating_port_proxy.hh"
#include "sim/mem_state.hh"
#include "sim/process.hh"
#include "sim/sim_exit.hh"

namespace gem5
{
namespace LvxISA
{

// --- diagnostics --------------------------------------------------------------
//
// Where a behaviour helper was called from, for a panic.  A helper is handed
// the BehaviorContext and nothing else, so the opcode and the syllable's PC are
// all it can report -- and they are exactly what a bare "unknown intcomp code
// 9" does not say.  This port has paid for that once already: a missing helper
// used to `__builtin_trap()', SIGILL with no PC and no name, and three
// investigations went to the wrong place before gdb named the frame
// (behavior_rt.h, lvx_behavior_unimpl).  Everything below that aborts the
// simulator now names the instruction it aborted on.
//
// Null where the description emits no row, and for Opcode__UNDEF, so the table
// read is guarded.
static const char *
lvxMnemonic(unsigned opcode)
{
    if (opcode >= (unsigned)Opcode__NUM)
        return "<out-of-range opcode>";
    const char *mn = lvx_opcode_mnemonic[opcode];
    return mn ? mn : "<no mnemonic>";
}

static std::string
lvxWhere(const void *self)
{
    const BehaviorContext *ctx = static_cast<const BehaviorContext *>(self);
    if (!ctx)
        return "<no context>";
    return csprintf("%s (opcode %u) at PC %#x", lvxMnemonic(ctx->opcode),
                    ctx->opcode, ctx->instPC);
}

// --- small helpers over the gem5 ThreadContext --------------------------------

static inline uint64_t
readGpr(ThreadContext *tc, int id)
{
    return tc->getReg(intRegClass[id]);
}

static inline void
writeGpr(ThreadContext *tc, int id, uint64_t val)
{
    tc->setReg(intRegClass[id], val);
}

// The request shape a byte mask asks for: `size' bytes from the access
// address, and which of them are live.
//
// LVX's mask is per byte of the access, bit i for byte i, and it need not be
// contiguous -- the MASKM prefix makes a lane-masked access, which is where
// the gaps come from. gem5's byte_enable says exactly that, so the whole mask
// goes out as one request: the size is the mask's extent (highest live byte
// plus one) and the gaps are simply not enabled.
static unsigned
lvxRequestShape(uint64_t mask, std::vector<bool> &byteEnable)
{
    if (mask == 0)
        return 0;
    const unsigned size = 64 - __builtin_clzll(mask);
    byteEnable.resize(size);
    for (unsigned i = 0; i < size; i++)
        byteEnable[i] = ((mask >> i) & 1) != 0;
    return size;
}

// Commit one syllable's write of GPR ID within a bundle, under the rule of
// BundleWriteLog (shim.hh): a write of the register's pre-bundle value is a
// SELECT that kept the old value and does not count; the one real write wins
// whatever the syllable order; two real writes of different values panic.
static void
commitGpr(BehaviorContext *ctx, int id, uint64_t val)
{
    BundleWriteLog *log = ctx->writeLog;
    if (!log) {
        writeGpr(ctx->tc, id, val);
        return;
    }
    for (unsigned i = 0; i < log->count; i++) {
        BundleWriteLog::Entry &e = log->entries[i];
        if (e.reg != id)
            continue;
        if (val == e.old)
            return;                      // no-op write: never overrides
        if (e.value != e.old && e.value != val)
            panic("LVX bundle at %#x: two syllables write $r%d with different "
                  "values %#x and %#x", ctx->instPC, id, e.value, val);
        e.value = val;
        writeGpr(ctx->tc, id, val);
        return;
    }
    if (log->count < BundleWriteLog::MaxEntries) {
        BundleWriteLog::Entry &e = log->entries[log->count++];
        e.reg = id;
        e.old = readGpr(ctx->tc, id);
        e.value = val;
    }
    writeGpr(ctx->tc, id, val);
}

// FRCC, the free running cycle counter ($s63; RegFile.yml names it exactly
// that).  Not storage: like the PC, its value is machine state, so a plain
// misc-reg read returned its reset value 0 forever.  Nothing diagnosed that --
// `get $rN = $frcc' assembled, linked and executed, and returned 0 every time
// -- which is why clock(), times() and gettimeofday() had nothing to be built
// on, and why MiBench's bitcount could not even be linked.
//
// The misc-reg at this address is kept, but as a BIAS rather than a value: a
// read returns curCycle() + bias, a write sets bias = value - curCycle().  So
// the counter reads as cycles elapsed since reset, a write of V makes later
// reads V plus what has elapsed since, and a write is not silently dropped --
// which is what would happen if reads just ignored the stored word.
//
// This sits in readSfr/writeSfr, the funnel every path shares, and NOT at the
// call sites.  Behavior_readFromStorage_SRS reads SFRs directly while
// readSfrByFileIndex reaches the mapped exceptions through
// readSfrFromStorage_SRS, so handling it in the latter missed the GET path
// entirely -- and handling it in both would have added the cycle count twice
// on one of them.
// tdata1 and tdata2 are WINDOWS onto trigger[tselect], not storage of their own
// -- that is Sdtrig's model and the reason there is one of each architecturally
// for eight triggers (ADR 0011).  The bank lives on the ISA (isa.hh); these two
// functions are where the indirection happens, because the generated behaviour
// reaches every CSR through readMiscRegNoEffect and never through readMiscReg,
// so windowing in ISA::readMiscReg would not be seen by a csrrw at all.
//
// tselect out of range reads and writes as if it selected trigger 0 rather than
// faulting: the Debug Specification has an out-of-range tselect read back as a
// legal value, and a 3-bit field over 8 triggers cannot go out of range anyway.
// The clamp is here so that widening the bank later cannot index off the end.
static inline ISA *
lvxIsa(ThreadContext *tc)
{
    return static_cast<ISA *>(tc->getIsaPtr());
}

static inline unsigned
selectedTrigger(ThreadContext *tc)
{
    uint64_t sel = tc->readMiscRegNoEffect(misc_reg::TSELECT);
    return sel < misc_reg::trigger::NumTriggers ? unsigned(sel) : 0;
}

static inline uint64_t
readSfr(ThreadContext *tc, unsigned idx)
{
    if (idx == misc_reg::FRCC)
        return tc->getCpuPtr()->curCycle() + tc->readMiscRegNoEffect(idx);
    if (idx == misc_reg::TDATA1)
        return lvxIsa(tc)->triggerAt(selectedTrigger(tc)).tdata1;
    if (idx == misc_reg::TDATA2)
        return lvxIsa(tc)->triggerAt(selectedTrigger(tc)).tdata2;
    return tc->readMiscRegNoEffect(idx);
}

static inline void
writeSfr(ThreadContext *tc, unsigned idx, uint64_t val)
{
    if (idx == misc_reg::FRCC) {
        tc->setMiscReg(idx, val - tc->getCpuPtr()->curCycle());
        return;
    }
    if (idx == misc_reg::TDATA1) {
        lvxIsa(tc)->triggerAt(selectedTrigger(tc)).tdata1 = val;
        return;
    }
    if (idx == misc_reg::TDATA2) {
        lvxIsa(tc)->triggerAt(selectedTrigger(tc)).tdata2 = val;
        return;
    }
    tc->setMiscReg(idx, val);
}

// WHICH index maps WHERE is a fact of the description and nothing else, so it is
// not written here: generated/regfile_map.inc carries one row per exception,
// emitted by MDS/BE/GEM5/BIN/regfile-map.pl.  What stays hand-written is how to
// read each Storage, which is a fact of this port -- the split the whole
// addressing rework is about (MDS/DOC/Addressing-model-plan.md).
//
// For LVX the map is 7 rows, all in SFR: index 0 is the PC, held apart from the
// misc-regs by this port (see regs/misc.hh), and 96..101 are the owner-write
// aliases sitting at the addresses of the registers they alias.  Reading index 0
// returned misc-reg 0 before this -- an unused slot rather than the program
// counter.
static inline uint64_t
readSfrFromStorage_SRS(BehaviorContext *ctx, unsigned address)
{
    return readSfr(ctx->tc, address);
}

static inline uint64_t
readSfrFromStorage_PC(BehaviorContext *ctx, unsigned /*address*/)
{
    return ctx->instPC;
}

static inline uint64_t
readSfrByFileIndex(BehaviorContext *ctx, unsigned index)
{
    switch (index) {
// Only SFR is indexed at run time, so only its rows are handled.  A row for any
// other file dispatches to an undefined LVX_REGFILE_MAP_<file> and so fails to
// compile -- deliberately: it would mean some other file had grown an exception
// and needed a decision here, which is better caught than defaulted.
#define LVX_REGFILE_MAP(file, idx, storage, address) \
    LVX_REGFILE_MAP_##file(idx, storage, address)
#define LVX_REGFILE_MAP_SFR(idx, storage, address) \
    case idx: return readSfrFromStorage_##storage(ctx, address);
#include "arch/lvx/generated/regfile_map.inc"
#undef LVX_REGFILE_MAP_SFR
#undef LVX_REGFILE_MAP
    default: return readSfr(ctx->tc, index);
    }
}


// --- system-register access permission ----------------------------------------
//
// Nothing here any more, and the absence is the point.
//
// Every system register used to be owned, bit-field by bit-field, by one of four
// protection rings PL0..PL3, the owning ring itself held in a field of an owner
// register (SYO/ITO/HTO/DO/MO/PSO) so that ownership was programmable.  This
// file carried the walk -- the three generated tables out of ownership.inc, the
// per-bit owner comparison, and the four Behavior_*_check_access entry points
// the generated behaviour called into.
//
// ADR 0008 retired the PL-ring model, and the regenerated behaviour calls none
// of those entry points: privilege is now RISC-V's M/U in the PRV storage, a
// CSR's accessibility follows from its number, and `get`/`set` are restricted to
// the populated SFRs by the onlygetReg/onlysetReg classes rather than by a
// run-time ring check.  ownership.pl and ownership.inc went with it.
//
// What replaces the per-field check is not written here either: it belongs in
// the trap path, which is Gate B.

// --- LVX vector file (XVR/XBR/XCR), all views of the XRS 64-bit cells ----------
// XVR reg i is XRS cells [4i..4i+3] = one 256-bit VecRegContainer; XBR i is cells
// [2i..2i+1]; XCR i is cell [i]. Lane order is little-endian (cell 4i == dword 0).

// Read/write a whole 256-bit XVR register (index i, 0..63).
static inline int256_t
readXvr(ThreadContext *tc, int i)
{
    VecRegContainer c;
    tc->getReg(vecRegClass[i], &c);
    const uint64_t *l = c.as<uint64_t>();
    int256_t v;
    for (int k = 0; k < 4; k++) v.dwords[k] = l[k];
    return v;
}

static inline void
writeXvr(ThreadContext *tc, int i, int256_t v)
{
    VecRegContainer c;
    uint64_t *l = c.as<uint64_t>();
    for (int k = 0; k < 4; k++) l[k] = v.dwords[k];
    tc->setReg(vecRegClass[i], &c);
}

// Read/write a single 64-bit XRS cell (the XCR granularity), addressing the
// containing XVR register and its lane. Writes are read-modify-write so the
// other lanes of the container are preserved.
static inline uint64_t
readXrsCell(ThreadContext *tc, unsigned cell)
{
    VecRegContainer c;
    tc->getReg(vecRegClass[cell / vec_reg::LanesPerReg], &c);
    return c.as<uint64_t>()[cell % vec_reg::LanesPerReg];
}

static inline void
writeXrsCell(ThreadContext *tc, unsigned cell, uint64_t val)
{
    VecRegContainer c;
    tc->getReg(vecRegClass[cell / vec_reg::LanesPerReg], &c);
    c.as<uint64_t>()[cell % vec_reg::LanesPerReg] = val;
    tc->setReg(vecRegClass[cell / vec_reg::LanesPerReg], &c);
}

// Record a register's pre-bundle value so a THROW can undo it (shim.hh's
// BundleWriteLog).  FIRST write wins: a syllable overwriting what another
// already wrote in the same bundle must not displace the pre-bundle value.
//
// Outside a bundle writeLog is null and there is nothing to undo -- that is the
// "plain writes" case, which is also how the event bodies run.
//
// The two kinds differ only in which file the pre-bundle value is read from,
// so the list discipline -- first write wins, dedup by (kind, index), overflow
// recorded rather than dropped -- is written once.  The vector kind is at XVR
// granularity, which covers all three vector files: XBR is two cells of one XVR
// and XCR is one, and both reach storage through writeXrsCell, so a cell write
// logs the register containing it.
static void
logUndo(BehaviorContext *ctx, BundleWriteLog::UndoKind kind, unsigned index)
{
    BundleWriteLog *log = ctx->writeLog;
    if (!log)
        return;
    for (unsigned i = 0; i < log->undoCount; i++)
        if (log->undo[i].kind == kind && log->undo[i].index == index)
            return;
    if (log->undoCount >= BundleWriteLog::MaxUndo) {
        log->undoOverflow = true;
        return;
    }
    BundleWriteLog::Undo &u = log->undo[log->undoCount++];
    u.kind = kind;
    u.index = index;
    if (kind == BundleWriteLog::UndoSfr)
        u.old64 = readSfr(ctx->tc, index);
    else
        u.old256 = readXvr(ctx->tc, int(index));
}

static void
logUndoSfr(BehaviorContext *ctx, unsigned idx)
{
    logUndo(ctx, BundleWriteLog::UndoSfr, idx);
}

static void
logUndoVec(BehaviorContext *ctx, unsigned xvr)
{
    logUndo(ctx, BundleWriteLog::UndoVec, xvr);
}

// Undo every architectural write this bundle has made: ADR 0010's "a THROW
// discards the bundle's pending writes", achieved by undoing rather than by
// deferring, because writes here apply immediately.
//
// GPRs come from `entries', which already records each one's pre-bundle value
// for the one-effective-write rule; the rest from `undo'.  Reverse order is not
// required -- each entry holds the PRE-BUNDLE value and each register appears at
// most once -- but it costs nothing and reads as the undo it is.
void
rollbackBundle(BehaviorContext *ctx)
{
    BundleWriteLog *log = ctx->writeLog;
    if (!log)
        return;
    if (log->undoOverflow) {
        panic("LVX bundle at %#x: more than %u non-GPR writes, so the undo "
              "list cannot restore it exactly; raise BundleWriteLog::MaxUndo",
              ctx->instPC, BundleWriteLog::MaxUndo);
    }
    for (unsigned i = log->undoCount; i-- > 0; ) {
        const BundleWriteLog::Undo &u = log->undo[i];
        switch (u.kind) {
          case BundleWriteLog::UndoSfr:
            writeSfr(ctx->tc, u.index, u.old64);
            break;
          case BundleWriteLog::UndoVec:
            writeXvr(ctx->tc, int(u.index), u.old256);
            break;
          default:
            panic("LVX bundle at %#x: unknown undo kind %u for index %u",
                  ctx->instPC, (unsigned)u.kind, u.index);
        }
    }
    for (unsigned i = log->count; i-- > 0; )
        writeGpr(ctx->tc, log->entries[i].reg, log->entries[i].old);
    log->reset();
}

// Raise a data watchpoint if an armed trigger covers this access.
//
// Returns true when it did, and the caller must then NOT perform the access:
// ADR 0010's atomicity says a trap discards the bundle's pending writes, and a
// store that has already gone to memory is not among them -- memory has no undo
// (MEMW availability 1 is what makes that sound for the FAULTING access, not for
// one already done).  So the check comes BEFORE the access, which is also what
// Sdtrig calls a "before" timing and the only one this port implements.
//
// Same delivery as every other trap: a Fault on the context, rolled back and
// returned by executeMicro.  A GUEST-armed trigger is gated on mtvec holding a
// handler, for the same reason the misaligned trap is -- with mtvec at its
// reset 0 it would send the program to address 0 silently.  A DEBUGGER-armed
// one is not gated, having no handler to reach.

// Defined in faults.cc, which already includes the stub; declared here so the
// execution path does not pull remote_gdb.hh in.
bool lvxGdbOwnsTrigger(ThreadContext *tc, unsigned slot);

static bool
raiseDataTrigger(BehaviorContext *ctx, Addr address, uint64_t mask,
                 bool isStore)
{
    if (!ctx->writeLog)
        return false;
    const unsigned bytes = mask == 0 ? 0 : 64 - __builtin_clzll(mask);
    if (bytes == 0)
        return false;
    ISA *isa = lvxIsa(ctx->tc);
    const unsigned slot = isa->matchingDataTrigger(address, bytes, isStore);
    if (slot == ~0u)
        return false;

    // TWO KINDS OF TRIGGER, ONE COMPARATOR.  A trigger gdb armed halts to the
    // debugger; one guest M-mode armed raises a breakpoint exception.  Same
    // eight comparators, and the difference cannot live in tdata1 without the
    // debug mode ADR 0011 declined, so the stub records which slots are its own
    // -- exactly the split an external debug module makes in hardware.
    if (lvxGdbOwnsTrigger(ctx->tc, slot)) {
        // RECORDED, NOT RAISED, and the access is allowed to proceed.
        //
        // A debugger watchpoint reports AFTER the access, unlike the guest
        // trigger below.  That is not an inconsistency: the guest trigger
        // raises an architectural trap, which discards the bundle's pending
        // writes and so must check first, memory having no undo.  This one
        // raises nothing -- the bundle finishes and the halt happens at the
        // next boundary -- so it needs no undo, and gdb's resume model
        // REQUIRES after: stopping before the write means the user continues,
        // the same bundle runs, the same trigger fires, forever.  Measured as
        // a 300-second gdb timeout when this path rolled the bundle back.
        //
        // No mtvec gate either: there is no handler to reach, and requiring
        // one would mean watchpoints worked only after firmware set mtvec.
        auto &pw = isa->pendingWatch();
        pw.armed = true;
        pw.address = address;
        pw.slot = slot;
        return false;
    }

    if (readSfr(ctx->tc, misc_reg::MTVEC) == 0)
        return false;
    // Cause 3, breakpoint, as ADR 0011 requires: mcontrol6.action is WARL
    // accepting 0 only, which raises a breakpoint exception and never enters a
    // debug mode this core does not have.  mtval is the watched ADDRESS, which
    // is what a debugger reports.
    ctx->trapFault = std::make_shared<LvxTrapFault>(
        ctx->bundlePC, /*cause*/ 3, address, ctx->syllable);
    return true;
}



// --- phase driver -------------------------------------------------------------

void
runPhase(BehaviorContext &ctx, unsigned opcode, BehaviorPhase phase,
         const OperandDecoded *decoded)
{
    ctx.opcode = opcode;
    Behavior fn = lvxOpcodeBehavior(opcode, phase);
    if (fn)
        fn(&ctx, const_cast<OperandDecoded *>(decoded), nullptr);
}

} // namespace LvxISA
} // namespace gem5

// --- core helpers (C linkage; called from the generated behavior.c) -----------

using namespace gem5;
using namespace gem5::LvxISA;

extern "C" {

int256_t
Behavior_operandRead(void *self, int opnd_idx)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ctx->operands[opnd_idx].flags |= AccessRead;
    return ctx->operands[opnd_idx].value;
}

void
Behavior_operandFromValue(void *self, int /*rank*/, int opnd_idx,
                          uint64_t mask, int256_t value)
{
    // The generated LVX bodies only ever pass mask == 0 (full write); a partial
    // (masked) blend would go here if that ever changes.
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    (void)mask;
    ctx->operands[opnd_idx].value = value;
    ctx->operands[opnd_idx].flags = AccessWrite;
}

void
Behavior_operandFromRegFile_GPR(void *self, unsigned /*stage*/, int /*rank*/,
                                int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ctx->operands[opnd_idx].value = int256_fromUInt64(readGpr(ctx->tc, register_id));
    ctx->operands[opnd_idx].flags = AccessNone;
}

// RV_BIR (RISC-V x0-x31) aliases the native GPR/GRS storage (ADR-0007), so its
// operand accessors are identical to GPR's -- the decoded register_id is already
// the 0..31 index (decoded - Register_lvx_X0) -- with one architectural
// difference: x0 reads as zero and discards writes, where the native $r0 is an
// ordinary register.
//
// Most RISC-V formats guard the write themselves ("if %1 is not x0, commit"),
// because that is where KV4 put it.  Stating it here as well is not belt and
// braces: `csrw csr, rs' IS `csrrw x0, csr, rs', and the CSR dispatch those
// share with the native instruction commits unconditionally -- so without this,
// the single commonest way to write a CSR would also clobber x0, and every
// later read of it would return the CSR's old value.
void
Behavior_operandFromRegFile_RV_BIR(void *self, unsigned /*stage*/, int /*rank*/,
                                   int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ctx->operands[opnd_idx].value =
        int256_fromUInt64(register_id == 0 ? 0 : readGpr(ctx->tc, register_id));
    ctx->operands[opnd_idx].flags = AccessNone;
}

void
Behavior_operandToRegFile_RV_BIR(void *self, unsigned /*stage*/, int /*rank*/,
                                 int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!(ctx->operands[opnd_idx].flags & AccessWrite))
        return; // not written by execute: nothing to commit
    if (register_id == 0)
        return; // x0 is hardwired zero
    commitGpr(ctx, register_id, ctx->operands[opnd_idx].value.dwords[0]);
}

// RV_FPR (RISC-V f0-f31) is the upper half of the same file: ADR-0007 puts f0
// at GRS 32, so these are the GPR accessors plus the offset.  There is no f0
// exception -- f0 is an ordinary register in RISC-V, unlike x0.
namespace
{
constexpr int RvFprBase = 32;
} // anonymous namespace

void
Behavior_operandFromRegFile_RV_FPR(void *self, unsigned /*stage*/, int /*rank*/,
                                   int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ctx->operands[opnd_idx].value =
        int256_fromUInt64(readGpr(ctx->tc, RvFprBase + register_id));
    ctx->operands[opnd_idx].flags = AccessNone;
}

void
Behavior_operandToRegFile_RV_FPR(void *self, unsigned /*stage*/, int /*rank*/,
                                 int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!(ctx->operands[opnd_idx].flags & AccessWrite))
        return;
    commitGpr(ctx, RvFprBase + register_id,
              ctx->operands[opnd_idx].value.dwords[0]);
}

void
Behavior_operandFromRegFile_PGR(void *self, unsigned /*stage*/, int /*rank*/,
                                int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    register_id *= 2;
    ctx->operands[opnd_idx].value = int256_make(
        readGpr(ctx->tc, register_id + 0), readGpr(ctx->tc, register_id + 1), 0, 0);
    ctx->operands[opnd_idx].flags = AccessNone;
}

void
Behavior_operandFromRegFile_QGR(void *self, unsigned /*stage*/, int /*rank*/,
                                int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    register_id *= 4;
    ctx->operands[opnd_idx].value = int256_make(
        readGpr(ctx->tc, register_id + 0), readGpr(ctx->tc, register_id + 1),
        readGpr(ctx->tc, register_id + 2), readGpr(ctx->tc, register_id + 3));
    ctx->operands[opnd_idx].flags = AccessNone;
}

void
Behavior_operandFromRegFile_SFR(void *self, unsigned /*stage*/, int /*rank*/,
                                int opnd_idx, int register_id)
{
    // Through readSfrByFileIndex, not readSfr: register_id is an index into the
    // SFR *file*, and this is the path a systemReg OPERAND takes.  `get $r1 =
    // $s0` arrives here, not at readFromStorage_SFR, so the file's exceptions
    // have to be honoured in both places or the fix only covers half of them.
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ctx->operands[opnd_idx].value =
        int256_fromUInt64(readSfrByFileIndex(ctx, register_id));
    ctx->operands[opnd_idx].flags = AccessNone;
}

void
Behavior_operandToRegFile_GPR(void *self, unsigned /*stage*/, int /*rank*/,
                              int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!(ctx->operands[opnd_idx].flags & AccessWrite))
        return; // not written by execute: nothing to commit
    commitGpr(ctx, register_id, ctx->operands[opnd_idx].value.dwords[0]);
}

void
Behavior_operandToRegFile_PGR(void *self, unsigned /*stage*/, int /*rank*/,
                              int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!(ctx->operands[opnd_idx].flags & AccessWrite))
        return;
    register_id *= 2;
    commitGpr(ctx, register_id + 0, ctx->operands[opnd_idx].value.dwords[0]);
    commitGpr(ctx, register_id + 1, ctx->operands[opnd_idx].value.dwords[1]);
}

void
Behavior_operandToRegFile_QGR(void *self, unsigned /*stage*/, int /*rank*/,
                              int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!(ctx->operands[opnd_idx].flags & AccessWrite))
        return;
    register_id *= 4;
    for (int i = 0; i < 4; i++)
        commitGpr(ctx, register_id + i, ctx->operands[opnd_idx].value.dwords[i]);
}

void
Behavior_operandToRegFile_SFR(void *self, unsigned /*stage*/, int /*rank*/,
                              int opnd_idx, int register_id)
{
    // No permission check and no owner-write effect: both belonged to the
    // PL-ring model ADR 0008 retired, and the regenerated behaviour asks for
    // neither.  What the write does need is an undo entry, so a trap later in
    // the bundle can discard it (ADR 0010).
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!(ctx->operands[opnd_idx].flags & AccessWrite))
        return;
    logUndoSfr(ctx, register_id);
    writeSfr(ctx->tc, register_id, ctx->operands[opnd_idx].value.dwords[0]);
}

void
Behavior_commitRegFiles(void * /*self*/)
{
    // No-op: register/storage writes are applied immediately by the
    // operandToRegFile_* / writeToStorage_* helpers (we do not use a deferred
    // commit queue). Bundle-level parallelism comes from the head micro-op's
    // operand snapshot (LvxStaticInst::prepareMicro), not from here.
}

int256_t
Behavior_readFromStorage_PC(void *self, unsigned /*stage*/, unsigned offset,
                            unsigned extent, unsigned /*size*/)
{
    // Only the whole PC is addressable.
    assert(extent <= 1 && offset == 0);
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    return int256_fromUInt64(ctx->instPC);
}

int256_t
Behavior_readFromStorage_NPC(void *self, unsigned /*stage*/, unsigned offset,
                             unsigned extent, unsigned /*size*/)
{
    assert(extent <= 1 && offset == 0);
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    return int256_fromUInt64(ctx->nextPC);
}

// Current privilege mode (PRV), the 2-bit Control storage that replaced the
// PS.PL ring field: 3 = M, 0 = U, and nothing between (ADR 0001 implements M/U
// only).
//
// Real state on the ISA object, not the constant U these two once answered with:
// Event: trap writes M and Event: return restores mstatus.MPP into it, and with
// a no-op write both were silently discarded and in_machine_mode had nothing to
// read.  It is not a misc reg because no CSR number names it.
int256_t
Behavior_readFromStorage_PRV(void *self, unsigned /*stage*/, unsigned offset,
                             unsigned extent, unsigned /*size*/)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    assert(extent <= 1 && offset == 0);
    return int256_fromUInt64(lvxIsa(ctx->tc)->privilege());
}

void
Behavior_writeToStorage_PRV(void *self, unsigned /*stage*/, unsigned offset,
                            unsigned extent, unsigned /*size*/, int256_t value)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    assert(extent <= 1 && offset == 0);
    // No undo entry: a privilege change is part of the trap transition itself,
    // which runs OUTSIDE any bundle (the event bodies have no write log), so it
    // is never a pending write of a bundle being discarded.
    lvxIsa(ctx->tc)->setPrivilege(int256_toUInt64(value) & 3);
}

// Compute Status (CS) — per-EXU status/mode bits (e.g. CS.XMF, set by the
// register-buffer instructions). SE-mode user code observes none of it: reads
// return 0 and writes are dropped.  PRV above is the one control storage this
// port makes real; CS is not modelled at all, which is part of why lvx_2's
// extension accesses -- the ones that also update CS.XMF -- are kept off the
// load/store queue (reg_operands.hh's `lsq').
int256_t
Behavior_readFromStorage_CS(void *self, unsigned /*stage*/, unsigned offset,
                            unsigned extent, unsigned /*size*/)
{
    (void)self; (void)offset; (void)extent;
    return int256_zero;
}

void
Behavior_writeToStorage_CS(void *self, unsigned /*stage*/, unsigned /*offset*/,
                           unsigned /*extent*/, unsigned /*size*/, int256_t /*value*/)
{
    (void)self;
}

// One SFR-file index, resolved to the value it actually names.
//
// The SFR *register file* and the SRS *storage* share a numbering for 505 of
// their 512 entries, which is why every constant-indexed access in the
// description now addresses SRS directly. Seven entries do not, and only a
// run-time index can land on them, so this is the one place that has to care:
//
int256_t
Behavior_readFromStorage_SFR(void *self, unsigned /*stage*/, unsigned offset,
                             unsigned extent, unsigned size)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    assert((extent * size) < 128);
    uint64_t v = 0;
    for (unsigned i = 0; i < extent; ++i)
        v = (v << (size * i)) | readSfrByFileIndex(ctx, offset + i);
    return int256_fromUInt64(v);
}

void
Behavior_writeToStorage_NPC(void *self, unsigned /*stage*/, unsigned offset,
                            unsigned extent, unsigned /*size*/, int256_t value)
{
    assert(extent <= 1 && offset == 0);
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ctx->nextPC = int256_toUInt64(value) & ~UINT64_C(0x3); // clear low 2 bits
    ctx->npcWritten = true;
}

void
Behavior_writeToStorage_SFR(void *self, unsigned /*stage*/, unsigned offset,
                            unsigned extent, unsigned size, int256_t value)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    uint64_t v = int256_toUInt64(value);
    unsigned bits = size * extent;
    if (bits < 64)
        v &= (UINT64_C(1) << bits) - 1;
    logUndoSfr(ctx, offset);
    writeSfr(ctx->tc, offset, v);
}

// SRS is the unified system-register storage introduced by the SFR->SRS
// refactor; it shares the SFR numbering (CS=4, LS=7, LE=8, LC=9, MSTATUS=169,
// MLVXLOOP=206, ...) and therefore maps onto the same misc-reg file as the _SFR
// helpers above.  Every register reads its backing store, with no exception.
//
// There used to be one: SRS 1 was PS, and this loop OR-ed PS.HLE into the value
// so hardware loops were enabled and LOOPDO did not throw.  PS is retired (ADR
// 0008) and the loop-enable bit is MLVXLOOP.HLE, which ISA::clear sets once at
// SE-mode reset -- so the bit is real storage and the read path is plain.
int256_t
Behavior_readFromStorage_SRS(void *self, unsigned /*stage*/, unsigned offset,
                             unsigned extent, unsigned size)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    assert((extent * size) < 128);
    uint64_t v = 0;
    for (unsigned i = 0; i < extent; ++i)
        v = (v << (size * i)) | readSfr(ctx->tc, offset + i);
    return int256_fromUInt64(v);
}

// AGGL.GRS: the general registers read by a *constant* index rather than
// through an operand field.  The only caller is RISC-V ECALL, whose call number
// is architecturally in x17 (a7) -- there is no operand to carry it.  The value
// read is the committed one: ECALL reads at ID, before any write of its own
// bundle, and the RV personality issues one instruction at a time anyway.
int256_t
Behavior_readFromStorage_GRS(void *self, unsigned /*stage*/, unsigned offset,
                             unsigned extent, unsigned size)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    assert(size == 64);
    // Low register first, so a future pair/quad read is r[n], r[n+1], ... --
    // readFromStorage_SRS packs the other way because its callers read one
    // register and the shift is then a no-op.
    uint64_t d[4] = { 0, 0, 0, 0 };
    panic_if(extent > 4, "LVX: AGGL.GRS extent %u (max 4)", extent);
    for (unsigned i = 0; i < extent; ++i)
        d[i] = readGpr(ctx->tc, offset + i);
    return int256_make(d[0], d[1], d[2], d[3]);
}

void
Behavior_writeToStorage_SRS(void *self, unsigned /*stage*/, unsigned offset,
                            unsigned extent, unsigned size, int256_t value)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    uint64_t v = int256_toUInt64(value);
    unsigned bits = size * extent;
    if (bits < 64)
        v &= (UINT64_C(1) << bits) - 1;
    logUndoSfr(ctx, offset);
    writeSfr(ctx->tc, offset, v);
}

// --- lvx_2 vector file access (XVR/XBR/XCR) -----------------------------------
// These load an operand slot from / commit it to the LVX vector file, mirroring
// the GPR/PGR/QGR helpers above: register_id is the file-relative index (the
// behavior bodies already subtracted the file base). XVR is 256-bit (4 XRS
// cells), XBR 128-bit (2 cells), XCR 64-bit (1 cell); lane order little-endian.

void
Behavior_operandFromRegFile_XVR(void *self, unsigned /*stage*/, int /*rank*/,
                                int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ctx->operands[opnd_idx].value = readXvr(ctx->tc, register_id);
    ctx->operands[opnd_idx].flags = AccessNone;
}

void
Behavior_operandFromRegFile_XBR(void *self, unsigned /*stage*/, int /*rank*/,
                                int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned cell = 2u * register_id;
    ctx->operands[opnd_idx].value = int256_make(
        readXrsCell(ctx->tc, cell), readXrsCell(ctx->tc, cell + 1), 0, 0);
    ctx->operands[opnd_idx].flags = AccessNone;
}

void
Behavior_operandFromRegFile_XCR(void *self, unsigned /*stage*/, int /*rank*/,
                                int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ctx->operands[opnd_idx].value =
        int256_fromUInt64(readXrsCell(ctx->tc, register_id));
    ctx->operands[opnd_idx].flags = AccessNone;
}

void
Behavior_operandToRegFile_XVR(void *self, unsigned /*stage*/, int /*rank*/,
                              int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!(ctx->operands[opnd_idx].flags & AccessWrite))
        return;
    logUndoVec(ctx, unsigned(register_id));
    writeXvr(ctx->tc, register_id, ctx->operands[opnd_idx].value);
}

void
Behavior_operandToRegFile_XBR(void *self, unsigned /*stage*/, int /*rank*/,
                              int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!(ctx->operands[opnd_idx].flags & AccessWrite))
        return;
    unsigned cell = 2u * register_id;
    logUndoVec(ctx, cell / 4u);
    writeXrsCell(ctx->tc, cell,     ctx->operands[opnd_idx].value.dwords[0]);
    writeXrsCell(ctx->tc, cell + 1, ctx->operands[opnd_idx].value.dwords[1]);
}

void
Behavior_operandToRegFile_XCR(void *self, unsigned /*stage*/, int /*rank*/,
                              int opnd_idx, int register_id)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!(ctx->operands[opnd_idx].flags & AccessWrite))
        return;
    logUndoVec(ctx, unsigned(register_id) / 4u);
    writeXrsCell(ctx->tc, register_id, ctx->operands[opnd_idx].value.dwords[0]);
}

// Run-time-indexed XRS access (the xlo/xso qindex forms, XPL* byte-lane ops):
// `offset` is an XRS cell index, and the access spans (extent*size) bits ==
// (extent*size)/64 cells from there, little-endian into the int256_t limbs.
int256_t
Behavior_readFromStorage_XVR(void *self, unsigned /*stage*/, unsigned offset,
                             unsigned extent, unsigned size)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned ncells = (extent * size + 63) / 64;
    int256_t v = int256_zero;
    for (unsigned i = 0; i < ncells && i < 4; i++)
        v.dwords[i] = readXrsCell(ctx->tc, offset + i);
    return v;
}

void
Behavior_writeToStorage_XVR(void *self, unsigned /*stage*/, unsigned offset,
                            unsigned extent, unsigned size, int256_t value)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned ncells = (extent * size + 63) / 64;
    for (unsigned i = 0; i < ncells && i < 4; i++)
        writeXrsCell(ctx->tc, offset + i, value.dwords[i]);
}

// Access byte count from the load/store byte-mask (mirrors Kalray common_load).
static unsigned
lvxAccessSize(uint32_t byteMask)
{
    if (byteMask & 0xffff0000u) return 32;
    if (byteMask & 0x0000ff00u) return 16;
    if (byteMask & 0x000000f0u) return 8;
    if (byteMask & 0x0000000cu) return 4;
    if (byteMask & 0x00000002u) return 2;
    return 1;
}

// --- 8x8 bit-matrix operators -------------------------------------------------
//
// The SBMM8* / SBMT8* family treats a 64-bit value as an 8x8 matrix of bits and
// multiplies or transposes it over GF(2), where "multiply" is AND and "add" is
// XOR.  Bit i*8+j of the matrix is row i, column j.
//
// Small, but not optional: newlib's memset uses sbmm8d to splat a byte across a
// word, and crt0 reaches memset through _REENT_INIT_PTR, so until these existed
// every hosted program died in startup on the panic stub.

// c[i] = XOR over the j where row i of A has a bit set, of b[j].  That is, the
// bits of A select which bytes of B are XORed into each byte of the result.
static inline uint64_t
lvxBitMatrixMultiply8 (uint64_t a, uint64_t b)
{
    uint64_t c = 0;
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++) {
            if (a & 0x1)
                c ^= ((b >> (j * 8)) & 0xFF) << (i * 8);
            a >>= 1;
        }
    return c;
}

// Reflect the matrix about its diagonal: bit i*8+j moves to bit j*8+i.
static inline uint64_t
lvxBitMatrixTranspose8 (uint64_t a)
{
    uint64_t b = 0;
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++) {
            if (a & 0x1)
                b ^= UINT64_C(1) << ((j * 8) + i);
            a >>= 1;
        }
    return b;
}

int256_t
Behavior__BMM_8(void * /*self*/, uint64_t opnd1, uint64_t opnd2)
{
    return int256_fromUInt64(lvxBitMatrixMultiply8(opnd1, opnd2));
}

int256_t
Behavior__BMT_8(void * /*self*/, uint64_t opnd1)
{
    return int256_fromUInt64(lvxBitMatrixTranspose8(opnd1));
}

// Atomic compare-and-swap (the ACSWAP* family).
//
// NEWVAL and EXPECTED arrive already split out of the register pair the
// instruction reads -- low half is the value to write, high half the value to
// match -- which is the same layout newlib's __lvx_swap_value_t describes.
//
// The boolcas modifier picks what comes back: 1 (the bare mnemonic) returns
// whether the swap happened, 0 (the .V form) returns the previous contents.
// GCC's compare-and-swap expander uses the former and tests the result against
// 1, so the sense here is load-bearing.
//
// Atomicity is free on AtomicSimpleCPU: the whole helper runs within one
// instruction, with nothing else executing.
int256_t
Behavior_MEM_atomic_cas(void *self, uint64_t addr, int256_t byteMask,
                        uint64_t modifier, int256_t newval, int256_t expected,
                        uint8_t /*dri*/)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned size = lvxAccessSize(byteMask.words[0]);
    bool boolcas = (modifier & 0x1) != 0;

    int256_t current = int256_zero;
    SETranslatingPortProxy proxy(ctx->tc);
    proxy.readBlob((Addr)addr, current.bytes, size);

    bool matched = std::memcmp(current.bytes, expected.bytes, size) == 0;
    if (matched)
        proxy.writeBlob((Addr)addr, newval.bytes, size);

    return boolcas ? int256_fromUInt64(matched ? 1 : 0) : current;
}

// --- the atomic read-modify-write family --------------------------------------
//
// One helper shape serves the whole AL*/AS* family: the AL* forms call these
// through an APPLY and keep the result, the AS* forms through an EFFECT and
// discard it, so implementing the operation covers both.  Every one returns the
// PREVIOUS memory contents -- "its previous value is returned into the %2".
//
// The operand and the result are the low `size` bytes; readBlob/writeBlob of
// `size` truncate for us, and the returned value is zero-filled above, which is
// what the behaviour then sign- or zero-extends as the instruction requires.
//
// Signedness lives here rather than in the caller: MIN/MAX order the operands as
// signed at the ACCESS width, so a byte 0xff is -1 and not 255, and MINU/MAXU
// order the same bits unsigned.  Sign-extending from `size` is therefore part of
// the operation, not of the load.
//
// Atomicity is free on AtomicSimpleCPU for the reason MEM_atomic_cas gives: the
// whole helper runs within one instruction, with nothing else executing.
enum class LvxAtomicOp { Add, And, Ior, Eor, Min, Max, MinU, MaxU, Dus, Swap };

static uint64_t
lvxSignExtend(uint64_t value, unsigned size)
{
    if (size >= 8) return value;
    const unsigned bits = size * 8;
    const uint64_t sign = UINT64_C(1) << (bits - 1);
    return (value ^ sign) - sign;
}

static uint64_t
lvxAtomicCompute(const void *self, LvxAtomicOp op, uint64_t old,
                 uint64_t operand, unsigned size)
{
    switch (op) {
      case LvxAtomicOp::Add:  return old + operand;
      case LvxAtomicOp::And:  return old & operand;
      case LvxAtomicOp::Ior:  return old | operand;
      case LvxAtomicOp::Eor:  return old ^ operand;
      case LvxAtomicOp::Swap: return operand;
      case LvxAtomicOp::MinU: return old < operand ? old : operand;
      case LvxAtomicOp::MaxU: return old > operand ? old : operand;
      case LvxAtomicOp::Min: {
        int64_t a = (int64_t)lvxSignExtend(old, size);
        int64_t b = (int64_t)lvxSignExtend(operand, size);
        return (uint64_t)(a < b ? a : b);
      }
      case LvxAtomicOp::Max: {
        int64_t a = (int64_t)lvxSignExtend(old, size);
        int64_t b = (int64_t)lvxSignExtend(operand, size);
        return (uint64_t)(a > b ? a : b);
      }
      case LvxAtomicOp::Dus:
        // Decrement Unsigned Saturating: subtract, and clamp at zero rather than
        // wrapping.  Both the LVX description ("Decrement Unsigned Saturating")
        // and KVX's helpers_core.h ("Atomic Decrement Unsigned Saturating") name
        // it that way; neither states the arithmetic, and the KVX tree here only
        // classifies the access (MEMORY_ACCESS_U_ATOMIC_DUS) -- the computation
        // lives in a memory subsystem that checkout does not carry.  This is the
        // reading both names admit.
        return old >= operand ? old - operand : 0;
    }
    panic("LVX: unknown atomic operation %d in %s", (int)op, lvxWhere(self));
}

static int256_t
lvxAtomicRmw(void *self, LvxAtomicOp op, uint64_t addr, int256_t byteMask,
             uint64_t operand)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned size = lvxAccessSize(byteMask.words[0]);
    if (size > 8)
        panic("LVX: %u-byte atomic read-modify-write is wider than the "
              "operation, in %s", size, lvxWhere(self));

    int256_t old = int256_zero;
    SETranslatingPortProxy proxy(ctx->tc);
    proxy.readBlob((Addr)addr, old.bytes, size);

    int256_t result =
        int256_fromUInt64(lvxAtomicCompute(self, op, int256_toUInt64(old),
                                           operand, size));
    proxy.writeBlob((Addr)addr, result.bytes, size);
    return old;
}

// The operand's declared width is the description's, not a choice made here:
// Helper.yml gives the nine arithmetic forms `arguments: [64, 256, 64, 64, 8]`
// and swap [64, 256, 64, 256, 8], so swap alone takes a container.  Matching the
// generated prototype exactly is what makes the two agree at link time.
#define LVX_ATOMIC_RMW(name, op)                                              \
int256_t                                                                      \
Behavior_MEM_atomic_##name(void *self, uint64_t addr, int256_t byteMask,      \
                           uint64_t /*modifier*/, uint64_t operand,           \
                           uint8_t /*dri*/)                                   \
{                                                                             \
    return lvxAtomicRmw(self, LvxAtomicOp::op, addr, byteMask, operand);      \
}

LVX_ATOMIC_RMW(add,  Add)
LVX_ATOMIC_RMW(and,  And)
LVX_ATOMIC_RMW(ior,  Ior)
LVX_ATOMIC_RMW(eor,  Eor)
LVX_ATOMIC_RMW(min,  Min)
LVX_ATOMIC_RMW(max,  Max)
LVX_ATOMIC_RMW(minu, MinU)
LVX_ATOMIC_RMW(maxu, MaxU)
LVX_ATOMIC_RMW(dus,  Dus)
#undef LVX_ATOMIC_RMW

int256_t
Behavior_MEM_atomic_swap(void *self, uint64_t addr, int256_t byteMask,
                         uint64_t /*modifier*/, int256_t value, uint8_t /*dri*/)
{
    return lvxAtomicRmw(self, LvxAtomicOp::Swap, addr, byteMask,
                        int256_toUInt64(value));
}

// --- RISC-V LR/SC ------------------------------------------------------------
//
// One hart on an in-order atomic CPU, so the only thing that can break a
// reservation is the program itself: there is no other agent to race, and no
// cache coherence to lose it to.  What is modelled, then, is the part the ISA
// requires and a program can observe -- an SC with no reservation, or one for a
// different address, fails -- which is what makes the usual LR/SC retry loop
// terminate rather than spin.  A multi-hart FS-lite ISS (milestone 2 of
// docs/riscv-mode.md) will have to break reservations on another hart's store;
// this is deliberately the single-hart case and nothing more.
namespace
{
// Per-thread, keyed by context id, so two threads do not share a reservation
// even though nothing yet invalidates one across them.
std::map<ContextID, Addr> rvReservation;
} // anonymous namespace

int256_t
Behavior_MEM_load_reserve(void *self, uint64_t addr, int256_t byteMask,
                          uint8_t /*modifier*/, uint8_t /*dri*/)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned size = lvxAccessSize(byteMask.words[0]);
    rvReservation[ctx->tc->contextId()] = (Addr)addr;
    int256_t result = int256_zero;
    SETranslatingPortProxy proxy(ctx->tc);
    proxy.readBlob((Addr)addr, result.bytes, size);
    return result;
}

int256_t
Behavior_MEM_store_conditional(void *self, uint64_t addr, int256_t byteMask,
                               uint8_t /*modifier*/, uint64_t value,
                               uint8_t /*dri*/)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ContextID id = ctx->tc->contextId();
    auto reserved = rvReservation.find(id);
    if (reserved == rvReservation.end() || reserved->second != (Addr)addr)
        return int256_fromUInt64(1);        // failure: rd = 1
    rvReservation.erase(reserved);          // a reservation serves one SC
    unsigned size = lvxAccessSize(byteMask.words[0]);
    SETranslatingPortProxy proxy(ctx->tc);
    proxy.writeBlob((Addr)addr, (const uint8_t *)&value, size);
    return int256_zero;                     // success: rd = 0
}

// The plain atomic load and store.  They differ from MEM_load/MEM_store only in
// bypassing the cache hierarchy, which an SE-mode functional proxy does anyway,
// so what they add here is that the AL*/AS* family can run at all.
int256_t
Behavior_MEM_atomic_load(void *self, uint64_t addr, int256_t byteMask,
                         uint64_t /*modifier*/, uint8_t /*dri*/)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned size = lvxAccessSize(byteMask.words[0]);
    int256_t result = int256_zero;
    SETranslatingPortProxy proxy(ctx->tc);
    proxy.readBlob((Addr)addr, result.bytes, size);
    return result;
}

void
Behavior_MEM_atomic_store(void *self, uint64_t addr, int256_t byteMask,
                          uint64_t /*modifier*/, uint64_t value,
                          uint8_t /*dri*/)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned size = lvxAccessSize(byteMask.words[0]);
    int256_t stored = int256_fromUInt64(value);
    SETranslatingPortProxy proxy(ctx->tc);
    proxy.writeBlob((Addr)addr, stored.bytes, size);
}

// The byte mask of an ordinary access is a contiguous run of low bits: the
// size, which is all it ever was before MASKM.  `popcount` is that size, and
// agrees with lvxAccessSize on every such value.
static inline bool
lvxLowRun(uint64_t mask)
{
    return mask != 0 && ((mask + 1) & mask) == 0;
}

// Decompose MASK into its runs of set bits, in ascending byte order.  A
// masked access transfers only the bytes its mask enables -- the point of
// masking a loop tail is that the disabled bytes are never touched, so they
// cannot fault -- and the disabled bytes of a load's destination stay zero,
// which is what "cleared" means for a register destination (lvx-mds/docs/
// Lane-masking-design.md §1.6).  A 64-bit mask has at most 32 runs.
#define LVX_MAX_BYTE_RUNS 32
struct LvxByteRun { unsigned start; unsigned length; };

static unsigned
lvxByteRuns(uint64_t mask, struct LvxByteRun *runs)
{
    unsigned count = 0, byte = 0;
    while (mask && count < LVX_MAX_BYTE_RUNS) {
        if (!(mask & 1u)) {
            unsigned skip = __builtin_ctzll(mask);
            mask >>= skip;
            byte += skip;
            continue;
        }
        // Ones until the next zero.  ~mask is zero when every remaining bit
        // is set, and __builtin_ctzll(0) is undefined, so say 64.
        uint64_t inverse = ~mask;
        unsigned run = inverse ? __builtin_ctzll(inverse) : 64;
        runs[count].start = byte;
        runs[count].length = run;
        count++;
        if (run >= 64)
            break;
        mask >>= run;
        byte += run;
    }
    return count;
}

// The `variant' modifier's encoded value decides where the access is served
// from: `.U' and `.US' carry MemoryLevel=2, so the line must not be allocated
// in the first level -- though one already there is still read, the bypass
// path snooping the L1 (Modifier.yml's note on PCR_L1CE). Which values those
// are comes from the description, as LVX_VARIANT_NOALLOC_MASK; the loads with
// no variant modifier are passed a literal 0 by the generated bodies, so they
// read as level 1 and allocate.
//
// This is the placement half of the property. The pricing half is already
// modelled -- LoadedAt=SR makes the functional unit charge 15 rather than 3
// (reg_operands.inc's varLat) -- and the two now agree by construction, since
// the L2 is tuned to exactly the 15 that SR - RR gives.
static inline Request::Flags
lvxLoadFlags(uint8_t modifier)
{
    const bool noAlloc = modifier < 8
                      && ((LVX_VARIANT_NOALLOC_MASK >> modifier) & 1);
    return noAlloc ? Request::Flags(Request::NO_ALLOCATE) : Request::Flags();
}

// `.s' and `.us' are Dismissible: the load cannot fault, so a compiler may
// hoist it above the test that guards it. Any fault it would have taken
// becomes a non-fault that loads all-zero bits -- which is what makes the
// hoist safe, since the value is only consumed when the guard passes. Which
// encoded values those are comes from the description, as
// LVX_VARIANT_DISMISS_MASK; it is 0x0a where the no-allocate mask is 0x0c,
// the two overlapping on `.us' alone.
static inline bool
lvxDismissible(uint8_t modifier)
{
    return modifier < 8 && ((LVX_VARIANT_DISMISS_MASK >> modifier) & 1);
}

int256_t
Behavior_MEM_load(void *self, uint64_t addr, int256_t byteMask,
                  uint8_t modifier, uint8_t /*dri*/)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    Addr address = (Addr)addr;
    uint64_t mask = byteMask.words[0];
    int256_t result = int256_zero;

    if (raiseDataTrigger(ctx, address, mask, /*isStore=*/false))
        return result;

    // Served through MinorCPU's load/store queue, in two passes: see
    // MemPhase (shim.hh). This is the only path on which the data cache is
    // accessed at all -- the proxy read below is functional and reaches
    // memory without the hierarchy seeing a request.
    // The disabled bytes are cleared here, not trusted to the packet: gem5's
    // byte_enable says which bytes the hierarchy must not touch, but the
    // response still carries all `size' bytes, and the disabled ones hold
    // whatever the cache line held. The functional path below starts from
    // zero and reads only the runs, so it never saw this. Until 2026-11-12
    // a MASKM'd load under minor returned the gaps unmasked (maskwiden.c's
    // 0x0F0F mask: lane 1 came back as 22, not 0).
    if (ctx->memPhase == MemComplete) {
        result = ctx->memData;
        for (unsigned i = 0; i < sizeof(result.bytes); i++)
            if (!((mask >> i) & 1))
                result.bytes[i] = 0;
        return result;
    }
    if (ctx->memPhase == MemIssue) {
        std::vector<bool> byteEnable;
        unsigned size = lvxRequestShape(mask, byteEnable);
        if (size) {
            // The fault travels out through the context, not the return
            // value, which is the loaded data. initiateMicro hands it to
            // Minor; dropping it -- which this did until 2026-10-29 -- means
            // Minor reads NoFault from initiateAcc and takes that as the
            // instruction *suppressing* the fault, so every load from an
            // unmapped address silently did nothing.
            const Fault f = ctx->xc->initiateMemRead(
                address, size, lvxLoadFlags(modifier), byteEnable);
            if (f != NoFault && lvxDismissible(modifier)) {
                ctx->memDismissed = true;
                ctx->memData = int256_zero;     // all loaded bits zero
            } else {
                ctx->memFault = f;
            }
        }
        return result;          // discarded; the MemComplete pass is the one
    }

    // Functional SE-mode read (the simple CPUs, and the atomics).
    //
    // `tryReadBlob' rather than `readBlob' so a Dismissible load can answer
    // zero where the proxy would otherwise be fatal. The translation policy
    // is the proxy's default either way, so a dismissible load returns
    // exactly what an ordinary one would wherever an ordinary one succeeds:
    // only the failure is converted.
    SETranslatingPortProxy proxy(ctx->tc);
    const bool dismiss = lvxDismissible(modifier);
    if (lvxLowRun(mask)) {
        const unsigned n = __builtin_popcountll(mask);
        if (dismiss) {
            if (!proxy.tryReadBlob(address, result.bytes, n))
                return int256_zero;
            return result;
        }
        proxy.readBlob(address, result.bytes, n);
        return result;
    }
    struct LvxByteRun runs[LVX_MAX_BYTE_RUNS];
    unsigned count = lvxByteRuns(mask, runs);
    for (unsigned i = 0; i < count; i++) {
        uint8_t *to = result.bytes + runs[i].start;
        const Addr from = address + runs[i].start;
        // All-zero on a fault, not zero for the run that faulted: the
        // architectural statement is about the loaded value, so a partially
        // mapped access dismisses whole.
        if (dismiss) {
            if (!proxy.tryReadBlob(from, to, runs[i].length))
                return int256_zero;
            continue;
        }
        proxy.readBlob(from, to, runs[i].length);
    }
    return result;
}

void
Behavior_MEM_store(void *self, uint64_t addr, int256_t byteMask,
                   uint8_t /*modifier*/, int256_t value, uint8_t /*dri*/)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    Addr address = (Addr)addr;
    uint64_t mask = byteMask.words[0];

    if (raiseDataTrigger(ctx, address, mask, /*isStore=*/true))
        return;

    // Through the queue, as for a load. A store's MemComplete pass has
    // nothing to do: writeMem took the data at MemIssue, and what comes back
    // is the acknowledgement.
    if (ctx->memPhase == MemComplete)
        return;

    // Record the write for the bundle trace (once: the issuing pass, or the
    // functional one), before it is performed.
    if (ctx->writeLog) {
        BundleWriteLog *log = ctx->writeLog;
        if (log->storeCount < BundleWriteLog::MaxStores) {
            BundleWriteLog::Store &s = log->stores[log->storeCount++];
            s.addr = address;
            s.mask = mask;
            std::memcpy(s.bytes, value.bytes, sizeof s.bytes);
        } else {
            log->storeOverflow = true;
        }
    }
    if (ctx->memPhase == MemIssue) {
        std::vector<bool> byteEnable;
        unsigned size = lvxRequestShape(mask, byteEnable);
        if (size)
            ctx->xc->writeMem(value.bytes, size, address, Request::Flags(),
                              nullptr, byteEnable);
        return;
    }

    SETranslatingPortProxy proxy(ctx->tc);
    if (lvxLowRun(mask)) {
        proxy.writeBlob(address, value.bytes, __builtin_popcountll(mask));
        return;
    }
    struct LvxByteRun runs[LVX_MAX_BYTE_RUNS];
    unsigned count = lvxByteRuns(mask, runs);
    for (unsigned i = 0; i < count; i++)
        proxy.writeBlob(address + runs[i].start, value.bytes + runs[i].start,
                        runs[i].length);
}

// Data-misalignment trap (HTO_DMIS in the ownership model, "Data MISalign
// access").  The atomics require their effective address to be a multiple of
// the access size, and since the alignment check moved into the description
// this is where that requirement lands: MDS emits
//
//     if ((address & 7) != 0) _THROW(MISALIGN, address, 8);
//
// ahead of the MEM_atomic_* call.  Before it, a misaligned atomic was simply
// performed -- SETranslatingPortProxy does not care -- so the ISS silently
// disagreed with the architecture.
//
// SE mode has no trap handler to divert to, so this stops the simulation the
// way the privilege trap above does.  Reporting the address and the required
// alignment is the point of wiring it at all: left as a generated panic stub
// it called lvx_behavior_unimpl(), which says only that some helper is
// missing.
//
// THE CAUSE IS DERIVED, not passed.  ADR 0002 requires DMIS to become 4 or 6 --
// RISC-V's load-address-misaligned and store/AMO-address-misaligned -- and the
// throw site carries only the address and the size, so the direction has to come
// from somewhere.  It comes from the opcode: lvx_reg_deps[].memWrites, which
// BE/GEM5 reads from the MEM_* helper the body calls, MEM_atomic_load against
// MEM_atomic_{cas,swap,add,...}.
//
// Not a third argument at the throw site, which was the alternative: there are
// 70 of them (64 at E1, 6 at RR) and the direction is already a property of the
// opcode, so stating it per site is the properties-versus-Behavior duplication
// this project already needs a checker for.  Deriving it means one fact, in the
// place that owns it.
//
// RISC-V puts LR at cause 4 and SC/AMO at 6, so LVX's atomic LOADS are 4 and the
// read-modify-writes are 6, which is what memWrites distinguishes.
uint64_t
lvxMisalignCause(const BehaviorContext *ctx)
{
    if (ctx->opcode < lvx_Opcode_Behavior_num
        && lvx_reg_deps[ctx->opcode].memWrites)
        return 6;   // store/AMO address misaligned
    return 4;       // load address misaligned
}

void
Behavior_throw_MISALIGN(void *self, uint64_t addr, uint8_t size)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    const uint64_t cause = lvxMisalignCause(ctx);

    // Deliver it, now that a bundle can be undone: the write log restores every
    // architectural write this bundle made, so a handler returning to mepc
    // re-executes it exactly once.  Before the undo list this had to panic --
    // ADR 0010's atomicity was unmet, and `add $r1 = $r1, 1' in an earlier
    // syllable would have added twice.
    //
    // mtval is the faulting ADDRESS and the syllable is this one's position,
    // which is what $mlvxtsp reports: mepc names the bundle, so without it a
    // handler could not tell which of two LSU slots faulted.
    // ONLY IF THERE IS SOMEWHERE TO DIVERT TO.  mtvec reads its reset value 0
    // unless the program installed a handler, and SE mode has no firmware to
    // install one -- so delivering unconditionally would send every misaligned
    // atomic to address 0, silently, where the panic below says exactly what
    // was wrong and where.  That is strictly worse than the old behaviour, and
    // tests/lvx/diff/check_misalign.sh caught it: it asserts the diagnostic,
    // and the diagnostic is the whole value of the trap for a program with no
    // handler, which today is every program but this port's own trap tests.
    //
    // Also only inside a bundle: outside one there is no write log, so nothing
    // to undo and no executeMicro to return the fault to.
    if (ctx->writeLog && readSfr(ctx->tc, misc_reg::MTVEC) != 0) {
        ctx->trapFault = std::make_shared<LvxTrapFault>(
            ctx->bundlePC, cause, addr, ctx->syllable);
        return;
    }
    // A panic only where there is nowhere to deliver to: outside a bundle (no
    // write log, so nothing to undo and no executeMicro to return the fault to)
    // or with mtvec still at its reset 0.  The trap itself is delivered above
    // -- it became deliverable when the undo list landed -- so this is the
    // no-handler case, and the diagnostic IS the architectural report for it.
    // tests/lvx/diff/check_misalign.sh asserts on this wording; keep the
    // "misaligned atomic access to 0x<addr>" phrase if it is ever reworded.
    panic("LVX: misaligned atomic access to 0x%llx at PC 0x%llx (%s): the "
          "address must be a multiple of %u; cause %llu (%s), and nothing "
          "here can take the DMIS trap (%s)",
          (unsigned long long)addr, (unsigned long long)ctx->instPC,
          lvxMnemonic(ctx->opcode), (unsigned)size, (unsigned long long)cause,
          cause == 6 ? "store/AMO address misaligned"
                     : "load address misaligned",
          ctx->writeLog ? "mtvec holds no handler"
                        : "not executing inside a bundle");
}

// mtvec's WARL: MODE is legal in {0, 1} -- direct and vectored -- and a vectored
// BASE is 256-byte aligned.
//
// The alignment is LVX's own requirement, not RISC-V's (which asks only for
// 4-byte): vectored delivery jumps to BASE + 4*cause, and with causes running to
// 63 the whole vector table has to sit inside one 256-byte block for the
// addition not to escape it.  So it is enforced only when MODE says vectored --
// a direct BASE has no table after it and needs no room.
//
// An illegal MODE keeps the old MODE rather than being masked to a legal one,
// which is the WARL convention the other legalisers follow; a misaligned
// vectored BASE is aligned DOWN, because keeping the old BASE while taking the
// new MODE would silently point the vector table at the previous handler.
uint64_t
Behavior_mtvec_legalise(void * /*self*/, uint64_t old, uint64_t written)
{
    constexpr uint64_t ModeMask = LVX_FIELD_MTVEC_MODE_MASK;
    constexpr uint64_t ModeDirect = 0;
    constexpr uint64_t ModeVectored = 1;
    // 256-byte alignment over the whole register, MODE bits included: the two
    // low bits are MODE and are preserved separately below.
    constexpr uint64_t VectoredAlign = 0xffULL;

    uint64_t value = written;

    const uint64_t mode = value & ModeMask;
    if (mode != ModeDirect && mode != ModeVectored)
        value = (value & ~ModeMask) | (old & ModeMask);

    if ((value & ModeMask) == ModeVectored)
        value = (value & ~VectoredAlign) | ModeVectored;

    return value;
}

// tdata1's WARL, the Sdtrig constraint ADR 0011 states: TYPE is legal in
// {3 icount, 6 mcontrol6} so that tinfo's constant 0x48 cannot be made to lie,
// and ACTION is 0 in both types, there being no debug mode to enter -- a
// trigger with action 1 would arm a firing that has nowhere to go.
//
// The two ACTION fields are NOT both cleared, and that is the subtle part: the
// Debug Specification places them differently -- 6 bits at [5:0] for icount,
// 4 bits at [15:12] for mcontrol6 -- and both sit inside the DATA region, which
// for mcontrol6 holds select/timing/size/execute/store/load.  Clearing icount's
// field on an mcontrol6 write would therefore zero six bits of mcontrol6's own
// configuration, silently disarming the match it was being programmed with.  So
// clear the field belonging to the type that survives legalisation.
uint64_t
Behavior_tdata1_legalise(void * /*self*/, uint64_t old, uint64_t written)
{
    namespace trig = misc_reg::trigger;

    uint64_t value = written;

    const uint64_t type = trig::typeOf(value);
    if (type != trig::TypeIcount && type != trig::TypeMcontrol6) {
        value = (value & ~LVX_FIELD_TDATA1_TYPE_MASK)
              | (old & LVX_FIELD_TDATA1_TYPE_MASK);
    }

    switch (trig::typeOf(value)) {
      case trig::TypeIcount:
        value &= ~LVX_FIELD_TDATA1_ICOUNT_ACTION_MASK;
        break;
      case trig::TypeMcontrol6:
        value &= ~LVX_FIELD_TDATA1_MCONTROL6_ACTION_MASK;
        break;
      default:
        // Reachable only if `old' itself held an illegal type, which this
        // function is the sole writer of -- so only out of reset, where tdata1
        // is 0 and type 0 is neither.  Leave the actions alone and let the
        // write stand: a type-0 trigger matches nothing.
        break;
    }

    // No dmode clear here any more: TDATA1_DMODE is hardwired 0 in the
    // description (lvx-mds f38e27d), which is the faithful reading rather than a
    // restriction -- the Debug Specification makes dmode writable only FROM
    // debug mode, and nothing enters debug mode, so there is no path to 1.
    return value;
}

// --- SE-mode system calls -----------------------------------------------------
//
// The syscall numbers and the open()-flag encoding are the target's, defined by
// lvx-newlib's libgloss in
//   newlib/libc/sys/mbr/include/mbr/lvx/scall_no.h
// and issued by libgloss/lvx-mbr/asm_syscalls.S.  Keep the two in sync: the
// numbering is deliberately kv4-v1's, and that header says so.
//
// Calling convention: arguments in r0..r7, result in r0, syscall number in the
// scall operand.  Errors are reported the way libgloss expects -- the negated
// errno as the result -- because every wrapper does
//   if (ret < 0) { errno = ret * -1; ret = -1; }
// Returning a bare -1 would set errno to 1 (EPERM) for every failure.

// Target open()/fcntl() flags (the S_* set in scall_no.h).  These are the
// target's own encoding, not the host's, and libgloss has already translated
// from newlib's O_* into them before the scall -- so translate back here.
enum LvxOpenFlags
{
    LVX_S_RDONLY   = 0x001,
    LVX_S_WRONLY   = 0x002,
    LVX_S_RDWR     = 0x004,
    LVX_S_APPEND   = 0x008,
    LVX_S_CREAT    = 0x010,
    LVX_S_TRUNC    = 0x020,
    LVX_S_EXCL     = 0x040,
    LVX_S_SYNC     = 0x080,
    LVX_S_NDELAY   = 0x100,
    LVX_S_NONBLOCK = 0x200,
    LVX_S_NOCTTY   = 0x400,
};

static int
lvxToHostOpenFlags(uint64_t f)
{
    // O_RDONLY is 0 on the host, so the access mode has to be decided rather
    // than or-ed together: RDWR wins, then WRONLY, then RDONLY.
    int hf = (f & LVX_S_RDWR)   ? O_RDWR
           : (f & LVX_S_WRONLY) ? O_WRONLY
                                : O_RDONLY;
    if (f & LVX_S_APPEND)   hf |= O_APPEND;
    if (f & LVX_S_CREAT)    hf |= O_CREAT;
    if (f & LVX_S_TRUNC)    hf |= O_TRUNC;
    if (f & LVX_S_EXCL)     hf |= O_EXCL;
    if (f & LVX_S_SYNC)     hf |= O_SYNC;
    if (f & LVX_S_NDELAY)   hf |= O_NDELAY;
    if (f & LVX_S_NONBLOCK) hf |= O_NONBLOCK;
    if (f & LVX_S_NOCTTY)   hf |= O_NOCTTY;
    return hf;
}

// Result of a host call, as libgloss wants to see it.
static int64_t
sysResult(int64_t hostRet)
{
    return hostRet < 0 ? -(int64_t)errno : hostRet;
}

static std::string
readTargetString(ThreadContext *tc, Addr addr)
{
    SETranslatingPortProxy proxy(tc);
    std::string s;
    proxy.readString(s, addr);
    return s;
}

// libgloss's stat/fstat/lstat wrappers do not pass a struct: they pass a
// uint64_t[13] and unpack it themselves (see libgloss/lvx-mbr/fstat.c), which
// keeps the target's struct stat layout out of the ISS entirely.
static void
writeStatArray(ThreadContext *tc, Addr addr, const struct stat &st)
{
    uint64_t r[13];
    r[0]  = st.st_dev;
    r[1]  = st.st_ino;
    r[2]  = st.st_mode;
    r[3]  = st.st_nlink;
    r[4]  = st.st_uid;
    r[5]  = st.st_gid;
    r[6]  = st.st_rdev;
    r[7]  = st.st_size;
    r[8]  = st.st_blksize;
    r[9]  = st.st_blocks;
    r[10] = st.st_atime;
    r[11] = st.st_mtime;
    r[12] = st.st_ctime;
    SETranslatingPortProxy proxy(tc);
    proxy.writeBlob(addr, (const uint8_t *)r, sizeof(r));
}

/* Tell an attached debugger the program exited, before the simulation ends.
 * Otherwise the socket closes under gdb and it reports "Remote connection
 * closed", which reads like a crash. */
static void
notifyGdbExit(ThreadContext *tc, int status)
{
    auto *wl = dynamic_cast<LvxISA::SEWorkload *>(tc->getSystemPtr()->workload);
    if (wl)
        wl->notifyExit(status);
}

void
Behavior_syscall(void *self, uint64_t number)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ThreadContext *tc = ctx->tc;
    uint64_t n = number;
    // kv4-v1 argument registers r0..r7.
    auto arg = [&](int i) { return (uint64_t)tc->getReg(intRegClass[i]); };
    auto ret = [&](int64_t v) { tc->setReg(intRegClass[0], (uint64_t)v); };

    switch (n) {
      case 1: { // __NR_exit
        notifyGdbExit(tc, (int)arg(0));
        exitSimLoop("target exited", (int)arg(0));
        break;
      }

      // --- file descriptors ---
      case 4: { // __NR_close(fd)
        // The guest's descriptors are the simulator's own, so closing one of
        // the standard streams would close *gem5's*.  newlib does exactly that
        // on the way out -- exit() runs the stdio cleanup, which closes stdout
        // -- and the effect was that everything after it, including gem5's own
        // "Exiting" line, vanished into a closed fd and the run looked like it
        // had silently stopped.  Report success without doing it.
        int fd = (int)arg(0);
        ret(fd <= 2 ? 0 : sysResult(::close(fd)));
        break;
      }
      case 9: { // __NR_lseek(fd, offset, whence)
        ret(sysResult(::lseek((int)arg(0), (off_t)arg(1), (int)arg(2))));
        break;
      }
      case 10: { // __NR_open(path, flags, mode)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::open(path.c_str(), lvxToHostOpenFlags(arg(1)),
                             (mode_t)arg(2))));
        break;
      }
      case 11: { // __NR_read(fd, buf, count)
        uint64_t count = arg(2);
        std::vector<uint8_t> data(count);
        ssize_t r = ::read((int)arg(0), data.data(), count);
        if (r > 0) {
            SETranslatingPortProxy proxy(tc);
            proxy.writeBlob((Addr)arg(1), data.data(), r);
        }
        ret(sysResult(r));
        break;
      }
      case 17: { // __NR_write(fd, buf, count)
        int fd = (int)arg(0);
        uint64_t count = arg(2);
        std::vector<uint8_t> data(count);
        if (count) {
            SETranslatingPortProxy proxy(tc);
            proxy.readBlob((Addr)arg(1), data.data(), count);
        }
        ret(sysResult(::write(fd, data.data(), count)));
        break;
      }
      case 19: { // __NR_isatty(fd)
        // Never fails from libgloss's point of view: 0 just means "not a tty".
        ret(::isatty((int)arg(0)));
        break;
      }
      case 28: { // __NR_dup(fd)
        ret(sysResult(::dup((int)arg(0))));
        break;
      }
      case 29: { // __NR_dup2(oldfd, newfd)
        ret(sysResult(::dup2((int)arg(0), (int)arg(1))));
        break;
      }
      case 48: { // __NR_fcntl(fd, cmd, arg)
        // F_SETFL/F_GETFL carry the target's S_* flag encoding; the rest of
        // the commands libgloss issues take a plain integer.
        int cmd = (int)arg(1);
        long a = (long)arg(2);
        if (cmd == F_SETFL)
            a = lvxToHostOpenFlags((uint64_t)a);
        ret(sysResult(::fcntl((int)arg(0), cmd, a)));
        break;
      }

      // --- stat family: results go back as uint64_t[13] ---
      case 6: { // __NR_fstat(fd, res)
        struct stat st;
        int r = ::fstat((int)arg(0), &st);
        if (r == 0)
            writeStatArray(tc, (Addr)arg(1), st);
        ret(sysResult(r));
        break;
      }
      case 14: { // __NR_stat(path, res)
        std::string path = readTargetString(tc, (Addr)arg(0));
        struct stat st;
        int r = ::stat(path.c_str(), &st);
        if (r == 0)
            writeStatArray(tc, (Addr)arg(1), st);
        ret(sysResult(r));
        break;
      }
      case 107: { // __NR_lstat(path, res)
        std::string path = readTargetString(tc, (Addr)arg(0));
        struct stat st;
        int r = ::lstat(path.c_str(), &st);
        if (r == 0)
            writeStatArray(tc, (Addr)arg(1), st);
        ret(sysResult(r));
        break;
      }

      // --- name space ---
      case 7: { // __NR_link(existing, new)
        std::string oldp = readTargetString(tc, (Addr)arg(0));
        std::string newp = readTargetString(tc, (Addr)arg(1));
        ret(sysResult(::link(oldp.c_str(), newp.c_str())));
        break;
      }
      case 8: { // __NR_unlink(path)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::unlink(path.c_str())));
        break;
      }
      case 18: { // __NR_chmod(path, mode)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::chmod(path.c_str(), (mode_t)arg(1))));
        break;
      }
      case 39: { // __NR_mkdir(path, mode)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::mkdir(path.c_str(), (mode_t)arg(1))));
        break;
      }
      case 40: { // __NR_rmdir(path)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::rmdir(path.c_str())));
        break;
      }
      case 52: { // __NR_access(path, mode)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::access(path.c_str(), (int)arg(1))));
        break;
      }
      case 54: { // __NR_chdir(path)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::chdir(path.c_str())));
        break;
      }
      case 0xfe9: { // __NR_iss_mkfifo(path, mode)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::mkfifo(path.c_str(), (mode_t)arg(1))));
        break;
      }

      // --- time ---
      case 16: { // __NR_gettimeofday(tv, tz)
        // libgloss's own _gettimeofday reads the cluster timestamp SFR instead
        // of calling this, but asm_syscalls.S still exports sc_gettimeofday.
        struct timeval tv;
        int r = ::gettimeofday(&tv, nullptr);
        if (r == 0 && arg(0)) {
            uint64_t out[2] = { (uint64_t)tv.tv_sec, (uint64_t)tv.tv_usec };
            SETranslatingPortProxy proxy(tc);
            proxy.writeBlob((Addr)arg(0), (const uint8_t *)out, sizeof(out));
        }
        ret(sysResult(r));
        break;
      }

      default:
        warn("LVX: unhandled scall #%llu (returning -ENOSYS)\n",
             (unsigned long long)n);
        ret(-ENOSYS);
        break;
    }
}

// --- RV64G environment calls (ECALL) -----------------------------------------
//
// A separate system-call interface from Behavior_syscall above, not the same
// one reached by another instruction, because all three parts of it differ:
//
//   * the ABI -- the number is in a7 (x17 = GRS 17, read by ECALL's own
//     behavior and handed to this helper), the arguments in a0..a5
//     (x10..x15), the result in a0.  Native scall carries its number as an
//     immediate and passes r0..r7, returning in r0;
//   * the NUMBERING -- a riscv64-unknown-elf newlib issues the Linux/RISC-V
//     numbers (write 64, exit 93, brk 214, and the 1024+ legacy block),
//     libgloss the kv4-v1 ones of scall_no.h;
//   * the STRUCT LAYOUTS -- SYS_fstat means the Linux riscv64 `struct stat`,
//     where libgloss's own fstat passes a uint64_t[13] it unpacks itself.
//
// Only the primitives are shared (sysResult, readTargetString).  The error
// convention is the same as the native one and as Linux's: the negated errno as
// the result, which is what riscv newlib's syscall_errno expects --
//   if (ret < 0) { errno = -ret; return -1; }
//
// Unimplemented numbers return -ENOSYS with a warning naming the number, so a
// program that needs more says so rather than failing obscurely.

// The Linux riscv64 `struct stat` (asm-generic/stat.h), 128 bytes.  Written
// field by field into a byte buffer rather than as a host struct: the host's
// layout is not the target's, and this way the offsets are the documentation.
static void
writeRvStat(ThreadContext *tc, Addr addr, const struct stat &st)
{
    uint8_t buf[128];
    std::memset(buf, 0, sizeof(buf));
    auto put64 = [&](unsigned off, uint64_t v) { std::memcpy(buf + off, &v, 8); };
    auto put32 = [&](unsigned off, uint32_t v) { std::memcpy(buf + off, &v, 4); };
    put64(0,   st.st_dev);
    put64(8,   st.st_ino);
    put32(16,  st.st_mode);
    put32(20,  st.st_nlink);
    put32(24,  st.st_uid);
    put32(28,  st.st_gid);
    put64(32,  st.st_rdev);
    //    40:  __pad1
    put64(48,  (uint64_t)st.st_size);
    put32(56,  (uint32_t)st.st_blksize);
    //    60:  __pad2
    put64(64,  (uint64_t)st.st_blocks);
    put64(72,  (uint64_t)st.st_atime);
    //    80:  st_atime_nsec
    put64(88,  (uint64_t)st.st_mtime);
    //    96:  st_mtime_nsec
    put64(104, (uint64_t)st.st_ctime);
    //   112:  st_ctime_nsec, 120: __unused[2]
    SETranslatingPortProxy proxy(tc);
    proxy.writeBlob(addr, buf, sizeof(buf));
}

// SYS_openat's flag word in the Linux/RISC-V kernel encoding, which is NOT
// newlib's own BSD-derived O_* set (there O_CREAT is 0x200, here 0x40).
//
// TO VERIFY the day a riscv64-unknown-elf toolchain is installed: compile a
// program that does open(path, O_CREAT|O_TRUNC|O_WRONLY, 0644) and check which
// bits arrive here.  If newlib sends its own values rather than the kernel's,
// this table is what changes -- the warning below is the tripwire.
enum RvOpenFlags
{
    RV_O_ACCMODE  = 0x0003,
    RV_O_CREAT    = 0x0040,
    RV_O_EXCL     = 0x0080,
    RV_O_NOCTTY   = 0x0100,
    RV_O_TRUNC    = 0x0200,
    RV_O_APPEND   = 0x0400,
    RV_O_NONBLOCK = 0x0800,
    RV_O_SYNC     = 0x1000,
    RV_O_DIRECTORY = 0x10000,
    RV_O_CLOEXEC  = 0x80000,
};

static int
rvToHostOpenFlags(uint64_t f)
{
    const uint64_t known = RV_O_ACCMODE | RV_O_CREAT | RV_O_EXCL | RV_O_NOCTTY |
                           RV_O_TRUNC | RV_O_APPEND | RV_O_NONBLOCK |
                           RV_O_SYNC | RV_O_DIRECTORY | RV_O_CLOEXEC;
    if (f & ~known)
        warn("LVX RV: open flags 0x%llx carry bits this shim does not know "
             "(0x%llx); see rvToHostOpenFlags\n",
             (unsigned long long)f, (unsigned long long)(f & ~known));

    // The access mode is a 2-bit value, not a set of bits (O_RDONLY is 0 on
    // both sides), so it is decided rather than or-ed -- as in the native
    // lvxToHostOpenFlags above.
    int hf = ((f & RV_O_ACCMODE) == 1) ? O_WRONLY
           : ((f & RV_O_ACCMODE) == 2) ? O_RDWR
                                       : O_RDONLY;
    if (f & RV_O_CREAT)     hf |= O_CREAT;
    if (f & RV_O_EXCL)      hf |= O_EXCL;
    if (f & RV_O_NOCTTY)    hf |= O_NOCTTY;
    if (f & RV_O_TRUNC)     hf |= O_TRUNC;
    if (f & RV_O_APPEND)    hf |= O_APPEND;
    if (f & RV_O_NONBLOCK)  hf |= O_NONBLOCK;
    if (f & RV_O_SYNC)      hf |= O_SYNC;
    if (f & RV_O_DIRECTORY) hf |= O_DIRECTORY;
    if (f & RV_O_CLOEXEC)   hf |= O_CLOEXEC;
    return hf;
}

void
Behavior_rv_syscall(void *self, uint64_t number)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    ThreadContext *tc = ctx->tc;
    // RISC-V calling convention: a0..a5 = x10..x15 = GRS 10..15, result in a0.
    auto arg = [&](int i) { return (uint64_t)tc->getReg(intRegClass[10 + i]); };
    auto ret = [&](int64_t v) { tc->setReg(intRegClass[10], (uint64_t)v); };

    switch (number) {
      // --- process ---
      case 93:    // SYS_exit(status)
      case 94: {  // SYS_exit_group(status)
        notifyGdbExit(tc, (int)arg(0));
        exitSimLoop("target exited", (int)arg(0));
        break;
      }

      // --- file descriptors ---
      case 57: {  // SYS_close(fd)
        // As in the native path: the guest's descriptors are the simulator's
        // own, so closing a standard stream would close gem5's.  newlib does
        // exactly that in its exit-time stdio cleanup.
        int fd = (int)arg(0);
        ret(fd <= 2 ? 0 : sysResult(::close(fd)));
        break;
      }
      case 62: {  // SYS_lseek(fd, offset, whence)
        ret(sysResult(::lseek((int)arg(0), (off_t)arg(1), (int)arg(2))));
        break;
      }
      case 63: {  // SYS_read(fd, buf, count)
        uint64_t count = arg(2);
        std::vector<uint8_t> data(count);
        ssize_t r = ::read((int)arg(0), data.data(), count);
        if (r > 0) {
            SETranslatingPortProxy proxy(tc);
            proxy.writeBlob((Addr)arg(1), data.data(), r);
        }
        ret(sysResult(r));
        break;
      }
      case 64: {  // SYS_write(fd, buf, count)
        uint64_t count = arg(2);
        std::vector<uint8_t> data(count);
        if (count) {
            SETranslatingPortProxy proxy(tc);
            proxy.readBlob((Addr)arg(1), data.data(), count);
        }
        ret(sysResult(::write((int)arg(0), data.data(), count)));
        break;
      }
      case 56: {  // SYS_openat(dirfd, path, flags, mode)
        // newlib's _open passes AT_FDCWD; anything else would need openat on
        // the host with a translated descriptor, which nothing issues yet.
        std::string path = readTargetString(tc, (Addr)arg(1));
        int dirfd = (int)arg(0);
        if (dirfd != -100 /* AT_FDCWD */) {
            warn("LVX RV: openat with dirfd %d (not AT_FDCWD) is unsupported\n",
                 dirfd);
            ret(-ENOSYS);
            break;
        }
        ret(sysResult(::open(path.c_str(), rvToHostOpenFlags(arg(2)),
                             (mode_t)arg(3))));
        break;
      }
      case 1024: { // SYS_open(path, flags, mode) -- the legacy number
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::open(path.c_str(), rvToHostOpenFlags(arg(1)),
                             (mode_t)arg(2))));
        break;
      }
      case 25: {  // SYS_fcntl(fd, cmd, arg)
        int cmd = (int)arg(1);
        long a = (long)arg(2);
        if (cmd == F_SETFL)
            a = rvToHostOpenFlags((uint64_t)a);
        ret(sysResult(::fcntl((int)arg(0), cmd, a)));
        break;
      }

      // --- stat family: the Linux riscv64 struct stat ---
      case 80: {  // SYS_fstat(fd, statbuf)
        struct stat st;
        int r = ::fstat((int)arg(0), &st);
        if (r == 0)
            writeRvStat(tc, (Addr)arg(1), st);
        ret(sysResult(r));
        break;
      }
      case 1038: { // SYS_stat(path, statbuf)
        std::string path = readTargetString(tc, (Addr)arg(0));
        struct stat st;
        int r = ::stat(path.c_str(), &st);
        if (r == 0)
            writeRvStat(tc, (Addr)arg(1), st);
        ret(sysResult(r));
        break;
      }
      case 1039: { // SYS_lstat(path, statbuf)
        std::string path = readTargetString(tc, (Addr)arg(0));
        struct stat st;
        int r = ::lstat(path.c_str(), &st);
        if (r == 0)
            writeRvStat(tc, (Addr)arg(1), st);
        ret(sysResult(r));
        break;
      }

      // --- file system ---
      case 1025: { // SYS_link(existing, new)
        std::string from = readTargetString(tc, (Addr)arg(0));
        std::string to = readTargetString(tc, (Addr)arg(1));
        ret(sysResult(::link(from.c_str(), to.c_str())));
        break;
      }
      case 1026: { // SYS_unlink(path)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::unlink(path.c_str())));
        break;
      }
      case 1030: { // SYS_mkdir(path, mode)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::mkdir(path.c_str(), (mode_t)arg(1))));
        break;
      }
      case 1033: { // SYS_access(path, mode)
        std::string path = readTargetString(tc, (Addr)arg(0));
        ret(sysResult(::access(path.c_str(), (int)arg(1))));
        break;
      }
      case 17: {  // SYS_getcwd(buf, size)
        std::vector<char> buf(arg(1) ? arg(1) : 1);
        if (::getcwd(buf.data(), buf.size()) == nullptr) {
            ret(-errno);
        } else {
            SETranslatingPortProxy proxy(tc);
            proxy.writeBlob((Addr)arg(0), (const uint8_t *)buf.data(),
                            std::strlen(buf.data()) + 1);
            ret((int64_t)(std::strlen(buf.data()) + 1));
        }
        break;
      }

      // --- heap ---
      case 214: { // SYS_brk(addr)
        // Linux brk: a request of 0 queries the current break, and the result
        // is always the break *after* the call (the old one if it could not
        // move), which is what newlib's _sbrk compares against.  gem5's
        // MemState does the page mapping and the bookkeeping.
        auto *p = tc->getProcessPtr();
        Addr cur = p->memState->getBrkPoint();
        Addr req = (Addr)arg(0);
        if (req != 0 && req != cur)
            p->memState->updateBrkRegion(cur, req);
        ret((int64_t)p->memState->getBrkPoint());
        break;
      }

      // --- identity: a single-hart SE-mode process, as the machine ID CSRs say ---
      case 172: ret(100); break;        // SYS_getpid
      case 174: case 175: ret(0); break; // SYS_getuid / SYS_geteuid
      case 176: case 177: ret(0); break; // SYS_getgid / SYS_getegid

      // --- time ---
      case 169: { // SYS_gettimeofday(tv, tz)
        struct timeval tv;
        int r = ::gettimeofday(&tv, nullptr);
        if (r == 0 && arg(0)) {
            // struct timeval on riscv64: two 64-bit longs.
            uint64_t out[2] = { (uint64_t)tv.tv_sec, (uint64_t)tv.tv_usec };
            SETranslatingPortProxy proxy(tc);
            proxy.writeBlob((Addr)arg(0), (const uint8_t *)out, sizeof(out));
        }
        ret(sysResult(r));
        break;
      }
      case 1062: { // SYS_time(tloc)
        time_t t = ::time(nullptr);
        if (arg(0)) {
            uint64_t v = (uint64_t)t;
            SETranslatingPortProxy proxy(tc);
            proxy.writeBlob((Addr)arg(0), (const uint8_t *)&v, sizeof(v));
        }
        ret((int64_t)t);
        break;
      }

      default:
        warn("LVX RV: unhandled ecall #%llu (returning -ENOSYS)\n",
             (unsigned long long)number);
        ret(-ENOSYS);
        break;
    }
}

void
Behavior_branch_info(void * /*self*/, uint8_t /*a*/, uint64_t /*b*/)
{
    // Branch-prediction hint from control-flow instructions; no effect here.
}

void
Behavior_invalpfb(void * /*self*/)
{
    // LOOPDO's hardware-loop prefetch-buffer invalidate. The ISS has no such
    // buffer (the loop-back is driven from LS/LE/LC in static_inst.cc), so this
    // is a functional no-op.
}

// Conditional-branch / conditional-move predicate (CB/CBX/CMOVE...).  opnd1 is
// the 4-bit `bcucond` modifier code, opnd2 the register value it tests against
// zero.  Semantics mirror ../epi-csw/lao/LAO/kvx/Behavior.c:Behavior_bcucond_;
// the code order is the Modifier.yml `bcucond` member order (D* are 64-bit
// tests, W* are 32-bit tests of the low word).
bool
Behavior_bcucond(void *self, uint8_t opnd1, uint64_t opnd2)
{
    int64_t v = (int64_t)opnd2;
    switch (opnd1) {
      case  0: return v <  0;            // DLTZ
      case  1: return v >= 0;            // DGEZ
      case  2: return v <= 0;            // DLEZ
      case  3: return v >  0;            // DGTZ
      case  4: return v == 0;            // DEQZ
      case  5: return v != 0;            // DNEZ
      case  6: return (v & 1) != 0;      // ODD
      case  7: return (v & 1) == 0;      // EVEN
      case  8: return (int32_t)v <  0;   // WLTZ
      case  9: return (int32_t)v >= 0;   // WGEZ
      case 10: return (int32_t)v <= 0;   // WLEZ
      case 11: return (int32_t)v >  0;   // WGTZ
      case 12: return (int32_t)v == 0;   // WEQZ
      case 13: return (int32_t)v != 0;   // WNEZ
      default:
        panic("LVX: unknown bcucond code %d in %s", (int)opnd1,
              lvxWhere(self));
    }
}

// Memory ordering.
//
// AtomicSimpleCPU executes one instruction at a time, in program order, against
// memory directly: there is no store buffer to drain and no reordering to
// prevent, so ordering is already stronger than any fence could ask for.  These
// become real work only for an out-of-order or multi-core timing model.
void
Behavior_MEM_fence(void * /*self*/, uint8_t /*accesses*/)
{
}

void
Behavior_barrier(void * /*self*/)
{
}

// The RISC-V FENCE.  Its two arguments are the predecessor and successor
// ordering sets (the `ordering' modifier: I/O/R/W in each), which is more than
// the native MEM_fence says -- and still nothing to do here, for the same
// reason: AtomicSimpleCPU executes one instruction at a time, in program order,
// against memory that has no reordering to constrain.
void
Behavior_MEM_rv_fence(void * /*self*/, uint8_t /*pred*/, uint8_t /*succ*/)
{
}

// FENCE.I, which makes the hart's own stores visible to its instruction fetch.
// There is nothing to invalidate: the ISS decodes from memory on every fetch,
// so self-modifying code is already coherent here.  (MEM_i1invals, the native
// one, takes an address; this is the whole cache.)
void
Behavior_MEM_i1inval(void * /*self*/)
{
}

// Guarded execution prefix.
//
// GUARD sits in a BCU slot and predicates other units of the same bundle:
// ACTIVATE is a mask of the execution units it guards, numbered from the first
// unit after the two BCUs, so bit 0 is ALU0.  It only records the decision --
// LvxStaticInst::execute applies it, because suppression has to skip the
// guarded syllables' execute phase, not just their commit: a store performs its
// memory write during execute.
//
// Nothing here checks that the guarded units exist in this bundle; a mask bit
// naming an empty slot simply matches no syllable.
void
Behavior_guard(void *self, uint8_t bcucond, uint64_t argument, uint8_t activate)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!ctx->predication)
        return;   // standalone instruction, no bundle to predicate
    if (!Behavior_bcucond(self, bcucond, argument))
        ctx->predication->suppressMask |= activate;
}

// Masked execution prefixes.
//
// MASKS and MASKM sit in a BCU slot and name, in ACTIVATE, the units of this
// bundle whose lanes (MASKS) or bytes (MASKM) are enabled by the register they
// read.  Like GUARD they only record: the units themselves apply it when they
// commit, because what a mask bit MEANS depends on the instruction -- one lane
// of `faddwq` is four bytes, one lane of `addbx` is one, and one bit of a
// masked `lq` is one byte (lvx-mds/docs/Lane-masking-design.md §1.4).
//
// LANETODO is the modifier: bit 0 is the polarity (.mf/.mfd complement the
// mask), bit 1 distributes successive slices across the activated units in
// ascending order, for the two halves of a composite.  Applying the polarity
// here means a consumer never has to.
static void
recordMask(void *self, uint8_t lanetodo, uint64_t argument, uint8_t activate)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    if (!ctx->predication)
        return;   // standalone instruction, no bundle to mask
    bool complement = (lanetodo & 0x1) != 0;
    bool distribute = (lanetodo & 0x2) != 0;
    uint64_t enables = complement ? ~argument : argument;
    unsigned index = 0;
    for (unsigned bit = 0; bit < BundlePredication::MaxUnits; bit++) {
        if (!((activate >> bit) & 1u))
            continue;
        ctx->predication->masked[bit] = true;
        ctx->predication->enables[bit] = enables;
        ctx->predication->slice[bit] = distribute ? index : 0;
        index++;
    }
}

void
Behavior_masks(void *self, uint8_t lanetodo, uint64_t argument, uint8_t activate)
{
    recordMask(self, lanetodo, argument, activate);
}

void
Behavior_maskm(void *self, uint8_t lanetodo, uint64_t argument, uint8_t activate)
{
    recordMask(self, lanetodo, argument, activate);
}

// The byte enables this access must apply: what a MASKM of this bundle named
// for this unit, or all ones when there is none -- which is every access in a
// bundle without a MASKM, so this is the answer the whole ISA gave before
// masking existed and the reason adding the call changed nothing.
//
// The result is ANDed by the instruction with the constant for its own size
// (`MEM.load(address, 0xFFFF & bytemask, ...)`), so returning more bits than
// the access has is harmless.
//
// MASKM has no composites -- a 512-bit access is one instruction, not two --
// so `slice` is not consulted: .mtd/.mfd on a MASKM are reserved.
uint32_t
Behavior_maskbytes(void *self)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned bit = ctx->maskUnit;
    if (!ctx->predication || bit >= BundlePredication::MaxUnits ||
        !ctx->predication->masked[bit])
        return ~uint32_t{0};
    return (uint32_t)ctx->predication->enables[bit];
}

// Whether lane INDEX of an instruction with COUNT lanes is enabled: what a
// MASKS of this bundle named for this unit, or true when there is none.  The
// lane count comes from the instruction because only it knows -- one lane of
// `faddwq` is four bytes and one of `addbx` is one -- and it is also what
// places the slice under .mtd/.mfd, where successive slices of the mask go to
// the activated units in ascending order, each slice as wide as that unit's
// own lane count (lvx-mds/docs/Lane-masking-design.md §1.2, §1.4).
bool
Behavior_lanemask(void *self, uint8_t index, uint8_t count)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    unsigned bit = ctx->maskUnit;
    if (!ctx->predication || bit >= BundlePredication::MaxUnits ||
        !ctx->predication->masked[bit])
        return true;
    unsigned lane = ctx->predication->slice[bit] * count + index;
    return lane < 64 && ((ctx->predication->enables[bit] >> lane) & 1u) != 0;
}

// mstatus's WARL: in MPP, M and U are the only legal values, so 1 (S) and 2
// (reserved) keep the old.  ADR 0001 implements M/U only -- S is anticipated in
// the shapes and not in the modes -- so a write of 1 must not stick, or an mret
// would return to a privilege that does not exist.
//
// Only MPP is constrained.  The rest of mstatus is either plain storage, or a
// field the description hardwires (UXL, SXL, SD and, since ADR 0007's
// amendment, nothing else), and a hardwired field needs no legaliser: the
// description's own `hardwired' keeps it.
uint64_t
Behavior_mstatus_mpp_legalise(void * /*self*/, uint64_t old, uint64_t written)
{
    constexpr uint64_t MppMask = LVX_FIELD_MSTATUS_MPP_MASK;
    const uint64_t mpp =
        (written & MppMask) >> LVX_FIELD_MSTATUS_MPP_SHIFT;
    if (mpp == 0 || mpp == 3)
        return written;                       // U or M: legal
    return (written & ~MppMask) | (old & MppMask);
}

// Whether the current privilege is M.  The one access condition a CSR number's
// own bits cannot express: bits [9:8] give the lowest privilege that may touch
// the number, but "readable from below only while a gate field is set" -- which
// is what mcounteren does for the unprivileged counter shadows -- needs the
// current mode as well.
//
// The CSR dispatch has been calling this on every gated arm since the
// read-only-by-number work, so it was a reachable stub: a `csrrw' to cycle or
// any hpmcounter panicked rather than checking anything.
bool
Behavior_in_machine_mode(void *self)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    return lvxIsa(ctx->tc)->privilege() == 3;
}

// mip, assembled from the three machine interrupt input PINS rather than from
// storage: software cannot write it, which is why the description gives it
// `derived' and no register (ADR 0002 -- the implemented interrupts are 3 MSI,
// 7 MTI and 11 MEI, and the custom range above 16 is reserved and empty).
//
// The pins live on the ISA because nothing in SE mode drives them yet: there is
// no CLINT, and a timer or a software interrupt has nowhere to come from.  A
// test drives them directly, which is what makes the interrupt path testable
// before a platform exists.
uint64_t
Behavior_mip_from_pins(void *self)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    return lvxIsa(ctx->tc)->interruptPins();
}

// `rfe' -- RISC-V mret, spelled rfe in the LVX encoding (ADR 0004: there is no
// RISC-V assembler for native code, so the native encoding keeps its own system
// opcodes).
//
// The whole transition is Event: return, stated in the description beside trap
// entry rather than here: trap entry writes seven things and this restores a
// subset, and nothing would check the pairing if each were written separately.
// This project has twice been bitten by one layout in two places -- jmpbuf.h
// was two hand-encoded copies, and two disassemblers could disagree -- and a
// register restored one short is silent.  So: mstatus.MIE from MPIE, MPIE set,
// PRV from MPP, MPP cleared, MLVXLOOP.HLE from HLPE, and NPC from mepc.
//
// The NPC write lands on this syllable's context, which is how every BCU
// transfer redirects, so finishBundle picks it up with no special case: rfe is
// a BCU opcode and the redirect is an ordinary one.
void
Behavior_rfe(void *self)
{
    BehaviorContext *ctx = static_cast<BehaviorContext *>(self);
    lvx_event_return(ctx, /*processor*/ nullptr);
}

// SRHPC is a privilege-level saved-PC register updated on return; it has no
// effect on SE-mode user execution (cf. branch_info).
void
Behavior_srhpc_update(void * /*self*/)
{
}

// GET reads an SFR: the value is already loaded from the SFR file by the
// behavior, and `get` returns it unchanged.
//
// It used to subtract the fields the running ring was not privileged enough to
// see, and the four Behavior_*_check_access entry points beside it used to make
// the permission check; ADR 0008 retired the ring model and the regenerated
// behaviour calls none of them (see the note where that walk used to live).
// `get` survives because the description still routes an SFR read through it --
// restricted since the privileged rework to the registers the onlygetReg class
// holds, which is 48 of the 512 addresses.
int256_t
Behavior_get(void * /*self*/, uint16_t /*sfr*/, uint64_t value)
{
    return int256_fromUInt64(value);
}

// Integer comparison (COMP*).  opnd1 is the `intcomp` modifier code, opnd2/opnd3
// the two values.  Semantics mirror ../epi-csw/lao/LAO/kvx/Behavior.c:
// Behavior_intcomp_NN_; the code order is the Modifier.yml `intcomp` member
// order.  Signed vs unsigned per code; width per the _32/_64 entry point.
static inline bool
lvxIntcomp(const void *self, int code, int64_t sa, int64_t sb,
           uint64_t ua, uint64_t ub)
{
    switch (code) {
      case  0: return sa <  sb;             // LT
      case  1: return sa >= sb;             // GE
      case  2: return ua <  ub;             // LTU
      case  3: return ua >= ub;             // GEU
      case  4: return sa == sb;             // EQ
      case  5: return sa != sb;             // NE
      case  6: return (ua & ub) != 0;       // ANY
      case  7: return (ua & ub) == 0;       // NONE
      case  8: return sa <= sb;             // LE
      case  9: return sa >  sb;             // GT
      case 10: return ua <= ub;             // LEU
      case 11: return ua >  ub;             // GTU
      default: panic("LVX: unknown intcomp code %d in %s", code,
                     lvxWhere(self));
    }
}

bool
Behavior_intcomp_64(void *self, uint8_t code, uint64_t a, uint64_t b)
{
    return lvxIntcomp(self, code, (int64_t)a, (int64_t)b, a, b);
}

bool
Behavior_intcomp_32(void *self, uint8_t code, uint64_t a, uint64_t b)
{
    return lvxIntcomp(self, code, (int32_t)a, (int32_t)b,
                      (uint32_t)a, (uint32_t)b);
}

bool
Behavior_intcomp_16(void *self, uint8_t code, uint16_t a, uint16_t b)
{
    return lvxIntcomp(self, code, (int16_t)a, (int16_t)b, a, b);
}

bool
Behavior_intcomp_8(void *self, uint8_t code, uint8_t a, uint8_t b)
{
    return lvxIntcomp(self, code, (int8_t)a, (int8_t)b, a, b);
}

// The 128-bit compare (COMPQ): the operands arrive in a 256-bit container
// holding the quad word in its low 128 bits, and NOTHING EXTENDS THEM -- COMPQ's
// Behavior reads argument2/argument3 raw, unlike NEGQ's which wraps them in
// SX.128. That is not an omission in the description: the helper is width-named,
// so interpreting its own width is its job, exactly as intcomp_32 casts its
// uint64_t container to int32_t/uint32_t and intcomp_8 to int8_t/uint8_t.
//
// So the signed relations must sign-extend from bit 127 before comparing at the
// container's width, and the unsigned ones must mask to it. Without the
// extension a negative __int128 read as a large positive and every signed
// relation involving one was wrong: `-1 < 1' was false, `1 > -1' was false.
// Latent until 2026-10-12, because COMPQ had no user -- lvx-gcc builds a
// 128-bit comparison out of 64-bit pieces and lvx-llvm did the same until it
// was taught to emit COMPQ, which is what found this.
bool
Behavior_intcomp_128(void *self, uint8_t code, int256_t a, int256_t b)
{
    const int256_t as = int256_sx(a, 128), bs = int256_sx(b, 128);
    const int256_t au = int256_zx(a, 128), bu = int256_zx(b, 128);
    int s = int256_cmp(as, bs), u = int256_cmpu(au, bu);
    switch (code) {
      case  0: return s <  0;                          // LT
      case  1: return s >= 0;                          // GE
      case  2: return u <  0;                          // LTU
      case  3: return u >= 0;                          // GEU
      case  4: return s == 0;                          // EQ
      case  5: return s != 0;                          // NE
      case  6: return int256_cmpu(int256_and(au, bu), int256_zero) != 0; // ANY
      case  7: return int256_cmpu(int256_and(au, bu), int256_zero) == 0; // NONE
      case  8: return s <= 0;                          // LE
      case  9: return s >  0;                          // GT
      case 10: return u <= 0;                          // LEU
      case 11: return u >  0;                          // GTU
      default: panic("LVX: unknown intcomp code %d in %s", code,
                     lvxWhere(self));
    }
}

// The per-lane condition of the LANES* selects (Modifier.yml `lanecond`):
// a test of one lane against zero, the same eight tests as bcucond's D*
// group, at the lane's width.
static inline bool
lvxLanecond(const void *self, int code, int64_t v)
{
    switch (code) {
      case 0: return v <  0;          // LTZ
      case 1: return v >= 0;          // GEZ
      case 2: return v <= 0;          // LEZ
      case 3: return v >  0;          // GTZ
      case 4: return v == 0;          // EQZ
      case 5: return v != 0;          // NEZ
      case 6: return (v & 1) != 0;    // ODD
      case 7: return (v & 1) == 0;    // EVEN
      default: panic("LVX: unknown lanecond code %d in %s", code,
                     lvxWhere(self));
    }
}

bool
Behavior_lanecond_8(void *self, uint8_t code, uint8_t lane)
{
    return lvxLanecond(self, code, (int8_t)lane);
}

bool
Behavior_lanecond_16(void *self, uint8_t code, uint16_t lane)
{
    return lvxLanecond(self, code, (int16_t)lane);
}

bool
Behavior_lanecond_32(void *self, uint8_t code, uint32_t lane)
{
    return lvxLanecond(self, code, (int32_t)lane);
}

bool
Behavior_lanecond_64(void *self, uint8_t code, uint64_t lane)
{
    return lvxLanecond(self, code, (int64_t)lane);
}

// DTOUCHL, the cache-line prefetch: a hint with no architectural effect, and
// nothing to do for a simulator without caches in the loop.
void
Behavior_MEM_dtouchl(void * /*self*/, uint64_t /*address*/)
{
}

// CCB fused compare-and-branch (Modifier.yml `ccbcomp`): a single 4-bit field
// packs both the relation (same LT/GE/LTU/GEU/EQ/NE/ANY/NONE order as
// intcomp's first 8 codes) and the operand width (codes 0-7 = double/64-bit,
// 8-15 = word/32-bit, i.e. code & 8 selects width, code & 7 selects relation).
bool
Behavior_ccbcomp(void *self, uint8_t code, uint64_t a, uint64_t b)
{
    if (code & 8)
        return lvxIntcomp(self, code & 7, (int32_t)a, (int32_t)b,
                          (uint32_t)a, (uint32_t)b);
    return lvxIntcomp(self, code & 7, (int64_t)a, (int64_t)b, a, b);
}

// Tail-mask lane predicate (TAILD).  opnd1 is the `lanecount` modifier code, so
// the lane count is 1 << code (.V1 through .V128); opnd2 is the index, opnd3 the
// lane number, opnd4 the bound.  A lane at or above the count is inactive,
// which is what clears the mask bits above the lane count -- the convention
// popcount and the any/all-active tests rely on.
//
// Unsigned throughout: TAILD is the unsigned exclusive prefix, and an index and
// a trip count are both non-negative.  The index-plus-lane sum is formed at 65
// bits so it cannot wrap at the top of the range and turn on a lane that should
// be off; that widening is the whole reason this is a helper rather than an ADD
// in the Behavior.
//
// Note .V128 asks for 128 lanes but the destination is one GPR, so the behavior
// only ever offers 64 lanes and .V128 comes out equal to .V64.
bool
Behavior_tailcomp(void *self, uint8_t lanecount, uint64_t index,
                  uint8_t lane, uint64_t bound)
{
    if (lanecount > 7)
        panic("LVX: unknown lanecount code %d in %s", lanecount,
              lvxWhere(self));
    if (lane >= (1u << lanecount))
        return false;
    return (uint128_t)index + lane < (uint128_t)bound;
}

} // extern "C"
