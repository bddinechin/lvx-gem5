/*
 * LVX ISA support for gem5.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * DRAFT (Phase 1) — minimal BaseISA implementation to reach a first link.
 */

#include "arch/lvx/isa.hh"

#include "arch/lvx/pcstate.hh"
#include "arch/lvx/regs/misc.hh"
#include "arch/lvx/regs/vec.hh"
#include "cpu/thread_context.hh"
#include "params/LvxISA.hh"

namespace gem5
{
namespace LvxISA
{

namespace
{
// Empty placeholders for register classes LVX does not model yet (scalar
// milestone). gem5 indexes _regClasses by RegClassType, so every type must have
// an entry, in enum order: Int, Float, Vec, VecElem, VecPred, Mat, CC, Misc.
// The Vec class is the real LVX vector file (XVR/XBR/XCR); see regs/vec.hh.
constexpr RegClass floatRegClass(FloatRegClass, FloatRegClassName, 0, debug::LvxRegs);
constexpr RegClass vecElemClass(VecElemClass, VecElemClassName, 0, debug::LvxRegs);
constexpr RegClass vecPredRegClass(VecPredRegClass, VecPredRegClassName, 0, debug::LvxRegs);
constexpr RegClass matRegClass(MatRegClass, MatRegClassName, 0, debug::LvxRegs);
constexpr RegClass ccRegClass(CCRegClass, CCRegClassName, 0, debug::LvxRegs);
} // anonymous namespace

ISA::ISA(const Params &p) : BaseISA(p, "lvx")
{
    _regClasses.push_back(&intRegClass);
    _regClasses.push_back(&floatRegClass);
    _regClasses.push_back(&vecRegClass);
    _regClasses.push_back(&vecElemClass);
    _regClasses.push_back(&vecPredRegClass);
    _regClasses.push_back(&matRegClass);
    _regClasses.push_back(&ccRegClass);
    _regClasses.push_back(&miscRegClass);

    miscRegFile.resize(misc_reg::NumRegs, 0);
    clear();
}

void
ISA::clear()
{
    std::fill(miscRegFile.begin(), miscRegFile.end(), 0);

    // MLVXLOOP.HLE resets to 0 because M-mode firmware is what enables hardware
    // loops for U-mode code (ADR 0003).  SE mode has no firmware, so the ISS is
    // it: enable them here, once, and every read of the bit afterwards goes to
    // ordinary storage.  This is the one place SE mode stands in for M-mode.
    miscRegFile[misc_reg::MLVXLOOP] = misc_reg::hwloop::SE_MODE_MLVXLOOP;

    // mstatus.FS the same way, and for the same reason.  FS resets to Off
    // (2026-12-18: firmware enables it), and while it is Off an RV64G FP
    // instruction *and* any LVX instruction naming r32-r63 raise illegal
    // instruction -- half the general register file, because the RISC-V FP
    // registers ARE native general registers (ADR 0007).  SE mode has no
    // firmware, so the ISS is it.
    //
    // The Off trap is not implemented yet, so nothing faults today; setting FS
    // here is what keeps that true when it lands, rather than a change that has
    // to be remembered then.
    miscRegFile[misc_reg::MSTATUS] |= misc_reg::fpstate::SE_MODE_MSTATUS_FS;
}

// An armed execute trigger whose address matches, or ~0u for none.
//
// mcontrol6 only: an icount trigger counts instructions rather than matching an
// address, and has no business here.  `execute' is the bit that says the trigger
// watches instruction fetch rather than a data access, which is what makes this
// the right place to test it.
unsigned
ISA::matchingExecuteTrigger(Addr addr) const
{
    namespace trig = misc_reg::trigger;
    for (unsigned i = 0; i < trig::NumTriggers; i++) {
        const Trigger &t = triggers[i];
        if (trig::typeOf(t.tdata1) != trig::TypeMcontrol6)
            continue;
        if (!(t.tdata1 & trig::Mcontrol6Execute))
            continue;
        if (t.tdata2 != addr)
            continue;
        return i;
    }
    return ~0u;
}

bool
ISA::fetchRedirect(PCStateBase &next_pc) const
{
    // Triggers come FIRST, and before any syllable of this bundle has run.
    //
    // That ordering is the whole reason an execute trigger is the cheapest trap
    // to implement: writes apply immediately in this port (commitRegFiles is a
    // no-op by design), so a trap raised from the execute path would leave
    // earlier syllables' writes standing -- which ADR 0010's bundle atomicity
    // forbids, because a handler returning to mepc re-executes the bundle and
    // `add $r1 = $r1, 1' adds twice.  Here nothing has been written yet, so the
    // write buffer is not a prerequisite.
    //
    // Before the hardware loop, too: a trigger on the loop-back target must fire
    // rather than be overwritten by the redirect to LS.
    const unsigned fired = matchingExecuteTrigger(next_pc.instAddr());
    if (fired != ~0u) {
        // A trap outside any instruction, so a local context with no write log,
        // which is the defined "plain writes" case.  instPC is what the event
        // records as mepc: the bundle that did NOT execute, which is this one.
        BehaviorContext ctx;
        ctx.tc = tc;
        ctx.instPC = next_pc.instAddr();
        ctx.nextPC = next_pc.instAddr();
        lvx_event_trap(&ctx, /*processor*/ nullptr,
                       /*cause*/ 3,                      // breakpoint
                       /*tval*/ next_pc.instAddr(),
                       /*syllable*/ 0);
        next_pc.as<PCState>().set(ctx.nextPC);
        return true;
    }

    if (!misc_reg::hwloop::enabled(readMiscRegNoEffect(misc_reg::MLVXLOOP)))
        return false;
    if (next_pc.instAddr() != readMiscRegNoEffect(misc_reg::LE))
        return false;
    if (readMiscRegNoEffect(misc_reg::LC) <= 1)
        return false;
    next_pc.as<PCState>().set(readMiscRegNoEffect(misc_reg::LS));
    return true;
}

RegVal
ISA::readMiscRegNoEffect(RegIndex idx) const
{
    return miscRegFile[idx];
}

RegVal
ISA::readMiscReg(RegIndex idx)
{
    return readMiscRegNoEffect(idx);
}

void
ISA::setMiscRegNoEffect(RegIndex idx, RegVal val)
{
    miscRegFile[idx] = val;
}

void
ISA::setMiscReg(RegIndex idx, RegVal val)
{
    setMiscRegNoEffect(idx, val);
}

void
ISA::copyRegsFrom(ThreadContext *src)
{
    for (auto &id : intRegClass)
        tc->setReg(id, src->getReg(id));

    // The vector file (XVR/XBR/XCR views of the XRS cells); container-sized regs.
    VecRegContainer vc;
    for (auto &id : vecRegClass) {
        src->getReg(id, &vc);
        tc->setReg(id, &vc);
    }

    for (RegIndex i = 0; i < misc_reg::NumRegs; i++)
        tc->setMiscRegNoEffect(i, src->readMiscRegNoEffect(i));

    tc->pcState(src->pcState());
}

} // namespace LvxISA
} // namespace gem5
