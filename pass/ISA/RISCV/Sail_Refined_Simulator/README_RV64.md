# LIFT, RISC-V route 1 on RV64IMAC in Machine mode (milestone G5c, stage 1; prefix `LIFTRV64Sail`)

Route 1 (`README.md`) turns Sail's RV32IMC model into a proved simulator. G5c gives LIFT a second ISA
configuration of the same route: Sail's RV64 model, so that the Linux CVA6 (`cv64a6_imafdc_sv39`) can be run
against LIFT commit by commit. Stage 1 is RV64IMAC with Zicsr and Zifencei, Machine mode only.

## What is proved, and what is not

Kept current: any commit that adds, widens or narrows a theorem updates this section in the same commit.
Status on 2026-12-12 (G5c stage 1, the intake):
- **The reference.** Sail RISC-V's RV64IMAC configuration as executable Lean (`Sail/model/LeanRV64IMAC`, made by
  the route's intake with `--profile rv64imac`, `Sail/INTAKE.md`). Its decoder, `execute`, `try_step`, `loop`,
  `loop.while_0`, the reservation functions of LR/SC and the oracle's start use only the standard axioms
  (`LIFTRV64Sail/SailAudit.lean`).
- **Not proved:** Sail's translation of the RISC-V spec into Lean (tested: the oracle against Spike and Sail's C
  emulator on riscv-tests, `tests/oracle_riscv_tests_rv64.tsv`).

## Layout: why a new prefix in the same route folder

- RV64 is a second configuration of route 1 (a Sail model refined into a simulator), not a new route, so it lives
  in route 1's folder (plan section 1.1: one folder per ISA family, one per route) and shares its intake
  (`Sail/intake`, one script with a profile) and its tests folder (`tests/rv64_*`).
- It has its own prefix, `LIFTRV64Sail` (`source_roots.tsv`, a lake library), because its Sail model is a different
  Lean library (`LeanRV64IMAC`: 64-bit `xlenbits`, its own `Register` and `instruction` types), and because the RV32
  modules (`LIFTRVSail`) keep their statements unchanged while other work edits them. Stages 2 to 4 (S/U and Sv39;
  F and D; B, Zcb, Zicond) add modules and Sail modules to this prefix and this profile.

## What is here

| path | what |
|---|---|
| `Sail/intake/configs/rv64imac_lift.json`, `Sail/intake/patches/sail-riscv-rv64imac/`, `Sail/intake/patches/model-rv64imac/`, `Sail/intake/RiscvExtrasLIFT64.lean`, `Sail/intake/selected_files_rv64imac.txt`, `Sail/intake/sail_smt_cache_rv64imac.db` | the RV64 profile of the intake |
| `Sail/model/LeanRV64IMAC{.lean,/}` | the generated model, vendored |
| `LIFTRV64Sail/Sail_Oracle/` | `lift_oracle64`: the model as a test oracle (lake) |
| `LIFTRV64Sail/SailAudit.lean` | the model's axiom gate (lake) |
| `tests/rv64_sail_oracle_test.sh`, `tests/rv64_oracle_riscv_tests.sh`, `tests/oracle_riscv_tests_rv64.tsv` | the oracle's tests (full tier: `lift_rv64_sail_oracle`, `lift_rv64_sail_riscv_tests`; `lift_rv64_sail_regen` regenerates the model, `lift_rv64_sail_intake` checks its text in the quick tier) |

## Run the oracle

```
bash Sail/intake/fetch_runtime.sh                     # once: lean-sail, the runtime
cd ../../../../formal/lean
lake build LIFTRV64Sail.SailAudit lift_oracle64       # the model: about 3 min, 2.0 GB per process
.lake/build/bin/lift_oracle64 selftest
.lake/build/bin/lift_oracle64 $RISCV_TESTS/rv64ui-p-add   # prints PASS, steps, minstret, speed
```
