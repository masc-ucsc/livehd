# LIFT, RISC-V route 1: Sail's model refined into a fast interpreter (prefix `LIFTRVSail`)

The main route. It turns the official RISC-V spec into a fast simulator, and proves each step of
the way.

## The three layers

| layer | what | form | state |
|---|---|---|---|
| Sail | Sail RISC-V's RV32IMC model, translated to Lean by Sail | executable Lean; hash-map state in a monad; about 58k instructions/s | done (M1, `Sail/`) |
| `Arch` | the same ISA as a plain model, written for proofs | total functions over `BitVec`, one per Sail function; one `match` decoder | runs, the same as Sail at every step (M2.1, `LIFTRVSail/Arch`); proved equal in M2.4 |
| `Fast` | the simulator | machine words; registers in an `Array UInt32`; memory in `ByteArray` pages; the state passed as arguments of a tail-recursive loop | M2 |

Why not run Sail's model directly: its state is hash maps, its decoder tries 68 patterns in a row,
and every step goes through a monad. A probe of `Fast`'s shape ran about 2,500 to 3,500 times faster.

## The theorems

All kernel-only, with gate lines in `LIFTRVSail/Audit.lean` (or `SailAudit.lean` for those that
import the Sail model).

- **`Fast` refines `Arch`** (a data refinement, through `Fast.view`):
  ```lean
  theorem Fast.step_view (h : Fast.Inv P m) :
    Fast.Inv P (Fast.step P i m) ∧ Fast.view (Fast.step P i m) = Arch.step P i (Fast.view m)
  theorem Fast.runN_view : Fast.Inv P m → Fast.view (Fast.runN P s n m) = Arch.runN P s n (Fast.view m)
  ```
- **`Arch` equals Sail**, through `toSail` (Arch's state written into Sail's maps; every RAM byte
  present):
  ```lean
  theorem decode32_sail : encdec_backwards w (toSail a ρ ξ) = .ok (Instr.toSail (Arch.decode32 (en a) w)) _
  theorem exec_<INSN> (hwf) : execute (<INSN> …) (toSail a ρ ξ) = .ok RETIRE_SUCCESS (toSail (Arch.exec… a) ρ ξ)
  theorem fast_eq_sail : ∀ n ξ, ∃ ξ', sailRunN n (toSail (Fast.view m) ρ ξ)
                                    = .ok () (toSail (Fast.view (Fast.runN P sailTime n m)) ρ ξ')
  ```
  - The decoder lemma covers all 2^32 words. It splits Sail's chain of decode attempts into one lemma
    per alternative, then splits on the opcode and funct fields.
  - There is one lemma per instruction, about 60 in all. Each follows a template: M0's `exec_ADD`,
    with the register lemmas it shares, took 195 lines, 34 s to elaborate and under 2 s in the kernel.
  - Sail's top-level `loop` is a `while`, which the kernel cannot unfold. The proofs use
    `sailRunN`, a copy with fuel, and a test compares it with the compiled `loop`.
  - While the proofs grow, the result is stated per class of instructions (`fast_eq_sail_on C`),
    and `lift_run stats` reports the share of executed instructions that are in proved classes.
- **Time:** interrupts are taken only between instructions. The counters and the interrupt lines are
  inputs from a schedule, and `fast_eq_sail_sched` holds for every schedule.

## The link to the RTL (milestone M3)

**M3a, the generic theorem**, proved once for every spec, profile and design:
```lean
theorem LIFT.fast_rtl_streams (Sp : EventSpec) (P : Profile) (hP : (Fast.exec P img).Refines Sp)
    (D : DesignCert) (α : ObsMap D Sp) (hD : RefinesR D α Sp) (hE : EnvObeys D α (env img)) :
    ∀ n m c, PrefixAgree (chanOf c (Fast.events P img n)) (implStreamR D α c m)
```
- `hP` links LIFT to the spec. It is proved once per spec or profile.
- `hD` is the only per-design fact. It comes from a refinement check (SAT or IC3, verified LRAT),
  whose verdict is an F1 axiom outside LiveHD.
- `hE` is the memory hypothesis: loads read the last store to their address.
- The proof is a generic composition lemma, `refmap_compose_exec` (`HDLProof/Check/RefMapExec.lean`).
- A toy core in LiveHD's fixtures tests it. A mutated toy core must fail its check.

**M3c, instance B, the commit level, for any core with an RVFI port:**
- The spec is `CommitSpec P`: `Arch` emitting one commit record per instruction. There is one per
  profile, not per core.
- Its certificate `C_P` is proved equal to `Arch`'s commit step once per profile.
- Per core: an observation map from the RVFI signals to a commit record, and one check.
- First PicoRV32 (cross-checked with instance A), then a second in-order core.

**M3b, instance A, the bus level, PicoRV32 through the ISA spec S:**

| step | what |
|---|---|
| R1-L0 | the RTL refinement's F1 axioms re-issued on DCERT4 certificates (outside LiveHD) |
| R1-L1 | translation validation of S: `S.F.correct : S.F e i st = interpretDesign S.DS e i st` |
| R1-L2 | `SL`, a readable Lean model of S, proved to refine S |
| R1-L3 | the `pico` profile proved to refine `SL`: `Pico.exec_refines` |
| R1-L4 | the generic composition lemma of M3a |
| R1-L5 | `Pico.fast_rtl_streams`: M3a's theorem at the spec S and the `pico` profile, still quantified over the design |

## Speed steps (each proved against `Arch` before it is used)

