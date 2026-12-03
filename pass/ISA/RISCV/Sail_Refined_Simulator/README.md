# LIFT, RISC-V route 1: Sail's model refined into a fast interpreter (prefix `LIFTRVSail`)

The main route. It turns the official RISC-V spec into a fast simulator, and proves each step of
the way.

## The three layers

| layer | what | form | state |
|---|---|---|---|
| Sail | Sail RISC-V's RV32IMC model, translated to Lean by Sail | executable Lean; hash-map state in a monad; about 58k instructions/s | done (M1, `Sail/`) |
| `Arch` | the same ISA as a plain model, written for proofs | total functions over `BitVec`, one per Sail function; one `match` decoder | runs, the same as Sail at every step (M2.1, `LIFTRVSail/Arch`); proved equal in M2.4 |
| `Fast` | the simulator | machine words; registers in an `Array UInt32`; memory in `ByteArray` pages; the state passed as arguments of a tail-recursive loop; a fast path for the base-integer and M instructions that do not trap, `Arch`'s own step for the rest | runs, the same as `Arch` at every step (M2.2, `LIFTRVSail/Fast`, `lift_run`); proved equal in M2.3 |

Why not run Sail's model directly: its state is hash maps, its decoder tries 68 patterns in a row,
and every step goes through a monad. A probe of `Fast`'s shape ran about 2,500 to 3,500 times faster.

## The theorems

All kernel-only, with gate lines in `LIFTRVSail/Audit.lean` (or `SailAudit.lean` for those that
import the Sail model).

- **`Fast` refines `Arch`** (a data refinement, through `Fast.view`; proved, milestone M2.3,
  `LIFTRVSail/Proof/ArchFast.lean`):
  ```lean
  theorem Fast.step_view (m : M) (h : Proof.Inv m) :
    (∀ m', step m = some m' → Proof.Inv m') ∧ (step m).map view = Arch.driverStep (view m).1 (view m).2
  theorem Fast.runN_view (n : Nat) (m : M) (h : Proof.Inv m) :
    (view (runN n m).1, (runN n m).2) = archRunN n (view m)
  theorem Fast.loop_eq_runN (n : Nat) (m : M) :
    loop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n = runN n m
  theorem Fast.run_init (entry tohost pages) (hp : PagesOK pages) (n : Nat) :
    (view (run (init entry tohost pages) n).1, (run (init entry tohost pages) n).2) =
      archRunN n (Arch.init entry.toBitVec (tohost.map (·.toBitVec)) (viewMem pages), 0)
  ```
  - `view` is `Arch`'s state (and the driver's tick count) of a `Fast` state; `Inv` says the register
    array has 33 entries with entry 0 zero, every page is empty or full, and the HTIF window's bounds
    are those of `tohost`.
  - `Arch.driverStep` is `Arch`'s step with the driver's clock: Sail's `try_step`, then `tick_clock`
    every second step. `archRunN` is the driver loop, which stops when HTIF is done.
  - `run_init` covers what `lift_run` runs: `Fast.run` from the start state is `Arch`'s driver loop
    from `Arch.init`.
  - How it is proved:
    - the slow path once, for every case (`Proof/Slow.lean`): `view` undoes `ofArch`, given three
      facts about every `Arch` step (`Proof/Frame.lean`): memory changes only at the bytes of the
      instruction's store, `nextPC` is `pc`, the tick count stays 0 or 1;
    - the fast path class by class (`Proof/FastPath.lean`): the decoder's path facts
      (`Proof/DecSpec.lean`), then for each instruction what `Arch` computes on `BitVec` and `Int`
      equals what `Fast` computes on machine words (`Rtype`, `Itype`, `Branch`, `Load`, `Store`,
      `MulDiv`), and the end of the step (`minstret`, the clock tick) is `Arch`'s (`Proof/Fin.lean`).
  - Bit-level facts are proved with `simp`, `omega` and `decide` on small domains (one bit position
    at a time), with no `bv_decide` and no native evaluation.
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

