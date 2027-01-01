/*
 * LVX ISA support for gem5 — operand decoder interface (Layer C).
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * C++ view of the operand extractor implemented in operands.c (compiled as C).
 */
#ifndef __ARCH_LVX_OPERANDS_HH__
#define __ARCH_LVX_OPERANDS_HH__

#include <cstdint>

#include "arch/lvx/behavior_rt.h"

extern "C" {

// Fill decoded[] (in operand-set order) for `opcode` from the instruction's
// syllables `words`. decoded[] must have room for LVX_MAX_DECODED_OPERANDS
// entries (behavior_rt.h) -- which operands.c static-asserts every generated
// operand set against, so this is a checked bound and not an estimate.
// Register operands become Register enum values; the behavior bodies recover
// the file index via `decoded[i] - Register_lvx_*`.
void lvx_decode_operands(unsigned opcode, const uint32_t *words,
                         OperandDecoded *decoded);

// Opcode -> its mnemonic, indexed by the Opcode enum; null for an opcode the
// description emits no row for (Opcode__UNDEF included), so every reader must
// check. Defined in operands.c, which is compiled as C because Opcode.def's
// rows are sparse designated initializers.
//
// This is how a diagnostic names the instruction it came from: a behaviour
// helper is handed the BehaviorContext and nothing else, and the context
// carries the opcode number alone.
extern const char *const lvx_opcode_mnemonic[];

} // extern "C"

#endif // __ARCH_LVX_OPERANDS_HH__
