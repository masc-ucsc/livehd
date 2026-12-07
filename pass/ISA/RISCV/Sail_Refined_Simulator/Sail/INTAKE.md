# Intake record: Sail RISC-V RV32IMC as executable Lean (LIFT milestone M1, 2026-12-02)

## Sources

| source | commit | used as |
|---|---|---|
| [riscv/sail-riscv](https://github.com/riscv/sail-riscv) | `e4e8d7dcc7dfca9025fa4cdb890186a742e85ff5` (2025-09-30) | the model, plus `patches/sail-riscv` |
| [rems-project/sail](https://github.com/rems-project/sail) | `0f70ee47658bc91cb8189de7d162dd221fc7b588` (2026-05-01, 0.20.1-72) | the Lean backend, plus `patches/sail` |
| [rems-project/lean-sail](https://github.com/rems-project/lean-sail) | `79b4d08505af29d88b3918f32d29840fae1fa191` (tag v4) | the runtime, plus `patches/lean-sail`; fetched, not vendored |
| Lean | v4.36.0-rc1 | LiveHD's toolchain |

- Sail 0f70ee47's Lean backend emits code for lean-sail's v4 API.
- Later lean-sail tags (v5 to v10, Lean up to v4.34.1) split the runtime into new modules. They need a newer Sail.

## Tools

- **Sail** builds with dune 3.21 (bootstrapped from source when the opam switch has an older one).
  Apply `patches/sail/*.patch` in order, then `dune build`. Its build is `SAIL_ROOT`.
  - The durable build is `lift-tools/sail-0f70ee47-p2`: patches 0001 and 0002, built 2026-12-03.
  - `lift-tools/sail-0f70ee47` has patch 0001 only. It makes the model as it was before patch
    0002, so `check_intake.sh` fails with it.
- **z3**: version 5.4.1 was used (from the PyPI `z3-solver` wheel).
  - `sail_smt_cache.db` memoizes this configuration's queries.
  - `generate.sh` works on a copy of it, so the tracked file never changes.
- **sail-riscv** at e4e8d7d (`git archive`), unpatched: `SAIL_RISCV`. `generate.sh` patches a copy.

## Configuration

- `configs/rv32imc_lift.json` is Sail RISC-V's CV32E40P configuration with one change:
  `memory.misaligned.supported = false`, so misaligned loads and stores trap.
- From CV32E40P:
  - writable `misa`;
  - M-mode only (S and U unsupported);
  - I, M, Zicsr, Zicntr, Zifencei and Zca;
  - RAM at 0x80000000 (2 GiB), CLINT at 0x2000000, ROM at 0x1000.
- RV32I is the same model with `misa.M = misa.C = 0`.
- Sail modules: `I_insts M_insts Zicsr_insts Zicntr Zifenci Zca lift_ext_off postlude termination_lift main`.
  - 79 Sail files are selected (`selected_files.txt`).
- Flags:
  - `--strict-var --strict-bitvector --strict-exponentials --require-version 0.19.1`;
  - `--lean --lean-non-beq-type instruction --lean-import-file RiscvExtrasLIFT.lean -o LeanRV32IMC`;
  - `--variable "TERMINATION_FILE = false"`.
  - No `--lean-noncomputable*` and no `--lean-partial-function`, so the output is executable and total.

## The model

| what | value |
|---|---|
| modules | 81 (43k lines; `InstsEnd`, the decoder, encoder and `execute`, 8.3k) |
| `instruction` constructors | 68 |
| `partial def`, `noncomputable`, `axiom`, `sorry` | 0 |
| `termination_by` | 4: currentlyEnabled, get_xLPE, hartSupports, pt_walk |
| total loops with fuel | 3. `untilFuelM`: vmem_read, vmem_write_addr (`repeat` loops, with LIFT's measures). `whileFuelM`: `loop` (Sail's one `while`, `postlude/step.sail`; patch 0002) |
| loops opaque to the kernel | none |
| lake build | about 160 s; at most 2.1 GB per Lean process |

- **The full model cannot be executable Lean.** With every module, `instruction` has 342
  constructors. Lean's runtime allows 243 (`LeanMaxCtorTag`).
- **A further extension** means a new module subset and a new intake.

## Patches

| patch | applies to | why |
|---|---|---|
| `patches/sail/0001-lean-backend-qualify-assert.patch` | Sail's Lean backend | On Lean 4.36 `assert` is a `do` element, so `assert c msg` statements fail (209 errors, 480 sites). The backend emits `(PreSail.assert c msg : SailM Unit)`. |
| `patches/sail/0002-lean-backend-total-while.patch` | Sail's Lean backend | Lean's own `while` is partial (`Loop.forIn`), so the kernel cannot unfold it, and no theorem can say what a `while` computes. The backend now emits every `while` without a termination measure as a total loop with fuel (below). The model has one such `while`, Sail's top-level `loop`; only `Step.lean` changes. |
| `patches/sail-riscv/0001-lift-modules.patch` | sail-riscv | Three changes. (1) Module `lift_ext_off`: `currentlyEnabled` is false for the 51 extensions not selected. All are unsupported in the configuration, so upstream's clauses are false too; without it `init_model` fails a match. (2) Module `termination_lift`: upstream's termination measures, minus the 8 FD compressed constructors; upstream's `termination` module would select every extension. (3) Lean loop measures for the `repeat` loops of misaligned splitting, emitted as total `untilFuelM`. |
| `patches/lean-sail/0001-RegisterRef-match-outside-do.patch` | lean-sail `Sail/Sail.lean` | Lean 4.36's `do` elaborator fails the index unification of `match reg_ref with \| .Reg r` inside `do` (2 sites). The match moves out of the `do`. |
| `patches/model/0001-RvfiDii-legacy-do.patch` | generated `RvfiDii.lean` | `set_option backward.do.legacy true`. On Lean 4.36 a `do` block of `pure (...)` statements elaborates in time exponential in their number: `print_rvfi_exec` (19 such statements) ran for more than 9 min, against 6 s with the option. This is Lean issue #13858, fixed in v4.37.0-rc1 (PR #15682). Drop the patch when LiveHD moves to Lean ≥ 4.37. |
| `patches/model/0002-root-rename-main.patch` | generated `LeanRV32IMC.lean` | The generated root defines `main`; it is renamed `sail_io_main` so a driver can define its own. |
| `patches/RiscvExtrasLIFT.patch` | sail-riscv `handwritten_support/RiscvExtrasExecutable.lean` | Records how `RiscvExtrasLIFT.lean` was derived. The changes: the runtime's new module layout, `Arch` in `ConcurrencyInterfaceV1`, Lean's `toCtorIdx` renamed `ctorIdx`, and the LR/SC reservation functions as no-op stubs (they panicked at reset). |

- **Lean v4.29.** The same generation builds on Lean v4.29.0 without the lean-sail and
  model patches (checked before patch 0002). So only the `assert` keyword, the `do`-match change
  and the slow `do` are Lean 4.36 port issues.
- **Remaining panic stubs** in the extras sit on paths RV32IMC never reaches: the float functions,
  `plat_term_read`, `get_16_random_bits`.

## Patch 0002: `while` as a total loop with fuel

- **What the backend emits.** For the `k`-th `while` without a termination measure in a
  definition `f`, three local definitions (`let rec`), then a call:
  - `f.while_cond_<k>`: the condition, on the loop variables;
  - `f.while_body_<k>`: one iteration, on the loop variables;
  - `f.while_<k> fuel`: at most `fuel` iterations, each checking the condition first (lean-sail's
    `whileFuelM`, which the backend already used for loops with a measure);
  - the call runs `f.while_<k> (2 ^ 62)` from the loop variables' values.
- **Why `let rec`.** Lean lifts each to a named top-level definition, with the variables it uses
  as extra arguments, so the backend needs no closure analysis. Proofs name the definitions
  directly. Only lean-sail's combinator is in the scope of the `fuel` argument, so it hides no
  variable of the model.
- **The fuel.** `2 ^ 62` iterations: far more than any run makes, and a machine integer in Lean's
  runtime. A `while` that has not ended by then returns its loop variables, as `whileFuelM` does.
  This is the one difference from Sail's `while`.
- **General.** No RISC-V-specific code. Loops with a measure (`whileFuelM`/`untilFuelM` inline) and
  `repeat … until` without one are unchanged. No lean-sail patch is needed.
- **Checked beyond this model.** Sail's own Lean tests `loop.sail` and `early_return.sail`, and a
  LIFT test (nested loops, a `bits('n)` loop variable, an early return, a recursive function with
  a measure, two loops in one function), compile against lean-sail and compute the right values.

`loop` before (Lean's partial `while`):
```lean
    let mut loop_vars := (i, step_no)
    while (← (λ (i, step_no) => do (pure (not (← readReg htif_done)))) loop_vars) do
      let (i, step_no) := loop_vars
      loop_vars ← do
        let stepped ← do (try_step step_no true)
        ...
```
and after (total):
```lean
    let rec while_cond_0 (loop_vars : (Nat × Nat)) : SailM Bool := do
      let (i, step_no) := loop_vars
      (pure (not (← readReg htif_done)))
    let rec while_body_0 (loop_vars : (Nat × Nat)) : SailM (Nat × Nat) := do
      let (i, step_no) := loop_vars
      let stepped ← do (try_step step_no true)
      ...
    let rec while_0 (fuel : Nat) (loop_vars : (Nat × Nat)) : SailM (Nat × Nat) :=
      whileFuelM fuel while_cond_0 loop_vars while_body_0
    let loop_vars ← (while_0 (2 ^ 62) (i, step_no))
```
The bridge proves `loop () = (loop.while_0 (2 ^ 62) (0, 0) >>= fun _ => pure ())` by `rfl`
(`LIFTRVSail/Sail_Bridge/Loop.lean`).

## Memory semantics

- lean-sail's `readByte` fails on a byte never written.
- The oracle writes zeros into the first `fill` KiB of RAM before loading a program.
- The proofs state the relation "every RAM byte is present"; the runtime is not patched for it. The
  start theorem (`LIFTRVSail/Sail_Bridge/OracleStart.lean`) speaks of the oracle's start with the whole
  RAM filled (`fill:2097152`); the default fill is 64 KiB.

## Checks done at intake (2026-12-02)

- `check_intake.sh` with the Sail toolchain: the regenerated model equals `model/` byte for byte.
  The control (one appended line) fails, and so does a planted `sorry`.
- lake builds the model, `LIFTRVSail.SailAudit` (standard axioms only) and `lift_oracle`.
- `lift_oracle selftest`: the pass program and its control give PASS and FAIL(1), 9 instructions each.
- `lift_oracle` on 63 riscv-tests (rv32ui, um, uc and mi `-p`): 62 PASS and rv32ui-p-ma_data
  FAIL, as `../tests/oracle_riscv_tests.tsv` records.
  - Every verdict equals Spike 1.1.1's and sail_riscv_sim's.
  - The step counts equal sail_riscv_sim's.
  - minstret equals Spike's commit count on rv32ui, um and uc.
  - ma_data fails on all three, because misaligned accesses trap in this configuration.

## Checks done for patch 0002 (2026-12-03)

- `check_intake.sh` with the new build: the regenerated model equals `model/` byte for byte. With
  the build that has patch 0001 only it fails, in `Step.lean`.
- The model patches (`RvfiDii`'s `backward.do.legacy`, the root rename) apply unchanged;
  `gen_regs.py`'s `Regs.lean` is unchanged.
- lake builds the model, `LIFTRVSail.SailAudit` (now with `loop.while_0`) and `lift_oracle`.
- `lift_oracle` on the 63 riscv-tests: unchanged against `../tests/oracle_riscv_tests.tsv`.
  `tests/sail_loop_test.sh`: `loop:sail` and `loop:fuel` give the step driver's verdict and
  `minstret` on all 63.

## Regenerating

```
export SAIL_ROOT=<Sail at 0f70ee47, patched, built> SAIL_RISCV=<sail-riscv at e4e8d7d>
PATH=<dir with z3>:$PATH bash intake/generate.sh <out> --install   # replaces model/
bash intake/check_intake.sh <out2>                                  # must PASS byte for byte
python3 intake/gen_regs.py model/LeanRV32IMC/Defs.lean ../LIFTRVSail/Sail_Oracle/Regs.lean   # if the registers changed
```

Moving to a newer Sail or sail-riscv is a new intake. Update the commits above, rebase the patches,
regenerate, re-run every check, and update `../tests/oracle_riscv_tests.tsv` only after comparing
with Spike and sail_riscv_sim again.
