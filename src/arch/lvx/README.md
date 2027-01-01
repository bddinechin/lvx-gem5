# arch/lvx — LVX ISA support for gem5

Port design; see `../../../PORTING-PLAN.md` and `../../../PHASE0-FINDINGS.md`
for the strategy and its Phase 0 validation.

## Approach (unlike other gem5 ISAs)

LVX does **not** use gem5's `.isa` parser. Instruction **decode** and
**semantics** are reused verbatim from the LVX MDS `BE/GEM5` output
(`behavior_bodies.inc`, `Decode.c`), compiled as C. This directory hand-writes only:

1. a thin runtime **shim** the generated C calls, mapped onto gem5's
   `ExecContext`; and
2. the LVX **bundle front-end** (de-bundling) plus standard gem5 ISA plumbing.

Build selection: `build_opts/LVX` → `USE_LVX_ISA` (see `Kconfig`). SE-mode
(AtomicSimpleCPU) functional simulation is the Phase 1–3 target.

## The files

Everything under `generated/` is MDS output, delivered by `make refresh` and
`.gitignore`d here: **never edit it, and never fix a bug there** — the fix
belongs in the `lvx-mds` description. `lvx_registers.h` is delivered the same
way despite not sitting in that directory. Everything else is hand-written.

| File | Layer | Role |
|------|-------|------|
| `generated/behavior_bodies.inc`, `generated/Decode.c` | A | MDS output, compiled as C |
| `generated/lvx_enums.h`, `Opcode.def`, `Operand.def`, `RegClass.def`, `Immediate.def` | A | the tables `operands.c` X-macro-expands |
| `generated/reg_operands.inc`, `lvx_stages.h`, `lvx_reservations.h`, `lvx_csrs.h`, `regfile_map.inc`, `helper_stubs.inc` | A | per-opcode dependences and latencies, the pipeline stages and bundle bounds, the CSR fields, the SFR-file exceptions, the panic stubs |
| `shim.{cc,hh,h}`, `int256.h` | B | the runtime the generated bodies call: operand slots, register files, control storage, `MEM_*`, the syscall ABIs, GUARD/MASK, the bundle write log and its undo. `int256_t` is LVX-owned and header-only over `__int128` |
| `shim_fp.cc` | B | the f16/f32/f64 operator helpers over Berkeley SoftFloat |
| `behavior_iface.hh`, `behavior_rt.h` | A/B | the C++ view of the generated C symbols, and the C types those bodies are compiled against |
| `operands.{c,hh}` | C | fill `decoded[]` from the syllables, reusing the MDS Operand/RegClass/Immediate tuples; also the opcode→scheduling and opcode→mnemonic tables, which need C's sparse designated initializers |
| `decoder.{cc,hh}` | C | accumulate syllables to the bundle's parallel bit; decode-cache the result |
| `static_inst.{cc,hh}` | C | the bundle as a gem5 macroop and its syllables as micro-ops: steering, IMMX attribution, the micro-op order, the operand snapshot, next PC, the register lists and latency buckets |
| `bundle_resources.hh` | C | the bundling rule — every resource's reservations against its availability |
| `isa.{cc,hh}`, `LvxISA.py` | B | `BaseISA`: the SRS misc-reg file, privilege, the Sdtrig triggers, the hardware-loop fetch redirect, the bundle-execution pool |
| `regs/*.hh` | B | the register classes: GPRs, the SRS space, the XVR vector file |
| `pcstate.hh` | C | bundle-granular PC plus micro-PC, bundle size, RV fetch mode, redirect cost |
| `process.cc`, `se_workload.cc` | D | SE process and workload: load an LVX ELF, set up the stack, run it |
| `faults.{cc,hh}` | B | the architectural traps as gem5 Faults, over the description's own Events |
| `remote_gdb.{cc,hh}` | B | the GDB stub, including the hardware watchpoints |
| `mmu.hh`, `tlb.hh`, `interrupts.hh` | B | SE-mode translation and the interrupt controller |
| `LvxCPU.py` | B | the CPU bindings and `minor`'s functional-unit pool |

## Notes / gotchas

- Generated code uses `this` as a parameter name → compile the `generated/`
  unit as **C**, not C++.
- LVX binaries currently carry `e_machine = 256` (the machine number the LVX
  toolchain emits, pending a dedicated `EM_LVX`); gem5 recognizes
  256 as LVX (decision recorded 2026-07-11). Loader hook in
  `src/base/loader/elf_object.cc::determineArch()`.
- `int256_t` is the 256-bit SIMD value type; scalar ops use the low 64 bits.
- LP64, little-endian.
