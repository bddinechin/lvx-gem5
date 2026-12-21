/*
 * LVX ISA support for gem5 — the remote GDB stub.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "arch/lvx/remote_gdb.hh"

#include <sstream>

#include "base/str.hh"

#include "arch/lvx/isa.hh"
#include "arch/lvx/pcstate.hh"
#include "arch/lvx/regs/misc.hh"
#include "base/trace.hh"
#include "cpu/thread_context.hh"
#include "debug/GDBAcc.hh"
#include "debug/GDBMisc.hh"
#include "mem/page_table.hh"
#include "sim/full_system.hh"
#include "sim/process.hh"
#include "sim/system.hh"

namespace gem5
{
namespace LvxISA
{

/* LVX is SE-mode only in this port, so "can gdb touch this address" is "is it
 * mapped in the process page table".  There is no FullSystem path to add here
 * yet; when there is one, it is the MMU walk that belongs in it. */
bool
RemoteGDB::acc(Addr va, size_t len)
{
    panic_if(FullSystem, "LVX has no full-system mode to translate for");
    return context()->getProcessPtr()->pTable->lookup(va) != nullptr;
}

void
RemoteGDB::LvxGdbRegCache::getRegs(ThreadContext *tc)
{
    DPRINTF(GDBAcc, "getRegs in remotegdb\n");

    for (size_t i = 0; i < gdb_regs::NumRegs; ++i) {
        const auto &r = gdb_regs::regs[i];

        if (i < int_reg::NumArchRegs) {
            regs[i] = tc->getReg(intRegClass[i]);
        } else if (r.sfr == gdb_regs::NotAnSfr) {
            /* The PC.  A bundle is the macroop and the instructions in it are
             * microops, so instAddr() is the bundle's base address -- which is
             * the address gdb wants: its own lvx_adjust_breakpoint_address
             * walks a breakpoint back to the bundle it lands in, because a
             * breakpoint replaces a whole syllable and the hardware resumes a
             * bundle, not a syllable within one. */
            regs[i] = tc->pcState().instAddr();
        } else {
            regs[i] = tc->readMiscReg(r.sfr);
        }
    }
}

void
RemoteGDB::LvxGdbRegCache::setRegs(ThreadContext *tc) const
{
    DPRINTF(GDBAcc, "setRegs in remotegdb\n");

    for (size_t i = 0; i < gdb_regs::NumRegs; ++i) {
        const auto &r = gdb_regs::regs[i];

        if (i < int_reg::NumArchRegs) {
            tc->setReg(intRegClass[i], regs[i]);
        } else if (r.sfr == gdb_regs::NotAnSfr) {
            /* Setting the PC resets the microPC with it: resuming in the
             * middle of a bundle is not something gdb can ask for, and
             * carrying the old microPC over would resume at a syllable of a
             * bundle that is no longer there. */
            auto pc = tc->pcState().as<PCState>();
            pc.set(regs[i]);
            tc->pcState(pc);
        } else {
            tc->setMiscReg(r.sfr, regs[i]);
        }
    }
}

/* "The program exited", in the only terms gdb accepts for it.
 *
 * Without this the simulation simply ends: the socket closes under the
 * debugger and gdb reports "Remote connection closed", which is
 * indistinguishable from the ISS having crashed.  A `W' packet carries the
 * exit status instead, so `continue' to the end of the program finishes the
 * way it does on any other target -- and detaching afterwards means the
 * closing socket is then expected rather than a surprise.
 *
 * sendMessage() is NOT the way to do this: it wraps the text in an `O' packet,
 * which is console output to the user, not a stop reply.
 */
void
RemoteGDB::notifyExit(int status)
{
    if (!isAttached())
        return;

    send(csprintf("W%02x", (unsigned)(status & 0xff)));
    detach();
}

