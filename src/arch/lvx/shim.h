/*
 * LVX ISA support for gem5 — core runtime helper prototypes (Layer B).
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * These 17 "core" helpers are the fixed interface between the MDS-generated
 * behavior bodies (behavior.c, compiled as C) and the gem5 machine state. In
 * Kalray's ISS they live in helpers_core.h; here they are implemented in
 * shim.cc (C++) against a BehaviorContext / gem5 ThreadContext and exported
 * with C linkage so behavior.c can call them.
 *
 * This header is included by both behavior.c (as C) and shim.cc (as C++); it
 * must stay valid C. Parameter names are omitted so `this` (the first arg in
 * the generated bodies) does not clash with the C++ keyword.
 */
#ifndef __ARCH_LVX_SHIM_H__
#define __ARCH_LVX_SHIM_H__

#include <stdint.h>

#include "arch/lvx/int256.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Operand slot access (fetch fills source slots; execute reads them / stages
 * the result slot; commit writes result slots back). */
int256_t Behavior_operandRead(void * /*this*/, int /*opnd_idx*/);
void    Behavior_operandFromValue(void * /*this*/, int /*rank*/, int /*opnd_idx*/,
                                  uint64_t /*mask*/, int256_t /*value*/);

/* Register-file reads (fetch phase): load arch register `register_id` into the
 * operand slot. GPR is a single 64-bit reg; PGR/QGR are 2/4 consecutive GPRs. */
void Behavior_operandFromRegFile_GPR(void *, unsigned /*stage*/, int /*rank*/, int /*opnd_idx*/, int /*register_id*/);
void Behavior_operandFromRegFile_PGR(void *, unsigned, int, int, int);
void Behavior_operandFromRegFile_QGR(void *, unsigned, int, int, int);
void Behavior_operandFromRegFile_SFR(void *, unsigned, int, int, int);

/* Register-file writes (commit phase): store the operand slot to `register_id`
 * if the slot was written by execute. */
void Behavior_operandToRegFile_GPR(void *, unsigned, int, int, int);
/* RV_BIR (RISC-V x0-x31) aliases the GPR/GRS storage (ADR-0007). */
void Behavior_operandFromRegFile_RV_BIR(void *, unsigned, int, int, int);
void Behavior_operandToRegFile_RV_BIR(void *, unsigned, int, int, int);
/* RV_FPR (RISC-V f0-f31) aliases GRS 32..63, so its accessors add the offset. */
void Behavior_operandFromRegFile_RV_FPR(void *, unsigned, int, int, int);
void Behavior_operandToRegFile_RV_FPR(void *, unsigned, int, int, int);
void Behavior_operandToRegFile_PGR(void *, unsigned, int, int, int);
void Behavior_operandToRegFile_QGR(void *, unsigned, int, int, int);
void Behavior_operandToRegFile_SFR(void *, unsigned, int, int, int);

/* Drain any deferred register commits (no-op in the immediate-write model). */
void Behavior_commitRegFiles(void *);

/* Control/status storage. offset/extent/size address a run of `extent` fields
 * of `size` bits starting at `offset`. */
/* Memory access (functional, via the SE port proxy). opnd1 = address,
 * opnd2 = byte-mask (encodes the access size), opnd3 = modifier/coherency,
 * opnd4 = stored value (store only), last = destination-register info (unused
 * functionally). */
int256_t Behavior_MEM_load (void *, uint64_t, int256_t, uint8_t, uint8_t);
void    Behavior_MEM_store(void *, uint64_t, int256_t, uint8_t, int256_t, uint8_t);

/* The atomic read-modify-write family, the AL and AS instructions.  opnd1 = address, opnd2 =
 * byte-mask (encodes the access size), opnd3 = modifier/coherency, opnd4 = the
 * operand, last = destination-register info (unused functionally).  Each returns
 * the PREVIOUS memory contents, which is what the AL* forms write back to their
 * register and the AS* forms discard. */
/* RISC-V LR/SC.  Shaped like MEM_load/MEM_store plus the reservation:
 * load_reserve registers one on the address, store_conditional honours it and
 * returns 0 on success, 1 on failure (which is what SC.W/SC.D write to rd). */
