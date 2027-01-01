/*
 * LVX ISA support for gem5.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The BaseISA implementation: the misc-reg (SRS) file, the privilege and
 * trigger state, the hardware-loop fetch redirect, and the per-thread pool of
 * bundle-execution contexts the syllables of a bundle share.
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

ISA::ISA(const Params &p) : BaseISA(p, "lvx"),
    postPins(p.post_pins), postTick(p.post_tick)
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

unsigned
ISA::pendingInterrupt() const
{
    // Raise the configured pins once their tick has passed.  Polled rather than
    // scheduled: this is called once per bundle anyway, so the comparison needs
    // no EventQueue and cannot fire when nothing is asking.
    if (postTick != 0 && curTick() >= postTick)
        const_cast<ISA *>(this)->pins |= postPins;
    if (pins == 0)
        return ~0u;
    const uint64_t mie = readMiscRegNoEffect(misc_reg::MIE);
    const uint64_t mstatus = readMiscRegNoEffect(misc_reg::MSTATUS);
    const bool mieBit = (mstatus >> LVX_FIELD_MSTATUS_MIE_SHIFT) & 1;
    if (prv == 3 && !mieBit)
        return ~0u;                     // masked only while running in M
    const uint64_t ready = uint64_t(pins) & mie;
    for (unsigned cause : { 11u, 3u, 7u })
        if (ready & (uint64_t{1} << cause))
            return cause;
    return ~0u;
}

// An armed data trigger this access matches.
//
// The ADDRESS RANGE is the point: a watchpoint names one address and an access
// covers several bytes, so the trigger fires when tdata2 falls ANYWHERE in the
// bytes touched -- a watch on a struct field must fire on the 8-byte store that
// overwrites it, not only on a store whose base happens to equal it.  Sdtrig's
// MATCH field offers NAPOT and the chained >=/< pair for ranges on the trigger
// side; this is the other side, the access's own width.
//
// LOAD and STORE are separate bits and both may be set, so a trigger can watch
// either direction or both; ADR 0011's uniform eight is what makes that useful,
// since any of them can be a watchpoint.
unsigned
ISA::matchingDataTrigger(Addr addr, unsigned bytes, bool isStore) const
{
    namespace trig = misc_reg::trigger;
    for (unsigned i = 0; i < trig::NumTriggers; i++) {
        const Trigger &t = triggers[i];
        if (trig::typeOf(t.tdata1) != trig::TypeMcontrol6)
            continue;
        const uint64_t want = isStore ? trig::Mcontrol6Store
                                      : trig::Mcontrol6Load;
        if (!(t.tdata1 & want))
            continue;
        if (t.tdata2 >= addr && t.tdata2 < addr + bytes)
            return i;
    }
    return ~0u;
}

bool
ISA::fetchRedirect(PCStateBase &next_pc) const
{
    // No trigger check here.  It was here, and it could not deliver: the atomic
    // CPU never calls fetchRedirect, and Minor's caller is the hardware-loop
    // redirect specialised with loop-buffer capture and replay.  The check is
    // in executeMicro now and raises an LvxTrapFault (faults.hh), which both
    // CPU models invoke.  matchingExecuteTrigger above is still the query.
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
