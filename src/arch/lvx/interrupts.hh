/*
 * LVX ISA support for gem5 — interrupt controller (SE-mode stub).
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The CPU polls checkInterrupts() and takes getInterrupt()'s Fault, which is
 * gem5's own mechanism and so works on both CPU models.  The state transition is
 * Event: interrupt, compiled from the description.
 *
 * Nothing DRIVES the pins in SE mode -- there is no CLINT, and mtime is platform
 * rather than core (ADR 0011) -- so they are raised by the LvxInterrupts
 * parameter, which is what makes the path testable before a platform exists.
 */
#ifndef __ARCH_LVX_INTERRUPTS_HH__
#define __ARCH_LVX_INTERRUPTS_HH__

#include "arch/generic/interrupts.hh"
#include "arch/lvx/faults.hh"
#include "arch/lvx/isa.hh"
#include "arch/lvx/regs/misc.hh"
#include "cpu/thread_context.hh"
#include "sim/core.hh"
#include "params/LvxInterrupts.hh"
#include "sim/faults.hh"

namespace gem5
{
namespace LvxISA
{

class Interrupts : public BaseInterrupts
{
  public:
    using Params = LvxInterruptsParams;
    Interrupts(const Params &p) : BaseInterrupts(p) {}

  private:
    // The decision itself lives on the ISA, because the ISS has to ask it
    // directly: gem5 never polls this class in SE mode.  Shared so that the two
    // cannot disagree the day this port runs full-system.
    uint64_t
    pending() const
    {
        const unsigned cause =
            static_cast<ISA *>(tc->getIsaPtr())->pendingInterrupt();
        return cause == ~0u ? 0 : (uint64_t{1} << cause);
    }

  public:

    // Pending AND enabled AND permitted by the current privilege.
    //
    // mip is derived from the input pins and has no storage (ADR 0002), so the
    // pending set comes from the ISA's pins; mie is a real CSR; and mstatus.MIE
    // gates only while running IN M mode -- an M-mode interrupt is always taken
    // in a less privileged mode, which is the RISC-V rule and the reason U-mode
    // code cannot mask the machine timer.
    bool
    checkInterrupts() const override
    {
        if (!tc)
            return false;
        return pending() != 0;
    }

    Fault
    getInterrupt() override
    {
        const uint64_t p = pending();
        if (p == 0)
            return NoFault;
        // RISC-V's own priority among the machine interrupts: external, then
        // software, then timer.  Highest first, so a timer interrupt never
        // starves an external one.
        for (unsigned cause : { 11u, 3u, 7u }) {
            if (p & (uint64_t{1} << cause))
                return std::make_shared<LvxInterruptFault>(cause);
        }
        return NoFault;
    }

    void updateIntrInfo() override {}
};

} // namespace LvxISA
} // namespace gem5

#endif // __ARCH_LVX_INTERRUPTS_HH__