/* RISC-V FENCE.I: the whole instruction cache, where MEM_i1invals takes an
 * address.  Nothing to do in an ISS that decodes from memory every fetch. */
void Behavior_MEM_i1inval(void *);
int256_t Behavior_MEM_load_reserve      (void *, uint64_t, int256_t, uint8_t, uint8_t);
int256_t Behavior_MEM_store_conditional (void *, uint64_t, int256_t, uint8_t, uint64_t, uint8_t);
int256_t Behavior_MEM_atomic_add (void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);
int256_t Behavior_MEM_atomic_and (void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);
int256_t Behavior_MEM_atomic_ior (void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);
int256_t Behavior_MEM_atomic_eor (void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);
int256_t Behavior_MEM_atomic_min (void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);
int256_t Behavior_MEM_atomic_max (void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);
int256_t Behavior_MEM_atomic_minu(void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);
int256_t Behavior_MEM_atomic_maxu(void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);
int256_t Behavior_MEM_atomic_dus (void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);
/* swap alone takes a container: Helper.yml declares it [64, 256, 64, 256, 8]. */
int256_t Behavior_MEM_atomic_swap(void *, uint64_t, int256_t, uint64_t, int256_t, uint8_t);

/* Atomic load and store, which bypass the cache hierarchy on hardware and are
 * plain accesses through the SE-mode proxy here. */
int256_t Behavior_MEM_atomic_load (void *, uint64_t, int256_t, uint64_t, uint8_t);
void    Behavior_MEM_atomic_store(void *, uint64_t, int256_t, uint64_t, uint64_t, uint8_t);

/* Data-misalignment trap (HTO_DMIS), thrown by the atomics when the effective
 * address is not a multiple of the access size.  opnd1 = that address,
 * opnd2 = the size it must be a multiple of -- passed in because a
 * BehaviorContext cannot recover either, and an alignment report without them
 * says nothing.  Does not return. */
void    Behavior_throw_MISALIGN(void *, uint64_t /*address*/, uint8_t /*size*/);

/* System-call trap (scall). opnd1 = syscall number; arguments are in r0..r7,
 * return value goes in r0 (kv4-v1 ABI). */
void Behavior_syscall(void *, uint64_t /*number*/);
/* Branch hint emitted by control-flow instructions; no architectural effect. */
void Behavior_branch_info(void *, uint8_t, uint64_t);
/* Invalidate the hardware-loop prefetch buffer (LOOPDO). A fetch-pipeline hint
 * with no functional effect in the SE-mode ISS. */
void Behavior_invalpfb(void *);
/* Conditional-branch / conditional-move predicate: opnd1 = 4-bit bcucond code,
 * opnd2 = the tested register value.  Returns whether the condition holds. */
bool Behavior_bcucond(void *, uint8_t /*condcode*/, uint64_t /*value*/);
/* SRHPC (privilege-level saved handler PC) update on RET/call return; no
 * architectural effect in SE-mode user execution. */
void Behavior_srhpc_update(void *);
/* SFR access permission checks (GET/SET/WFXL/WFXM). SE-mode user execution has
 * no privilege model, so every access is permitted. */
bool Behavior_get_check_access (void *, uint16_t, uint8_t);
bool Behavior_set_check_access (void *, uint16_t, uint64_t, uint8_t);
bool Behavior_wfxl_check_access(void *, uint16_t, uint8_t);
bool Behavior_wfxm_check_access(void *, uint16_t, uint8_t);
/* GET: return the already-loaded SFR value (opnd2), no privilege side effects. */
int256_t Behavior_get(void *, uint16_t /*sfr*/, uint64_t /*value*/);
/* Integer comparison (COMP*): opnd1 = intcomp code, opnd2/opnd3 = the values;
 * returns the boolean result. */
bool Behavior_intcomp_32(void *, uint8_t /*code*/, uint64_t, uint64_t);
bool Behavior_intcomp_64(void *, uint8_t /*code*/, uint64_t, uint64_t);
/* CCB fused compare-and-branch condition: opnd1 is the ccbcomp code (0-7 =
 * double-word LT/GE/LTU/GEU/EQ/NE/ANY/NONE, 8-15 = the same relations at
 * word width), opnd2/opnd3 the two values; returns the boolean result. */
