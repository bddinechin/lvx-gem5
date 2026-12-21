/*
 * LVX architectural traps as gem5 Faults.
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright (C) 2026 Liesme Tech.
 * Benoît Dupont de Dinechin (benoit.dinechin@gmail.com).
 */
#ifndef __ARCH_LVX_FAULTS_HH__
#define __ARCH_LVX_FAULTS_HH__

#include <memory>

#include "arch/lvx/behavior_iface.hh"
#include "arch/lvx/pcstate.hh"
#include "arch/lvx/shim.hh"
#include "cpu/thread_context.hh"
#include "sim/faults.hh"

namespace gem5
{
namespace LvxISA
{

// An architectural trap, delivered the way gem5 delivers every other fault:
// returned from the instruction and invoked by the CPU.
//
// WHY A FAULT AND NOT A FETCH REDIRECT.  The first attempt raised traps from
// ISA::fetchRedirect, on the reasoning that a trap is "redirect before the
// bundle executes" and the hardware loop already redirects there.  Two things
// make that wrong, and neither is visible from the ISA header:
//
//  - the ATOMIC CPU never calls fetchRedirect.  Only Minor's Fetch2 does, so a
//    trap raised there does not exist on the default CPU model;
//  - Minor's caller is not a general redirect.  fetchEngineRedirect marks the
//    instruction predicted-taken and then runs loop-buffer capture and replay
//    keyed on (ls = target, le = inst->pc + size).  It IS the hardware-loop
//    mechanism, specialised end to end; a trap target fed into it is
//    meaningless.
//
// A Fault is the mechanism gem5 already has for "this instruction did not
// complete, the architecture takes over", and both CPU models invoke it.
//
// The STATE TRANSITION is not written here.  invoke() calls Event: trap, which
// is the description's own statement compiled -- mepc, mcause, mtval,
// mstatus.MPIE/MPP/MIE, $mlvxtsp, the hardware-loop enable pair, and the
// redirect to mtvec with its MODE bits cleared.  This class only supplies the
// context and copies the resulting next PC into the thread.
class LvxTrapFault : public FaultBase
{
  protected:
    Addr _pc;             // the bundle that did not execute; becomes mepc
    uint64_t _cause;      // mcause[5:0]
    uint64_t _tval;       // mtval
    uint64_t _syllable;   // $mlvxtsp.SYL, the faulting syllable in the bundle

  public:
    LvxTrapFault(Addr pc, uint64_t cause, uint64_t tval, uint64_t syllable = 0)
        : _pc(pc), _cause(cause), _tval(tval), _syllable(syllable)
    {}

    const char *name() const override { return "LVX trap"; }

    void
    invoke(ThreadContext *tc, const StaticInstPtr &inst = nullStaticInstPtr)
        override
    {
        // A trap runs outside any syllable, so: no write log, which is the
        // defined "plain writes" case, and no predication.
        BehaviorContext ctx;
        ctx.tc = tc;
        ctx.instPC = _pc;
        ctx.nextPC = _pc;

        lvx_event_trap(&ctx, /*processor*/ nullptr, _cause, _tval, _syllable);

        std::unique_ptr<PCStateBase> pc(tc->pcState().clone());
        pc->as<PCState>().set(ctx.nextPC);
        tc->pcState(*pc);
    }
};

// A DEBUGGER's watchpoint, which is not an architectural trap at all.
//
// It exists because the two kinds of trigger have to do different things.  A
// guest-armed mcontrol6 raises a breakpoint exception to M-mode -- ADR 0011
// makes action WARL accepting 0 only, this core having no debug mode.  A
// gdb-armed one must halt to the debugger, which is the simulator's own
// channel and no part of the ISA: no mepc, no mcause, no privilege change,
// nothing a guest can observe.
//
// WHY IT IS A FAULT RATHER THAN AN IMMEDIATE CALL.  BaseRemoteGDB::trap()
// enters the gdb command loop and blocks there, so it must run at a safe
// point; gem5's own HardBreakpoint only ever calls it from a PCEvent.  Raising
// it as a fault means executeMicro rolls the bundle back and returns it, and
// invoke() then runs at a bundle boundary with no half-executed syllable --
// which is also what makes the Sdtrig "before" timing hold for a debugger
// watchpoint: the access that tripped it has not happened, so the user sees
// memory as it was.
class LvxWatchFault : public FaultBase
{
  protected:
    Addr _pc;              // the bundle that did not execute; gdb resumes here
    Addr _address;         // the data address gdb is told about
    unsigned _slot;        // which trigger, for watch/rwatch/awatch

  public:
    LvxWatchFault(Addr pc, Addr address, unsigned slot)
        : _pc(pc), _address(address), _slot(slot)
    {}

    const char *name() const override { return "LVX debugger watchpoint"; }

    void invoke(ThreadContext *tc,
                const StaticInstPtr &inst = nullStaticInstPtr) override;
};

// An accepted interrupt.  Separate from LvxTrapFault because the state
// transition differs in four ways that ADR 0010 forces rather than chooses:
// mepc is the NEXT bundle's PC (an interrupt is taken BETWEEN bundles, so the
// interrupted bundle retired), mcause sets bit 63, mtval is 0, and $mlvxtsp is
// not written because no syllable faulted.  All four live in Event: interrupt.
//
// Taken between bundles is also why this needs no bundle undo: nothing is part
// way through.  That is the same property the execute trigger has, and the
// reason both were implementable before the write log existed.
class LvxInterruptFault : public FaultBase
{
  protected:
    uint64_t _cause;

  public:
    explicit LvxInterruptFault(uint64_t cause) : _cause(cause) {}

    const char *name() const override { return "LVX interrupt"; }

    void
    invoke(ThreadContext *tc, const StaticInstPtr &inst = nullStaticInstPtr)
        override
    {
        BehaviorContext ctx;
        ctx.tc = tc;
        // mepc is the next bundle's PC, which for an interrupt taken between
        // bundles is the PC the thread is about to execute -- so instPC and the
        // NPC the event reads are both the current thread PC.
        ctx.instPC = tc->pcState().instAddr();
        ctx.nextPC = tc->pcState().instAddr();

        lvx_event_interrupt(&ctx, /*processor*/ nullptr, _cause);

        std::unique_ptr<PCStateBase> pc(tc->pcState().clone());
        pc->as<PCState>().set(ctx.nextPC);
        tc->pcState(*pc);
    }
};

} // namespace LvxISA
} // namespace gem5

#endif // __ARCH_LVX_FAULTS_HH__
