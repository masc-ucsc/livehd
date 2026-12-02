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
  Apply `patches/sail/*.patch`, then `dune build`. Its build is `SAIL_ROOT`.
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
| total fuel loops (`untilFuelM`) | 2: vmem_read, vmem_write_addr |
| still opaque to the kernel | Sail's top-level `loop` (a `while`); it compiles and runs, and proofs use a fuel copy |
| lake build | about 160 s; at most 2.1 GB per Lean process |

- **The full model cannot be executable Lean.** With every module, `instruction` has 342
  constructors. Lean's runtime allows 243 (`LeanMaxCtorTag`).
- **A further extension** means a new module subset and a new intake.

## Patches

| patch | applies to | why |
|---|---|---|
| `patches/sail/0001-lean-backend-qualify-assert.patch` | Sail's Lean backend | On Lean 4.36 `assert` is a `do` element, so `assert c msg` statements fail (209 errors, 480 sites). The backend emits `(PreSail.assert c msg : SailM Unit)`. |
| `patches/sail-riscv/0001-lift-modules.patch` | sail-riscv | Three changes. (1) Module `lift_ext_off`: `currentlyEnabled` is false for the 51 extensions not selected. All are unsupported in the configuration, so upstream's clauses are false too; without it `init_model` fails a match. (2) Module `termination_lift`: upstream's termination measures, minus the 8 FD compressed constructors; upstream's `termination` module would select every extension. (3) Lean loop measures for the `repeat` loops of misaligned splitting, emitted as total `untilFuelM`. |
| `patches/lean-sail/0001-RegisterRef-match-outside-do.patch` | lean-sail `Sail/Sail.lean` | Lean 4.36's `do` elaborator fails the index unification of `match reg_ref with \| .Reg r` inside `do` (2 sites). The match moves out of the `do`. |
| `patches/model/0001-RvfiDii-legacy-do.patch` | generated `RvfiDii.lean` | `set_option backward.do.legacy true`. On Lean 4.36 a `do` block of `pure (...)` statements elaborates in time exponential in their number: `print_rvfi_exec` (19 such statements) ran for more than 9 min, against 6 s with the option. This is Lean issue #13858, fixed in v4.37.0-rc1 (PR #15682). Drop the patch when LiveHD moves to Lean ≥ 4.37. |
| `patches/model/0002-root-rename-main.patch` | generated `LeanRV32IMC.lean` | The generated root defines `main`; it is renamed `sail_io_main` so a driver can define its own. |
| `patches/RiscvExtrasLIFT.patch` | sail-riscv `handwritten_support/RiscvExtrasExecutable.lean` | Records how `RiscvExtrasLIFT.lean` was derived. The changes: the runtime's new module layout, `Arch` in `ConcurrencyInterfaceV1`, Lean's `toCtorIdx` renamed `ctorIdx`, and the LR/SC reservation functions as no-op stubs (they panicked at reset). |

- **Lean v4.29.** The same generation builds on Lean v4.29.0 without the lean-sail and
  model patches. So only the `assert` keyword, the `do`-match change and the slow `do` are Lean
  4.36 port issues.
- **Remaining panic stubs** in the extras sit on paths RV32IMC never reaches: the float functions,
  `plat_term_read`, `get_16_random_bits`.

## Memory semantics

- lean-sail's `readByte` fails on a byte never written.
- The oracle writes zeros into the first `fill` KiB of RAM before loading a program.
- The proofs state the relation "every RAM byte is present"; the runtime is not patched for it.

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

## Regenerating

```
export SAIL_ROOT=<Sail at 0f70ee47, patched, built> SAIL_RISCV=<sail-riscv at e4e8d7d>
PATH=<dir with z3>:$PATH bash intake/generate.sh <out> --install   # replaces model/
bash intake/check_intake.sh <out2>                                  # must PASS byte for byte
python3 intake/gen_regs.py model/LeanRV32IMC/Defs.lean ../LIFTRVSail/Oracle/Regs.lean   # if the registers changed
```

Moving to a newer Sail or sail-riscv is a new intake. Update the commits above, rebase the patches,
regenerate, re-run every check, and update `../tests/oracle_riscv_tests.tsv` only after comparing
with Spike and sail_riscv_sim again.
