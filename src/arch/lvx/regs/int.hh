/*
 * LVX ISA support for gem5.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The general register class: r0-r63, the GRS storage.
 */

#ifndef __ARCH_LVX_REGS_INT_HH__
#define __ARCH_LVX_REGS_INT_HH__

#include "cpu/reg_class.hh"
#include "debug/LvxRegs.hh"   // DebugFlag('LvxRegs'), declared in SConscript

namespace gem5
{
namespace LvxISA
{

namespace int_reg
{

// LVX general-purpose registers r0..r63, 64-bit (LP64). Unlike RISC-V there is
// no hardwired zero register -- except when read as RISC-V x0, which the shim's
// RV_BIR accessors special-case. The 6-bit register field of the encoding
// indexes this class directly, so indices == architectural register numbers.
//
// The 128- and 256-bit operands are aligned PAIRS and QUADS of these, not a
// file of their own, which is why the dependency tracking expands a PGR or QGR
// operand into its member GPRs (reg_operands.hh).
//
// The count is checked against the generated register enum by a static_assert
// in static_inst.cc: no back end exports a GRS count, so it is written here and
// held to the description there.
enum : RegIndex
{
    NumArchRegs = 64,
    NumRegs = NumArchRegs
};

} // namespace int_reg

inline constexpr RegClass intRegClass(IntRegClass, IntRegClassName,
        int_reg::NumRegs, debug::LvxRegs);

// ABI register roles (SP/FP/return-value/...) are not named here: the SE-mode
// process sets up the stack in process.cc and the syscall helpers read the
// argument registers by number, each against the ABI in ../../docs/lvx-isa.md.

} // namespace LvxISA
} // namespace gem5

#endif // __ARCH_LVX_REGS_INT_HH__
