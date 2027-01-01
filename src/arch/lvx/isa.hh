/*
 * LVX ISA support for gem5.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The BaseISA implementation: the misc-reg (SRS) file, the privilege and
 * trigger state, the hardware-loop fetch redirect, and the per-thread pool of
 * bundle-execution contexts the syllables of a bundle share.
 */

#ifndef __ARCH_LVX_ISA_HH__
#define __ARCH_LVX_ISA_HH__

#include <array>
#include <vector>

#include "arch/generic/isa.hh"
#include "arch/lvx/pcstate.hh"
#include "arch/lvx/regs/int.hh"
#include "arch/lvx/regs/misc.hh"
#include "arch/lvx/shim.hh"
#include "base/logging.hh"
#include "base/types.hh"
#include "cpu/reg_class.hh"

namespace gem5
{

struct LvxISAParams;

namespace LvxISA
{

class RemoteGDB;

class ISA : public BaseISA
{
  protected:
    std::vector<RegVal> miscRegFile;

    // The bundles with execution state alive on this thread: the operand
    // snapshot a bundle's syllables share, plus the predication and write-log
    // state that make a bundle parallel rather than a short sequence. See
    // BundleExec (shim.hh) for why it is here and not on the StaticInst.
    //
    // More than one is needed only because a memory access can outlive its
    // bundle's commit.  completeMicro re-runs the opcode's behaviour against
    // the context initiateMicro took -- it deliberately does NOT call
    // prepareMicro again, which would read registers younger syllables have
    // since written -- so a bundle that retires with an access still in flight
    // (MinorCPU's executeMemRefsRetireOnSend) has to keep its context until
    // the response lands.  Without that retirement exactly one slot is ever in
    // use and this is the single BundleExec it replaces.
    //
    // Sized to the LSQ's transfers queue: that bounds how many accesses can be
    // outstanding, so it bounds how many bundles can be waiting for one.
    static constexpr unsigned NumBundleExec = 32;
    BundleExec _bundleExec[NumBundleExec];
    // Slots holding a bundle whose accesses have not all completed, oldest
    // first, and the slot the currently executing bundle owns.
    unsigned _bundleOrder[NumBundleExec] = {};
    unsigned _bundleInUse = 0;
    unsigned _bundleCur = 0;

    // Current privilege, the 2-bit PRV Control storage: 3 = M, 0 = U, nothing
    // between (ADR 0001 implements M/U only).  Real state rather than the
    // constant U it was, because Event: trap writes M and Event: return
    // restores mstatus.MPP into it -- with a no-op write both were silently
    // discarded, and in_machine_mode had nothing to read.
    //
    // Reset is M: a core comes up in machine mode.  SE mode then runs user code
    // in it, which is a divergence SE mode already has everywhere (it is its own
    // firmware), and harmless while no check consults PRV.
    RegVal prv = 3;

    struct Trigger { RegVal tdata1 = 0; RegVal tdata2 = 0; };

  public:
    struct PendingWatch
    { bool armed = false; Addr address = 0; unsigned slot = 0; };

  private:
    RemoteGDB *_debugger = nullptr;
    PendingWatch _pendingWatch;

    // The eight Sdtrig triggers.  tselect selects one and tdata1/tdata2 are
    // windows onto it (misc_reg::trigger); the shim's readSfr/writeSfr do the
    // windowing, because the generated behaviour reaches CSRs through
    // readMiscRegNoEffect and never through readMiscReg.
    std::array<Trigger, misc_reg::trigger::NumTriggers> triggers;

  public:
    // The three machine interrupt input pins, in mip's own bit positions: MSI 3,
    // MTI 7, MEI 11.  Not storage -- mip is derived and software cannot write
    // it -- and nothing drives them in SE mode, there being no CLINT.  A test
    // raises them directly, which is what makes interrupt delivery testable
    // before a platform exists.
    RegVal pins = 0;
    uint64_t postPins = 0;
    Tick postTick = 0;

    // The pending-and-enabled machine interrupt, or ~0u for none.
    //
    // mip is derived from the pins and has no storage (ADR 0002); mie is a real
    // CSR; and mstatus.MIE gates only while running IN M -- an M-mode interrupt
    // is always taken in a less privileged mode, which is the RISC-V rule and
    // why U-mode code cannot mask the machine timer.  Priority is RISC-V's own:
    // external, then software, then timer.
    unsigned pendingInterrupt() const;

