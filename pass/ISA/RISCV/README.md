# LIFT's RISC-V simulators

RISC-V is LIFT's first ISA. This folder holds its shared modules and one folder per route.

## What is covered

| profile | ISA | privilege | traps | reference |
|---|---|---|---|---|
| `rv32imc` | RV32I + M + C + Zicsr + Zicntr + Zifencei | M-mode only | the privileged spec (mepc, mcause, mtval, mtvec) | Sail RISC-V |
| `rv32i` | the same model with M and C off at reset | M-mode only | as `rv32imc` | Sail RISC-V |
| `rv64imac` (G5c stages 1 and 2) | RV64I + M + A + C + Zicsr + Zicntr + Zifencei, Sv39 | M, S and U modes | the privileged spec with delegation to S (medeleg, mideleg, sepc, scause, stval, stvec) | Sail RISC-V (`Sail_Refined_Simulator/README_RV64.md`) |

- Misaligned loads and stores trap in every profile, as on Spike.
- A core's own profile (for example RV32I without CSRs, a trap that commits with a trap flag and halts
  the hart: `TrapPolicy.haltOnTrap`) is a `Profile` value with its own reference and engine, defined
  in the core's repository on the modules here.
- RV64IMAC with Machine, Supervisor and User modes and Sv39 virtual memory is route 1's second configuration
  (milestone G5c stages 1 and 2, prefix `LIFTRV64Sail`, `Sail_Refined_Simulator/README_RV64.md`); F and D, B come in
  G5c's later stages.
- The profiles are defined in `Sail_Refined_Simulator/LIFTRV32Sail/ISA_Profile.lean`.

## Folders

| folder | prefix | what | state |
|---|---|---|---|
| `Shared/` | `LIFTRV` | what both routes share: the RV32 architectural state (`LIFTRV.Arch`), RV32's widths for `ISem` (`LIFTRV.ISem`) | state type and its register lemmas |
| `Sail_Refined_Simulator/` | `LIFTRV32Sail` | route 1: Sail's model, refined into a fast interpreter, proved | Sail model and oracle done (M1); `RV32_Arch_Model`, the simulator `Fast_Engine` (`lift_run`), the proof that `Fast_Engine` refines `RV32_Arch_Model`, and `RV32_Arch_Model` = Sail on ClassI done (M2.1 to M2.4, M2); the engines `fast` and `arch` behind one interface, the Sail result once for every engine (M2.5); `RV32_Arch_Model`'s 46 RV32I and M instruction kinds as `ISem` terms, each proved equal to `RV32_Arch_Model.execute` (G1) |
| `Sail_Refined_Simulator/` | `LIFTRV64Sail` | route 1 on RV64IMAC with S, U and Sv39 (G5c stages 1 and 2) | Sail's RV64 model as Lean (intake profile `rv64imac`); `RV64_Arch_Model`'s 136 instruction kinds read off Sail's `execute` (all 136 with the reader's proof); `lift_run64`; 192 riscv-tests compared with it (`README_RV64.md`) |
| `RTL_Derived_ILA_Simulator/` | `LIFTRVIla` | route 2: an instruction-level abstraction derived from a core's RTL | expression language only, embedded in `ISem`'s with its value kept (G1) |

## The two routes

| | route 1: Sail refined | route 2: derived from the RTL |
|---|---|---|
| starts from | Sail's RISC-V model (the ISA) | a core's certificate (the RTL) |
| proof of the simulator | kernel proofs: Fast_Engine = the profile's Arch_Model (RV32_Arch_Model, RV64_Arch_Model) = Sail, per instruction | SAT per instruction class (F1 axioms), then a kernel proof of the fast code |
| link to the RTL | one generic theorem for every design that passes a refinement check; a core through its own bus-level spec, or through its RVFI commit port | direct: the classes are checked on the RTL |
| covers | the ISA as Sail defines it | exactly what the RTL implements, custom instructions included |
| trusts | the Sail → Lean translation | the RTL → certificate front end |
| timing | none | exact cycle counts per class |
| main risk | proof size (decoder, about 60 instruction lemmas) | SAT cost of long unrolls; the boundary invariant |

Route 1 is the main route. Route 2 is built second, and the two are compared on the same programs
(`deviations.tsv` and a report, at A-M9).

## The link to the RTL

The theorem "LIFT's events equal the RTL's, stalls removed" is proved once, for every design. Only
one fact is per design: that its RTL refines the spec. A design with a bug fails that check, so the
theorem takes it as a hypothesis. Two kinds of spec plug into it:

| instance | spec | per core | gives |
|---|---|---|---|
| A: bus level | a bus-level ISA spec of the core (a certificate) | the refinement check against it | equal bus traffic, prefetches included |
| B: commit level | LIFT's `Arch_Model`, one commit record per instruction; one spec per profile | an observation map from the core's RVFI port, and the refinement check | equal instruction streams; no new spec for a new core |

RVFI (the RISC-V Formal Interface) is a port that reports each retired instruction: pc, instruction
word, register write, memory access, trap. Many open cores provide it. A core whose ISA differs
from every LIFT profile (one that halts on traps, say) gets a profile that matches it, in the core's
repository.

About instance A:
- The bridge is a bus-level ISA spec of the core (see "Words used here" in `../README.md`). One step
  is one event: a bus request, or the commit of one instruction.
- The core's repository proves that the RTL refines it with stuttering. Its SAT verdicts are F1
  axioms there, on DCERT4 certificates.

## Test programs and external references

- No firmware lives here (`../README.md`, Rules).
- Unit programs are assembled in Lean at test time (`Sail_Refined_Simulator/LIFTRV32Sail/Sail_Oracle/Asm.lean`).
- riscv-tests come in through `RISCV_TESTS` (their `build/isa` folder).
- Spike and Sail's C emulator are references for differential runs (`SPIKE`, `SAIL_SIM`).
