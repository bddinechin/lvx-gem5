/*
 * LVX ISA support for gem5 — the remote GDB stub.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * This is the ISS half of debugging an LVX program: it lets lvx-mbr-gdb
 * attach to a running gem5 and read registers, memory and the PC.  The gdb
 * half is the tdep in lvx-binutils (gdb/lvx-tdep.c), and the two meet at a
 * target description this stub serves over qXfer:features:read.
 *
 * ONE LIST, NOT TWO.  A gdb stub has to keep the layout of its `g' packet and
 * the register order in its XML in agreement, and the usual way that is done
 * -- gem5's own RISC-V stub included -- is a comment asking the next person to
 * keep a packed struct and a hand-written .xml in sync.  Here both come out of
 * gdbRegs[] below: the packet is the registers in that order, and the XML is
 * printed from the same array, so a register cannot be added to one and
 * forgotten in the other.
 *
 * The SFR numbers are not written here either.  They come from
 * lvx_registers.h, which MDS generates from Register.table, so the stub reads
 * the same numbering the ISS executes against and gdb's own generated tdep was
 * built from.
 *
 * A GDB SINGLE STEP IS A BUNDLE, not a syllable.  What gem5 commits on this
 * target is one syllable of a bundle, and a bundle's PCState advances only
 * when its last syllable retires -- so a one-commit step that lands
 * mid-bundle reports the bundle's own PC, which gdb reads as a step that did
 * not move.  The visible cost was one wasted resume per breakpoint stop (gdb
 * removes the breakpoint, steps off it, reinserts, continues), and with it 28
 * of gdb.base/break.exp's tests, each "run until X" in a chain landing one
 * breakpoint behind.  singleStep() below re-arms while the microPC is
 * non-zero, so a step always ends on a bundle boundary.
 */
#ifndef __ARCH_LVX_REMOTE_GDB_HH__
#define __ARCH_LVX_REMOTE_GDB_HH__

#include <cstdint>
#include <string>
#include <vector>

#include "arch/lvx/regs/int.hh"
#include "arch/lvx/regs/misc.hh"
#include "base/remote_gdb.hh"
#include "cpu/reg_class.hh"

namespace gem5
{

class System;
class ThreadContext;

namespace LvxISA
{

namespace gdb_regs
{

/* One register as gdb sees it.  `sfr' is the MDS SFR number for the special
 * registers and NotAnSfr for the ones that are not SFRs at all (the GPRs, and
 * the PC -- which is Control storage in the behavior, held in gem5's PCState
 * rather than in the misc-reg file). */
constexpr RegIndex NotAnSfr = ~(RegIndex)0;

struct Reg
{
    const char *name;
    const char *type;  /* a gdb builtin type name, for the XML */
    RegIndex sfr;
};

/* The GPRs come first, r0..r63, because that is the order the ABI and the
 * tdep's pseudo registers (the aligned pairs and quads) read them in; then the
 * PC; then the special registers.
 *
 * The special ones are not a selection of favourites: gdb's lvx_gdbarch_init
 * ERRORS OUT unless it can find each of r0, r12, r13, pc, ps, ra, ls, le, lc,
 * spc, ev, ea_pl0, es_pl0 and ev_pl0 by name in the description, so this
 * is that list.  The whole SRS space is 512 registers, nearly all unnamed and
 * unmodelled in SE mode; serving all of them would make every `g' packet 4 KB
 * of mostly zeros.  A privileged register that SE mode does not model reads as
 * whatever its storage holds, which is zero -- honest, and visibly so in gdb.
 */
#define LVX_GDB_GPRS \
    X(r0) X(r1) X(r2) X(r3) X(r4) X(r5) X(r6) X(r7) \
    X(r8) X(r9) X(r10) X(r11) X(r12) X(r13) X(r14) X(r15) \
    X(r16) X(r17) X(r18) X(r19) X(r20) X(r21) X(r22) X(r23) \
    X(r24) X(r25) X(r26) X(r27) X(r28) X(r29) X(r30) X(r31) \
    X(r32) X(r33) X(r34) X(r35) X(r36) X(r37) X(r38) X(r39) \
    X(r40) X(r41) X(r42) X(r43) X(r44) X(r45) X(r46) X(r47) \
    X(r48) X(r49) X(r50) X(r51) X(r52) X(r53) X(r54) X(r55) \
    X(r56) X(r57) X(r58) X(r59) X(r60) X(r61) X(r62) X(r63)

inline constexpr Reg regs[] = {
#define X(r) { #r, "uint64", NotAnSfr },
    LVX_GDB_GPRS
#undef X
    /* r12 is the stack pointer and r13 the frame pointer, but gdb learns that
     * from the tdep (set_gdbarch_sp_regnum), not from a type here. */

    { "pc",      "code_ptr", NotAnSfr },

    { "ra",      "code_ptr", LVX_SFR_RA },    /* return address              */
    { "cs",      "uint64", LVX_SFR_CS },      /* compute status / FP flags   */
    { "ls",      "code_ptr", LVX_SFR_LS },    /* hardware-loop start         */
    { "le",      "code_ptr", LVX_SFR_LE },    /* hardware-loop end           */
    { "lc",      "uint64", LVX_SFR_LC },      /* hardware-loop count         */

    /* Six registers used to follow -- ps, spc, ev, ea_pl0, es_pl0, ev_pl0 --
     * and all six are retired with the PL-ring model (ADR 0008): the processor
     * status, the saved PC, and the per-ring exception vector/address/syndrome
     * banks.  Their replacements are CSRs (mstatus, mepc, mcause, mtval,
     * mtvec), which are not exposed here yet: they have no dwarfId, so the
     * generated tdep does not name them either, and inventing a numbering on
     * one side alone is how the two descriptions come to disagree.  Exposing
     * them is Gate B, together with the privilege the debugger would need to
     * read them.
     *
     * `cs` is new in their place and is not a replacement for any of them: it
     * carries the FP status flags, it has always had a dwarfId, and SE-mode FP
     * programs are the stub's main user. */
};

inline constexpr size_t NumRegs = sizeof(regs) / sizeof(regs[0]);

/* The GPRs are the first int_reg::NumArchRegs entries, which the register
 * cache relies on when it copies them in one loop. */
static_assert(NumRegs > int_reg::NumArchRegs,
              "the register list must hold the GPRs and then some");

} // namespace gdb_regs

class RemoteGDB : public BaseRemoteGDB
{
  public:
    RemoteGDB(System *_system, ListenSocketConfig _listen_config)
        : BaseRemoteGDB(_system, _listen_config), regCache(this)
    {}