    RegVal interruptPins() const { return pins; }
    void setInterruptPins(RegVal p) { pins = p; }

    RegVal privilege() const { return prv; }
    void setPrivilege(RegVal p) { prv = p; }

    Trigger &triggerAt(unsigned i) { return triggers[i]; }
    const Trigger &triggerAt(unsigned i) const { return triggers[i]; }

    // The gdb stub, when one has armed a watchpoint.
    //
    // WHY THE ISA HOLDS THIS.  The eight comparators serve two masters: guest
    // M-mode code, whose trigger raises a breakpoint exception, and a debugger,
    // whose trigger must halt to the debugger instead.  ADR 0011 declined
    // mcontrol6.action=1 -- this core has no debug mode -- so the distinction
    // cannot live in tdata1, and the memory path needs to make it without
    // including remote_gdb.hh.  A pointer here is the narrowest coupling that
    // works: set by the stub when it arms its first watchpoint, and read only
    // on a path a comparator has already matched.
    //
    // It is simulator plumbing, not architectural state: no instruction can
    // read it, and guest code reading tdata1 sees an ordinary armed trigger --
    // which is also what guest code sees on hardware with an external debug
    // module attached.
    void setDebugger(RemoteGDB *g) { _debugger = g; }
    RemoteGDB *debugger() const { return _debugger; }

    // A debugger watchpoint that has tripped and not yet been reported.
    //
    // AFTER TIMING, AND THAT IS THE OPPOSITE OF THE GUEST TRIGGER, for a reason
    // that only looks inconsistent.  A guest trigger raises an architectural
    // trap, so it must fire BEFORE the access: a trap discards the bundle's
    // pending writes and a store already in memory is not among them, memory
    // having no undo.  A debugger watchpoint raises nothing -- it lets the
    // bundle finish and halts at the next boundary -- so it needs no undo and
    // can report AFTER, which is what gdb's resume model requires.
    //
    // Before timing hangs gdb outright: it stops at the storing bundle, the
    // write has not happened, the user continues, the same bundle runs, the
    // same trigger fires, forever.  Measured as a 300-second timeout before
    // this was split from the guest path.
    PendingWatch &pendingWatch() { return _pendingWatch; }

    // The executing bundle's context.  Everything but completeMicro wants
    // this one.
    BundleExec &bundleExec() { return _bundleExec[_bundleCur]; }

    // Take a slot for a bundle that is starting.  Reuses the current one in
    // the common case -- nothing outstanding, so nothing to preserve -- which
    // is why a configuration without retirement never touches a second slot.
    BundleExec &beginBundleExec()
    {
        if (!_bundleExec[_bundleCur].retained) {
            _bundleExec[_bundleCur].live = false;
            return _bundleExec[_bundleCur];
        }
        // The current slot has an access in flight, so it has to be kept.
        // Record it as outstanding and take a free one.
        //
        // Bounds FIRST: incrementing before knowing a slot is free wrote past
        // _bundleOrder when the pool was exhausted, and a corrupted array is a
        // segfault somewhere else entirely -- it surfaced in Execute::issue.
        panic_if(_bundleInUse >= NumBundleExec,
                 "LVX: bundle-execution slots exhausted (%u retained)",
                 _bundleInUse);
        _bundleOrder[_bundleInUse++] = _bundleCur;
        for (unsigned i = 0; i < NumBundleExec; i++) {
            if (!_bundleExec[i].retained && i != _bundleCur) {
                _bundleCur = i;
                _bundleExec[i].live = false;
                return _bundleExec[i];
            }
        }
        // Cannot happen: Execute only retires an access while
        // bundleExecSpare() says a slot is free, and the pool is as deep as
        // the transfers queue.  A panic rather than a wrong answer, like the
        // be.live check in prepareMicro.
        panic("LVX: no free bundle-execution slot (%u in use)", _bundleInUse);
    }