Measured on `lift_run` (M2.2, 2026-12-03; M0's four workloads of about 10^8 instructions, one
pinned CPU with an idle sibling, median of 5; `census/LIFT_speed.tsv`): 40 to 55 MIPS, against 132 to
190 for M0's v8 probe (which has a decode cache and no interrupts, clock or HTIF checks) and 221 to
299 for Spike. The gap to the probe is the per-step decode (no cache yet, O2) and the checks every
step makes (interrupts, the HTIF window, the clock tick).

## Milestones

| id | content | state |
|---|---|---|
| M0 | probes: Sail on Lean 4.36, proof cost, interpreter speed | done |
| M1 | the Sail intake and the oracle | done |
| M2 | RV32I proved: `Arch`, `Fast`, `decode32_sail`, `fast_eq_sail_on ClassI`; riscv-tests against Spike and Sail; ≥ 5 MIPS | M2.1 done: `Arch` runs, in lockstep with Sail (`lift_lockstep`). M2.2 done: `Fast` and `lift_run` run what `Arch` runs, in lockstep with it; riscv-tests' commit logs equal Spike's and Sail's up to explained differences; 40 to 55 MIPS on M0's workloads. M2.3 done: `Fast` refines `Arch`, every step, kernel-only (`Fast.step_view`, `Fast.runN_view`). Next M2.4: `Arch` equals Sail |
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
| `LIFTRVSail/Fast/` | `Fast`, the simulator (`Mem`: memory in 4 KiB `ByteArray` pages, and its view as `LIFT.Mem`; `State`: the state, `view` as `Arch`'s state and `ofArch` back; `Decode`: the fast path's decoder; `Step`: the fast path, the slow path through `Arch.driverStep`, the run loop; `Log`: program loading and the commit log; `Lockstep`: `Fast` against `Arch`, step by step). It imports no Sail | `.build-proj.sh`; natives by `build-opt.sh` |
| `LIFTRVSail/Proof/` | the proof that `Fast` refines `Arch` (`ArchFast.lean`: `Fast.step_view`, `Fast.runN_view`, `Fast.loop_eq_runN`, `Fast.run_init`; the other modules are its lemmas, each with a header saying what it proves). Kernel-only | `.build-proj.sh` (about 1 minute) |
| `LIFTRVSail/Audit.lean` | the axiom gate lines of the route's own theorems (`Fast` refines `Arch` and its main lemmas), and of `Arch`'s entry points (`try_step`, `driverStep`, `tick_clock`, `ext_decode`, `init`) and `Fast`'s (`step`, `runN`, `loop`, `init`) | `.build-proj.sh` |
| `sim/lift_run.lean` | `lift_run`, the simulator's driver | `.build-proj.sh` (its imports); natives by `build-opt.sh` |
| `formats/commit_log.md` | the commit log of `lift_run` (Spike's `--log-commits` syntax), and how it is compared with Spike's and Sail's | — |
| `LIFTRVSail/SailAudit.lean` | the axiom gate lines of the Sail model's entry points (decoder, `execute`, `try_step`, `loop`) | lake |
| `LIFTRVSail/Oracle/` | `lift_oracle`: the Sail model as a test oracle on an ELF, and its self-test (`Asm.lean`: RV32I, M and Zicsr encoders for programs assembled at test time; `Regs.lean`: generated by `Sail/intake/gen_regs.py`). `lift_lockstep` (`Lockstep.lean`): `Arch` and the Sail model side by side, compared after every step (pc, x1..x31, the privilege, every CSR `Arch` models, HTIF, the bytes each store wrote, and the Sail registers `Arch` takes as constants); its programs (`Programs.lean`: directed self-tests and random programs from a seed) | lake |
| `tests/` | `sail_oracle_test.sh` (full tier: build, gate, self-test); `oracle_riscv_tests.sh` with `oracle_riscv_tests.tsv` (full tier, `RISCV_TESTS`: 63 riscv-tests, expected verdict, steps, minstret); `lockstep_test.sh` (full tier: the lockstep's control, self-tests, 100 random programs, decoder sweep); `lockstep_riscv_tests.sh` (full tier, `RISCV_TESTS`: the lockstep on the same 63 riscv-tests); `fast_lockstep.lean` (`Fast` against `Arch`: self-tests, control, random programs, an ELF) with `fast_lockstep_test.sh` (quick tier: natives built, control, self-tests, 100 random programs, an SLT/SLTU mutant of `Fast` that must be caught); `fast_riscv_tests.sh` (full tier, `RISCV_TESTS`: `lift_run` and the lockstep on the 63 riscv-tests); `fast_diff_test.sh` with `commit_diff.py` (full tier, `RISCV_TESTS`, `SPIKE`, `SAIL_SIM`: commit logs against Spike's and sail_riscv_sim's) | — |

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

## Run the simulator (`lift_run`)

```
cd ../../../../formal/lean
NO_DEFAULT_ROOTS=1 ROOT=$PWD/../../generated/lift_nat bash Futamura_Projection_Scripts/build-opt.sh \
  ../../pass/ISA/RISCV/Sail_Refined_Simulator/sim/lift_run.lean
X=../../generated/lift_nat/nat/lift_run
$X $RISCV_TESTS/rv32ui-p-add                       # rv32ui-p-add PASS steps=508 minstret=503 time_s=… mips=…
$X prog.elf max:1000000 stats                      # adds fast=… slow=… fast_pct=…: steps on each path
$X prog.elf log:commits:prog.log                   # the commit log (formats/commit_log.md)
```

- The start is `lift_oracle`'s: the ELF's segments, the pc at its entry, HTIF at its `tohost`
  symbol, Sail's reset. The loop is the oracle's: a step, and the clock every second step.
- It stops when HTIF reports the end, at a compressed instruction (`UNSUPPORTED`), or after `max`
  steps (default 10^10).
- On the 63 riscv-tests of `tests/oracle_riscv_tests.tsv` it gives the table's verdict, steps and
  minstret; rv32uc-p-rvc and rv32mi-p-ma_fetch stop at their first compressed instruction.

### How `Fast` is built

- **State.** pc, the registers (an `Array UInt32` of 33: x0..x31 with entry 0 always 0, and
  `Arch`'s stored x0 in entry 32), the pages, `minstret`, `mcycle`, `mtime`, `mip`, Sail's
  `minstret_increment` and the driver's tick count change on the fast path; every other CSR, the
  privilege and the HTIF device sit in a record `K` the fast path only reads. The run loop takes
  these fields as its arguments, so a step of the fast path is a jump back to the loop's start,
  with no allocation.
- **Memory.** 2^20 pages of 4 KiB cover the 32-bit space; a page never written is empty and reads
  as zeros. Only RAM is read and written on the fast path; ROM, the CLINT and HTIF go through the
  slow path. `viewMem` is the pages as `Arch`'s memory.
- **The fast path** runs an instruction when no interrupt can be taken, the pc is 4-aligned in
  RAM outside the HTIF window, `fastDecode` knows it (RV32I without SYSTEM, M, FENCE), and it
  cannot trap (aligned RAM accesses outside the HTIF window; jumps to 4-aligned targets or C on).
  Then `minstret` and, every second step, the clock tick, as `Arch` does them.
- **The slow path** is everything else: `view` to `Arch`'s state, `Arch.driverStep`, and back
  (`ofArch`). `Arch`'s memory is a function, so the pages are updated only at the bytes of the
  instruction's store (`footprint`); the proofs show that nothing else changes.
- **No decode cache yet.** Each step decodes its word (speed step O1). The cache is O2.

## Trust base of this route

- Proved in the kernel: everything from `Fast` up to Sail's Lean model.
- Tested, not proved: Sail's translation of the RISC-V spec into Lean. The oracle's runs against
  Spike and Sail's C emulator test it.
- For the RTL link: each design's refinement verdict (an F1 axiom), the memory hypothesis, and the
  RTL → certificate front end.
