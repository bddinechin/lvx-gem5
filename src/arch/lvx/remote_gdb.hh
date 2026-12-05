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
 * KNOWN BUG, not in this file: the first single step after a breakpoint trap
 * makes no progress.  Minimal reproduction --
 *
 *     validation/gdb-iss.sh prog.elf -ex 'break main' -ex continue \
 *         -ex 'p/x $pc' -ex stepi -ex 'p/x $pc' -ex stepi -ex 'p/x $pc'
 *
 * gives the same PC twice and only then advances; every later step is fine.
 * It is NOT the breakpoint re-firing -- GDBMisc shows the breakpoint removed
 * before the step, which is gdb's own z0/s/Z0/c sequence working correctly.
 * It is the ordering between gem5's commit-count stepping and the LVX bundle
 * PC: the breakpoint PCEvent fires before the instruction at that PC commits,
 * `s' then schedules the step at getCurrentInstCount() + 1, and that count is
 * reached by the commit of the very instruction we are standing on -- whose
 * bundle PCState has not advanced yet, because a bundle's PC advances when its
 * last microop retires.  So the trap reports the pre-advance PC.
 *
 * The cost is one wasted resume per breakpoint stop, and it is why
 * gdb.base/break.exp has 28 failures against the lvx-iss-gdb board: each "run
 * until X" in a chain lands one breakpoint behind.  The fix belongs in the
 * CPU/PCState interaction rather than here, which is why it has not been made
 * blind -- that is the same ordering the timing model depends on.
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
 * spc, ev, ea_pl0, es_pl0, syo and ev_pl0 by name in the description, so this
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

    { "ps",      "uint64", LVX_SFR_PS },      /* processor status            */
    { "ra",      "code_ptr", LVX_SFR_RA },    /* return address              */
    { "ls",      "code_ptr", LVX_SFR_LS },    /* hardware-loop start         */
    { "le",      "code_ptr", LVX_SFR_LE },    /* hardware-loop end           */
    { "lc",      "uint64", LVX_SFR_LC },      /* hardware-loop count         */
    { "spc",     "code_ptr", LVX_SFR_SPC },   /* saved PC                    */
    { "ev",      "uint64", LVX_SFR_EV },      /* exception vector            */
    { "ea_pl0",  "uint64", LVX_SFR_EA_PL0 },  /* exception address, PL0      */
    { "es_pl0",  "uint64", LVX_SFR_ES_PL0 },  /* exception syndrome, PL0     */
    { "syo",     "uint64", LVX_SFR_SYO },     /* system owner                */
    { "ev_pl0",  "uint64", LVX_SFR_EV_PL0 },  /* exception vector, PL0       */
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