bool Behavior_ccbcomp(void *, uint8_t /*code*/, uint64_t, uint64_t);
/* Tail-mask lane predicate (TAILD): opnd1 = the lanecount code, so the lane
 * count is 1 << code; opnd2 = the index, opnd3 = the lane, opnd4 = the bound.
 * True when the lane is active: lane below the count, and index + lane < bound
 * as unsigned, the sum formed at 65 bits so it cannot wrap. */
bool Behavior_tailcomp(void *, uint8_t /*lanecount*/, uint64_t, uint8_t /*lane*/,
                       uint64_t);

int256_t Behavior_readFromStorage_PC (void *, unsigned, unsigned, unsigned, unsigned);
int256_t Behavior_readFromStorage_NPC(void *, unsigned, unsigned, unsigned, unsigned);
int256_t Behavior_readFromStorage_CS (void *, unsigned, unsigned, unsigned, unsigned);
/* Writing the PC is a redirect; CSRRW on the $pc alias is the only writer. */
void    Behavior_writeToStorage_PC  (void *, unsigned, unsigned, unsigned, unsigned, int256_t);
/* PRV: the 2-bit current-privilege Control storage that replaced the PS.PL ring
 * field.  SE mode reads U and drops the write -- see shim.cc. */
int256_t Behavior_readFromStorage_PRV(void *, unsigned, unsigned, unsigned, unsigned);
void    Behavior_writeToStorage_PRV (void *, unsigned, unsigned, unsigned, unsigned, int256_t);
void    Behavior_writeToStorage_CS  (void *, unsigned, unsigned, unsigned, unsigned, int256_t);
int256_t Behavior_readFromStorage_SFR(void *, unsigned, unsigned, unsigned, unsigned);
/* SRS: unified system-register storage (shares SFR numbering). Post SFR->SRS
 * refactor this is the main system-register access path (CS, LS/LE/LC, and
 * every M-mode CSR: MSTATUS 169, MTVEC 170, MEPC 171, ...). */
int256_t Behavior_readFromStorage_SRS(void *, unsigned, unsigned, unsigned, unsigned);
/* GRS: the general-register storage, read by a *constant* index rather than
 * through an operand -- which only RISC-V ECALL does today (the call number is
 * architecturally in x17/a7, not in an operand field). The operand path is
 * operandFromRegFile_GPR; this is the AGGL.GRS one. */
int256_t Behavior_readFromStorage_GRS(void *, unsigned, unsigned, unsigned, unsigned);
void    Behavior_writeToStorage_NPC (void *, unsigned, unsigned, unsigned, unsigned, int256_t);
void    Behavior_writeToStorage_SFR (void *, unsigned, unsigned, unsigned, unsigned, int256_t);
void    Behavior_writeToStorage_SRS (void *, unsigned, unsigned, unsigned, unsigned, int256_t);

/* lvx_2 vector-file access. XVR (256-bit), XBR (128-bit) and XCR (64-bit) are
 * views of the LVX vector register file (gem5 vecRegClass, regs/vec.hh): all XRS
 * 64-bit cells, XVR i = cells [4i..4i+3]. The operand{From,To}RegFile_* helpers
 * load/commit an operand slot (register_id is file-relative); read/writeFromStorage
 * are the run-time-indexed cell accesses (xlo/xso qindex forms). Implemented in
 * shim.cc over the VecRegContainer; unused by gem5-lvx-1. */
void Behavior_operandFromRegFile_XVR(void *, unsigned, int, int, int);
void Behavior_operandFromRegFile_XBR(void *, unsigned, int, int, int);
void Behavior_operandFromRegFile_XCR(void *, unsigned, int, int, int);
void Behavior_operandToRegFile_XVR(void *, unsigned, int, int, int);
void Behavior_operandToRegFile_XBR(void *, unsigned, int, int, int);
void Behavior_operandToRegFile_XCR(void *, unsigned, int, int, int);
int256_t Behavior_readFromStorage_XVR(void *, unsigned, unsigned, unsigned, unsigned);
void    Behavior_writeToStorage_XVR (void *, unsigned, unsigned, unsigned, unsigned, int256_t);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // __ARCH_LVX_SHIM_H__