    /* Tell an attached debugger that the program exited, with its status.
     * Called from the syscall shim's exit path before the simulation ends --
     * see remote_gdb.cc. */
    void notifyExit(int status);

  protected:
    bool acc(Addr addr, size_t len) override;

    BaseGdbRegCache *gdbRegs() override { return &regCache; }

    /* Without this gdb never asks for a target description, and without a
     * description gdb's LVX tdep takes its dummy-register branch: one nameless
     * register, no GPRs, no pseudo pairs or quads.  That is what "attaching
     * works but there are no registers" looks like. */
    std::vector<std::string> availableFeatures() const override
    { return {"qXfer:features:read+"}; }

    bool getXferFeaturesRead(const std::string &annex,
                             std::string &output) override;

    /* Every LVX syllable is four bytes, and a breakpoint replaces one. */
    bool checkBpKind(size_t kind) override { return kind == 4; }

    /* Z2/Z3/Z4 -- a watchpoint goes into the Sdtrig trigger bank, so gdb drives
     * the same eight comparators guest M-mode code drives through tdata1/tdata2
     * (ADR 0011's argument for eight uniform triggers over 4+4: a debugger may
     * want six breakpoints and two watchpoints, or the reverse).
     *
     * WHAT A WATCH COVERS, stated because it is narrower than gdb's request.
     * gdb asks for a RANGE -- `Z2 addr,len' -- and mcontrol6's comparator holds
     * ONE address, so a trigger is armed at `addr' and fires when an access
     * covers that address.  Whole-object watches therefore work, because an
     * access to an object touches its base; a write to a field ABOVE the base
     * that does not also touch the base is missed.  Covering the range
     * properly needs mcontrol6's NAPOT `match' mode, which this port does not
     * implement, and spending one of eight triggers per byte is not an
     * alternative.  lvxWatchLenCovered() is where that would change. */
    bool insertHardWatch(Addr addr, size_t kind, char type) override;
    bool removeHardWatch(Addr addr, size_t kind, char type) override;

  public:
    /* WHICH TRIGGERS BELONG TO THE DEBUGGER, and why that has to be recorded
     * outside the architecture.
     *
     * A guest-armed trigger raises a breakpoint EXCEPTION to M-mode: ADR 0011
     * makes mcontrol6.action WARL accepting 0 only, because this core has no
     * debug mode to enter.  A gdb-armed one must do the other thing -- halt to
     * the debugger -- and that is not an architectural behaviour at all, it is
     * the simulator's own debug channel.  Real hardware distinguishes them with
     * action=1; here the distinction cannot live in tdata1 without inventing
     * the debug mode the ADR declined, so it lives in the stub.
     *
     * The consequence is deliberate: guest code that reads tdata1 sees an
     * ordinary armed trigger and cannot tell a debugger is watching, which is
     * also true of hardware with an external debug module. */
    bool ownsTrigger(unsigned slot) const
    { return slot < 8 && (gdbTriggers & (1u << slot)); }

    /* The stop reply gdb wants for this slot: watch/rwatch/awatch by the Z
     * packet that armed it. */
    const char *watchKindFor(unsigned slot) const
    {
        switch (slot < 8 ? gdbWatchType[slot] : '2') {
          case '3': return "rwatch";
          case '4': return "awatch";
          default:  return "watch";
        }
    }

  protected:
    uint8_t gdbTriggers = 0;
    char gdbWatchType[8] = {};

    /* Finish the instruction before telling gdb the step is done -- see the
     * head of this file. */
    void singleStep() override;
    void setSingleStep() override;

    /* Where the step in progress began, and how many times it has been
     * re-armed.  The bound is a safety net: a bundle is at most
     * LVX_MAXBUNDLEWORDS syllables, so a step that keeps arriving nowhere is
     * a bug elsewhere and must not become an endless resume loop. */
    Addr stepStartPc = 0;
    unsigned stepRearms = 0;
    static constexpr unsigned MaxStepRearms = 19;

    class LvxGdbRegCache : public BaseGdbRegCache
    {
      public:
        using BaseGdbRegCache::BaseGdbRegCache;

        /* The `g' packet is exactly gdb_regs::regs, in order, 64 bits each.
         * Not a named struct: naming the fields would be a second copy of the
         * list, and the whole point here is that there is only one. */
        uint64_t regs[gdb_regs::NumRegs];

        char *data() override { return (char *)regs; }
        size_t size() const override { return sizeof(regs); }
        void getRegs(ThreadContext *tc) override;
        void setRegs(ThreadContext *tc) const override;
        const std::string name() const override { return "lvx"; }
    } regCache;
};

} // namespace LvxISA
} // namespace gem5

#endif // __ARCH_LVX_REMOTE_GDB_HH__