/* One gdb step is one instruction, and on this target that takes two guards.
 *
 * FIRST, what gem5 commits is a syllable of a bundle, and a bundle's PCState
 * advances only when its last syllable retires.  A one-commit step that lands
 * mid-bundle therefore reports the bundle's own address, which gdb reads as a
 * step that did not move.
 *
 * SECOND, and this is the one that actually bit: the base class schedules the
 * step at getCurrentInstCount() + 1, and getCurrentInstCount() is the commit
 * event queue's curTick -- the count it was last SERVICED with, not the count
 * of instructions committed.  A PC event (which is what a breakpoint is) fires
 * at the top of the CPU's loop, before that iteration services the commit
 * queue, so at a breakpoint trap the queue is one behind: scheduling at
 * curTick + 1 schedules at a count already reached, and the step reports a
 * stop in the same tick having executed nothing.  Measured: the breakpoint at
 * 0x100ac traps at tick 3000 and singleStep() is entered at tick 3000 with the
 * PC unchanged.
 *
 * gdb's reaction to a step that did not move is to reinsert the breakpoint it
 * had just stepped off and resume, which traps at the same place again -- one
 * wasted resume per breakpoint stop, and with it 28 of gdb.base/break.exp's
 * tests, each "run until X" in a chain landing one breakpoint behind.
 *
 * So: remember where the step started, and re-arm until the PC has actually
 * left that instruction.  Ending on a bundle boundary is also the granularity
 * the rest of the port works at -- breakpoints are bundle-aligned (gdb's
 * lvx_adjust_breakpoint_address snaps them back), a breakpoint replaces a
 * whole syllable, and the hardware resumes bundles rather than syllables
 * within one.
 */
void
RemoteGDB::setSingleStep()
{
    stepStartPc = tc->pcState().instAddr();
    stepRearms = 0;
    BaseRemoteGDB::setSingleStep();
}

void
RemoteGDB::singleStep()
{
    const bool mid_bundle = tc->pcState().microPC() != 0;
    const bool went_nowhere = tc->pcState().instAddr() == stepStartPc;

    if ((mid_bundle || went_nowhere) && stepRearms < MaxStepRearms) {
        DPRINTF(GDBMisc, "singleStep: re-arming at pc=%#x upc=%d (%s)\n",
                tc->pcState().instAddr(), tc->pcState().microPC(),
                mid_bundle ? "mid-bundle" : "nothing committed yet");
        stepRearms++;
        if (!singleStepEvent.scheduled())
            scheduleInstCommitEvent(&singleStepEvent, 1);
        return;
    }

    BaseRemoteGDB::singleStep();
}

/* The target description, printed from the same array the `g' packet is laid
 * out from.  gdb's LVX tdep finds its registers by NAME (every lookup in the
 * generated lvx-mds-tdep.c goes through user_reg_map_name_to_regnum), so what
 * matters here is that the names are right and that the order matches the
 * packet -- which it does by construction.
 *
 * The feature name carries the core, because that is what gdb's
 * find_tdesc_arch reads to choose which core's pseudo-register tables to
 * build: "org.lvx.core.lvx-1" or "org.lvx.core.lvx-2".  LVX_GDB_CORE_NAME
 * comes from the SConscript, which reads it out of the MDS-generated
 * generated/lvx_enums.h the same way lvx-mds' own installed-core guard does --
 * so an ISS built for one core cannot describe itself as the other.
 *
 * No <architecture> element on purpose: gdb already knows the core from the
 * ELF it loaded (bfd maps e_flags to bfd_mach_lvx_1/_2), and naming it twice
 * is one more thing that can disagree.
 */
bool
RemoteGDB::getXferFeaturesRead(const std::string &annex, std::string &output)
{
    if (annex != "target.xml")
        return false;

    std::ostringstream xml;
    xml << "<?xml version=\"1.0\"?>\n"
        << "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">\n"
        << "<target>\n"
        << "  <feature name=\"org.lvx.core." LVX_GDB_CORE_NAME "\">\n";

    for (size_t i = 0; i < gdb_regs::NumRegs; ++i) {
        const auto &r = gdb_regs::regs[i];
        xml << "    <reg name=\"" << r.name << "\" bitsize=\"64\""
            << " type=\"" << r.type << "\" regnum=\"" << i << "\"/>\n";
    }

    xml << "  </feature>\n"
        << "</target>\n";

    output = xml.str();
    return true;
}