    // May a bundle retire with an access still in flight?  Execute asks before
    // retiring one, so exhaustion costs memory-level parallelism rather than
    // correctness.
    bool bundleExecSpare() const
    {
        unsigned used = _bundleInUse + 1;   // the current slot
        return used < NumBundleExec;
    }

    // The context whose access completes next.  Responses are delivered in the
    // order the LSQ was given them, so that is the oldest slot still waiting;
    // when nothing has been retired this is the executing bundle itself.
    BundleExec &completingBundleExec()
    {
        if (_bundleInUse)
            return _bundleExec[_bundleOrder[0]];
        return _bundleExec[_bundleCur];
    }

    // One of the executing bundle's accesses has been retired ahead of its
    // response: its snapshot must survive until that access completes.
    void retainBundleExec() { _bundleExec[_bundleCur].retained++; }

    // For instrumentation only: which slot each rule picks, and how many are
    // retained.  The pool's behaviour is inferred from an ordering rule, and
    // these are what let a trace show the rule's choices rather than its
    // premises.
    unsigned currentSlot() const { return _bundleCur; }
    unsigned retainedCount() const { return _bundleInUse; }
    unsigned completingSlot() const
    { return _bundleInUse ? _bundleOrder[0] : _bundleCur; }

    // That access has completed.  Releases the slot once the bundle has none
    // retained and is no longer executing.  A retired access cannot be
    // squashed -- retirement happens AT commit -- so completion is the only
    // way out and a retained slot cannot leak.
    void releaseBundleExec(BundleExec &be)
    {
        panic_if(!be.retained, "LVX: releasing a bundle with nothing retained "
                               "(pc %#x)", be.base);
        if (--be.retained != 0)
            return;

        // Unlink wherever it sits, not only at the head.  Releases are
        // normally in order, but a slot that reached zero anywhere else and
        // was left in the list would never be reclaimed, and the pool would
        // fill up and then overflow.
        for (unsigned i = 0; i < _bundleInUse; i++) {
            if (&_bundleExec[_bundleOrder[i]] != &be)
                continue;

            for (unsigned j = i + 1; j < _bundleInUse; j++)
                _bundleOrder[j - 1] = _bundleOrder[j];
            _bundleInUse--;
            return;
        }
    }

    using Params = LvxISAParams;

    ISA(const Params &p);

    // An armed execute trigger matching this address, or ~0u for none.
    unsigned matchingExecuteTrigger(Addr addr) const;

    // The same for a DATA access: an armed mcontrol6 trigger whose LOAD or
    // STORE bit matches the direction and whose tdata2 falls within the bytes
    // touched.  ~0u for none.
    unsigned matchingDataTrigger(Addr addr, unsigned bytes, bool isStore) const;

    PCStateBase *
    newPCState(Addr new_inst_addr = 0) const override
    {
        return new PCState(new_inst_addr);
    }

    void clear() override;

    // The loop engine's back edge: when the sequentially-next fetch address
    // reaches LE and the count has further trips to run, fetch continues at
    // LS.  No instruction branches -- LOOPDO merely loaded LS/LE/LC -- so
    // the fetch engine takes this edge itself and it costs nothing, which is
    // the whole point of a hardware loop against a rotated branch loop.
    //
    // LvxStaticInst::execute performs the same redirect architecturally;
    // this one only tells *fetch* in advance, so the stream is already where
    // it belongs and the timing model sees a correctly predicted branch
    // rather than a surprise worth a pipeline refill.
    //
    // LC here is the committed count, which lags fetch: near the end of a
    // loop fetch may take the edge once or twice too often and be squashed
    // on exit.  That is one refill per loop execution instead of one per
    // trip, and erring this way is right -- the alternative is a fetch-side
    // copy of LC that has to be unwound on every squash.
    bool fetchRedirect(PCStateBase &next_pc) const override;

    RegVal readMiscRegNoEffect(RegIndex idx) const override;
    RegVal readMiscReg(RegIndex idx) override;
    void setMiscRegNoEffect(RegIndex idx, RegVal val) override;
    void setMiscReg(RegIndex idx, RegVal val) override;

    bool inUserMode() const override { return true; } // SE mode
    void copyRegsFrom(ThreadContext *src) override;
};

} // namespace LvxISA
} // namespace gem5

#endif // __ARCH_LVX_ISA_HH__