| step | what | proof | target |
|---|---|---|---|
| O0 | plain fetch, decode, execute; flat RAM | `Fast.step_view` | — |
| O1 | the state as loop arguments, unboxed words, profile folding | same | T0: ≥ 5 MIPS (M2) |
| O2 | a decode cache keyed by pc, cleared by stores, FENCE.I and `misa` writes | `DCacheSound` | — |
| O3 | basic blocks, chained | `BlockSound` (`execBlock = step^[len]`) | T1: ≥ 30 MIPS (M5) |
| O4 | superinstructions, if needed | one fusion lemma each | T2: Spike's speed |

M0's probe of the O1 shape already ran 145 to 206 MIPS (Spike: 239 to 324).

## Milestones

| id | content | state |
|---|---|---|
| M0 | probes: Sail on Lean 4.36, proof cost, interpreter speed | done |
| M1 | the Sail intake and the oracle | done |
| M2 | RV32I proved: `Arch`, `Fast`, `decode32_sail`, `fast_eq_sail_on ClassI`; riscv-tests against Spike and Sail; ≥ 5 MIPS | M2.1 done: `Arch` runs, in lockstep with Sail (`lift_lockstep`); next M2.2 `Fast` |
| M3a | the generic RTL theorem and its composition lemma; the toy fixture core | |
| M3b | instance A: PicoRV32 through S, R1-L0 to R1-L5 | |
| M3c | instance B: `CommitSpec`, its certificate, PicoRV32 through RVFI, a second core | |
| M4 | RV32IMC: M, Zicsr, Zicntr, Zifencei, C, MRET, WFI, interrupts; the unconditional theorem | |
| M5 | speed O2 and O3 | |
| M6 | checkpoints, the paged-memory default, format documents | |

## What is here

| path | what | built by |
|---|---|---|
| `Sail/` | the reference: Sail RISC-V's RV32IMC model as executable Lean (`LeanRV32IMC`), its intake and patches (`Sail/README.md`, `Sail/INTAKE.md`) | lake |
| `LIFTRVSail/Profile.lean` | the profiles: `rv32imc`, `rv32i`, `pico` | `.build-proj.sh` |
| `LIFTRVSail/Arch/` | `Arch`: Sail's RV32IMC configuration as plain functions over `BitVec`, `Nat` and `Bool`, one per Sail function with Sail's name and case structure (`Types`, `Machine`: the state, the configuration's constants, the reset; `Csr`, `Mem`: the platform, CLINT, HTIF and memory accesses; `Trap`, `Decode`, `Exec`, `Step`: `try_step` and the driver's clock). It imports no Sail. Compressed instructions are not modelled yet (M4), except the all-zero illegal one | `.build-proj.sh` (lake too, for the lockstep) |
| `LIFTRVSail/Audit.lean` | the axiom gate lines of the route's own theorems, and of `Arch`'s entry points (`try_step`, `driverStep`, `tick_clock`, `ext_decode`, `init`) | `.build-proj.sh` |
| `LIFTRVSail/SailAudit.lean` | the axiom gate lines of the Sail model's entry points (decoder, `execute`, `try_step`, `loop`) | lake |
| `LIFTRVSail/Oracle/` | `lift_oracle`: the Sail model as a test oracle on an ELF, and its self-test (`Asm.lean`: RV32I, M and Zicsr encoders for programs assembled at test time; `Regs.lean`: generated by `Sail/intake/gen_regs.py`). `lift_lockstep` (`Lockstep.lean`): `Arch` and the Sail model side by side, compared after every step (pc, x1..x31, the privilege, every CSR `Arch` models, HTIF, the bytes each store wrote, and the Sail registers `Arch` takes as constants); its programs (`Programs.lean`: directed self-tests and random programs from a seed) | lake |
| `tests/` | `sail_oracle_test.sh` (full tier: build, gate, self-test); `oracle_riscv_tests.sh` with `oracle_riscv_tests.tsv` (full tier, `RISCV_TESTS`: 63 riscv-tests, expected verdict, steps, minstret); `lockstep_test.sh` (full tier: the lockstep's control, self-tests, 100 random programs, decoder sweep); `lockstep_riscv_tests.sh` (full tier, `RISCV_TESTS`: the lockstep on the same 63 riscv-tests) | — |

## Run the oracle

```
bash Sail/intake/fetch_runtime.sh                     # once: lean-sail, the runtime
cd ../../../../formal/lean
lake build LIFTRVSail.SailAudit lift_oracle
.lake/build/bin/lift_oracle selftest
.lake/build/bin/lift_oracle $RISCV_TESTS/rv32ui-p-add  # prints PASS, steps, minstret, speed
```

## Run the lockstep (`Arch` against Sail)

```
lake build lift_lockstep
.lake/build/bin/lift_lockstep selftest                 # directed programs: traps, interrupts, User mode, counters, HTIF
.lake/build/bin/lift_lockstep control                  # the harness reports perturbations of Arch
.lake/build/bin/lift_lockstep random                   # 100 random programs, seeds 1..100, at most 2000 steps each
.lake/build/bin/lift_lockstep decode                   # Arch's decoder against Sail's on 1.4 million words
.lake/build/bin/lift_lockstep $RISCV_TESTS/rv32ui-p-add
```

Each program prints `SAME`, `DIFF` (with the step, the instruction and the differing fields),
`UNSUPPORTED` (a compressed instruction; `Arch` models C at M4) or `ERROR` (Sail's model failed).
On the 63 riscv-tests of `tests/oracle_riscv_tests.tsv`, 61 run the same to their end; rv32uc-p-rvc
and rv32mi-p-ma_fetch run the same up to their first compressed instruction.

## Trust base of this route

- Proved in the kernel: everything from `Fast` up to Sail's Lean model.
- Tested, not proved: Sail's translation of the RISC-V spec into Lean. The oracle's runs against
  Spike and Sail's C emulator test it.
- For the RTL link: each design's refinement verdict (an F1 axiom), the memory hypothesis, and the
  RTL → certificate front end.