// --- watchpoints: Z2/Z3/Z4 into the Sdtrig trigger bank ---------------------
//
// gdb drives the same eight comparators guest M-mode code drives, which is
// ADR 0011's whole argument for eight uniform triggers rather than the
// inherited 4 breakpoints + 4 watchpoints: a session may want six of one.
//
// The direction comes from the packet -- Z2 write, Z3 read, Z4 access -- and
// becomes mcontrol6's STORE and LOAD bits, which is a closer fit than it looks:
// those are separate bits and both may be set, so Z4 is one trigger and not
// two.
//
// WHAT IS NOT COVERED: gdb's length.  See the note on the declaration -- the
// comparator holds one address, so the trigger is armed at `addr' and fires on
// any access covering it.  Whole-object watches work; a write to a field above
// the base that misses the base is missed.  Saying so here because an
// unreported gap in a debugger feature is worse than a missing feature.

namespace
{

// The trigger a gdb watchpoint would use for this address, or NumTriggers if
// the bank is full.  Reuses an existing mcontrol6 trigger on the same address
// so that Z2 then Z4 on one variable re-arms rather than consuming two.
unsigned
findWatchSlot(LvxISA::ISA *isa, Addr addr, bool wantFree)
{
    namespace trig = misc_reg::trigger;
    unsigned freeSlot = trig::NumTriggers;
    for (unsigned i = 0; i < trig::NumTriggers; i++) {
        const auto &t = isa->triggerAt(i);
        if (trig::typeOf(t.tdata1) == trig::TypeMcontrol6 && t.tdata2 == addr)
            return i;
        if (wantFree && t.tdata1 == 0 && freeSlot == trig::NumTriggers)
            freeSlot = i;
    }
    return wantFree ? freeSlot : trig::NumTriggers;
}

uint64_t
watchBitsFor(char type)
{
    namespace trig = misc_reg::trigger;
    switch (type) {
      case '3':  return trig::Mcontrol6Load;                      // read
      case '4':  return trig::Mcontrol6Load | trig::Mcontrol6Store; // access
      default:   return trig::Mcontrol6Store;                     // '2', write
    }
}

} // namespace

bool
RemoteGDB::insertHardWatch(Addr addr, size_t kind, char type)
{
    namespace trig = misc_reg::trigger;
    auto *isa = static_cast<LvxISA::ISA *>(
        system()->threads[0]->getIsaPtr());

    const unsigned slot = findWatchSlot(isa, addr, /*wantFree*/ true);
    if (slot >= trig::NumTriggers) {
        // Eight is the architecture's number, so this is a real limit and not
        // an implementation shortcut; gdb reports "Target does not support
        // this type of hardware watchpoint" and the user can delete one.
        DPRINTF(GDBMisc, "no free trigger for watchpoint at %#x\n", addr);
        return false;
    }

    isa->setDebugger(this);
    auto &t = isa->triggerAt(slot);
    t.tdata1 = (trig::TypeMcontrol6 << trig::TypeShift) | watchBitsFor(type);
    t.tdata2 = addr;
    gdbTriggers |= (1u << slot);
    gdbWatchType[slot] = type;
    DPRINTF(GDBMisc, "watchpoint at %#x (len %llu, type %c) -> trigger %u\n",
            addr, (unsigned long long)kind, type, slot);
    return true;
}

bool
RemoteGDB::removeHardWatch(Addr addr, size_t kind, char type)
{
    namespace trig = misc_reg::trigger;
    auto *isa = static_cast<LvxISA::ISA *>(
        system()->threads[0]->getIsaPtr());

    const unsigned slot = findWatchSlot(isa, addr, /*wantFree*/ false);
    if (slot >= trig::NumTriggers)
        return false;

    auto &t = isa->triggerAt(slot);
    t.tdata1 = 0;
    t.tdata2 = 0;
    gdbTriggers &= ~(1u << slot);
    gdbWatchType[slot] = 0;
    DPRINTF(GDBMisc, "watchpoint at %#x removed from trigger %u\n", addr, slot);
    return true;
}

} // namespace LvxISA
} // namespace gem5
