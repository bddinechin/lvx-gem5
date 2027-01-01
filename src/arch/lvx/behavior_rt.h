/*
 * LVX ISA support for gem5 — runtime types for the MDS-generated behavior C.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Plain C (included by behavior.c). Defines the types the generated
 * behavior_bodies.inc bodies reference and the dispatch-entry type.
 */
#ifndef __ARCH_LVX_BEHAVIOR_RT_H__
#define __ARCH_LVX_BEHAVIOR_RT_H__

#include <stdint.h>

#include "arch/lvx/int256.h"

// An operand slot value (register number / immediate / modifier), as produced
// by operand decoding and consumed by HELPER(operandRead) etc.
typedef uint64_t OperandDecoded;

// How many of those one instruction decodes into: the size of the decoded[]
// array LvxStaticInst hands to the behaviour, and the bound lvx_decode_operands
// fills it up to.
//
// HERE, in the one header both sides include, because the producer is C
// (operands.c) and the consumer is C++ (static_inst.hh) and a cap written twice
// is a cap that goes stale -- which in this case would be a silent write past
// SubInst::decoded rather than a diagnostic.  operands.c static-asserts every
// generated operand set against it, so the description cannot outgrow it
// without failing the build; the widest set is 6 today.
#define LVX_MAX_DECODED_OPERANDS 12

// Immediate operand value as used in fetch bodies.
typedef int64_t ImmediateValue;

// Opaque engine handle. TODO(#8): this becomes a gem5 ExecContext bridge.
typedef void *Processor;

// Modifier operand value accessor used by fetch bodies.
#define ModifierMember_value(x) ((uint64_t)(x))

// Dispatch-entry type (cf. MDS MDT/Behavior.h). Param names omitted so the type
// is usable from C++ too (the generated bodies name the first param `this`).
typedef void (*Behavior)(void *, OperandDecoded *, Processor);

// Panic target for not-yet-implemented HELPERs (Phase 1 link; real impls #8).
// noreturn lets one stub body satisfy every helper return type.
//
// Takes the helper's name, which BE/GEM5's helper-stubs.pl passes: the body is
// shared by every stub, so without it the diagnostic could say only that *some*
// helper was missing. It used to be a bare __builtin_trap() -- SIGILL with no
// output at all, which cost three investigations before gdb named the frame.
//
// Its own linkage guard, not the includer's: behavior_iface.hh includes this
// header inside an `extern "C"' block and operands.hh includes it outside one,
// so without this the language linkage of the declaration would be decided by
// whichever include a translation unit reached first -- and the header guard
// makes the second one silent, so the two consumers would disagree the day
// somebody sorted an include list.
#ifdef __cplusplus
extern "C" {
#endif
void lvx_behavior_unimpl(const char *helper) __attribute__((noreturn));
#ifdef __cplusplus
} // extern "C"
#endif

#endif // __ARCH_LVX_BEHAVIOR_RT_H__
