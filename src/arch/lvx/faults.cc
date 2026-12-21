/*
 * LVX ISA support for gem5 — out-of-line fault bodies.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Only LvxWatchFault lives here, and it lives here rather than in faults.hh
 * because its invoke() needs the gdb stub: faults.hh is included by shim.cc and
 * static_inst.cc, and dragging remote_gdb.hh into both to reach one function
 * would couple the whole execution path to the debugger.  The architectural
 * faults stay inline in the header, where their bodies are the compiled Events.
 */
#include "arch/lvx/faults.hh"

#include "arch/lvx/isa.hh"
#include "arch/lvx/remote_gdb.hh"
#include "base/logging.hh"
#include <sstream>

#include "base/trace.hh"
#include "cpu/thread_context.hh"
#include "debug/GDBMisc.hh"

namespace gem5
{
namespace LvxISA
{

// Does gdb own this trigger?  Called from the memory path in shim.cc, which
// must not include remote_gdb.hh -- the execution path has no business knowing
// the debugger's type.  Cheap: a bitmask test behind two pointer hops, on a
// path already taken only when a comparator matched.
bool
lvxGdbOwnsTrigger(ThreadContext *tc, unsigned slot)
{
    auto *gdb = static_cast<ISA *>(tc->getIsaPtr())->debugger();
    return gdb && gdb->ownsTrigger(slot);
}

void
LvxWatchFault::invoke(ThreadContext *tc, const StaticInstPtr &inst)
{
    // The bundle has been rolled back and nothing of it executed, so the PC is
    // already where gdb should resume; there is no architectural state to
    // change, which is the whole point of this fault being separate.
    auto *gdb = static_cast<ISA *>(tc->getIsaPtr())->debugger();
    if (!gdb) {
        // The trigger was armed through the stub, so the stub existed a moment
        // ago; if it has gone the watchpoint is stale rather than fatal.
        warn_once("LVX watchpoint fired with no debugger attached\n");
        return;
    }

    // "watch:ADDR" / "rwatch:" / "awatch:" -- gdb reads the data address from
    // the stop reply, which is why the ISS needs no HIT bit to tell the
    // debugger which trigger fired.  A guest M-mode handler with several armed
    // would need one; a debugger is told directly.
    //
    // NO TRAILING SEMICOLON: sendTPacket appends one itself, and two makes an
    // empty field that gdb rejects outright -- "Malformed packet(a) (missing
    // colon): ;" against 'T05core:1;thread:1;watch:20050;;'.  The watchpoint
    // had fired correctly and the stop was lost to the punctuation.
    std::ostringstream reason;
    reason << gdb->watchKindFor(_slot) << ':' << std::hex << _address;

    DPRINTF(GDBMisc, "watchpoint at %#x (trigger %u) halting to gdb\n",
            _address, _slot);
    gdb->trap(tc->contextId(), GDBSignal::TRAP, reason.str());
}

} // namespace LvxISA
} // namespace gem5
