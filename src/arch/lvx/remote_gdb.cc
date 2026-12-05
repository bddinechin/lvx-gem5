/*
 * LVX ISA support for gem5 — the remote GDB stub.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "arch/lvx/remote_gdb.hh"

#include <sstream>

#include "arch/lvx/pcstate.hh"
#include "base/trace.hh"
#include "cpu/thread_context.hh"
#include "debug/GDBAcc.hh"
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

} // namespace LvxISA
} // namespace gem5
