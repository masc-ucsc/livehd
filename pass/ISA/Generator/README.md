# Generating ISA simulators, for any ISA

This folder is for building a proved ISA simulator from a formal ISA spec, for any ISA. Its first
pieces exist: `ISem`, an IR for what one instruction does, and a program that reads a reference
model's instructions into it, with proofs (milestone G1); and the bridge to a second model through
the terms: one simulation theorem for every term, and the second model's step proved equal to each
term by the same program (milestone G2); since G5a, the reference model's instruction bodies read off
Sail's own `execute` (the reading of `../Shared/LIFT/ISemRead.lean`), written to a generated module by this
folder's `gen_isem_terms.py`, and `RV32_Arch_Model.execute` and `RV64_Arch_Model.execute` defined as those terms run. The code is
ISA-independent and lives in `../Shared/LIFT` (prefix `LIFT`); RISC-V's use of it is in
`../RISCV/Sail_Refined_Simulator`. This folder holds the design and the generator's scripts.

## Why a generator

Route 1 for RISC-V has three layers (`../RISCV/Sail_Refined_Simulator/README.md`):
1. Sail's model, the reference;
2. `RV32_Arch_Model`, a plain model over `BitVec`, proved equal to Sail per instruction (M2.4); since G5a its
   instruction bodies are `ISem` terms read off Sail, and only its control layer is written by hand;
3. `Fast_Engine`, the simulator over machine words, proved equal to `RV32_Arch_Model` (M2.3).

Each layer was written by hand, and each proof was written instruction by instruction. The plan
(milestones G1 to G5) makes the flow a compiler, as LiveHD does for RTL: an IR, its meaning, and
passes proved once for all terms. Sail models exist for RISC-V, Arm (from Arm's ASL), CHERI, MIPS
and others, so a generator would give each of them a proved simulator.

## G1 (done): `ISem`, and `RV32_Arch_Model`'s instructions read into it

### The IR (`../Shared/LIFT/ISem.lean`)

- **Expressions** `Expr S Γ t`: a bit vector of any width, or a Boolean. They read the state before
  the instruction (`pc`, the fall-through pc `npc`, `reg r`, `csr c`), the instruction's fields and
  the values of earlier loads (typed variables of the context `Γ`), and constants. Operators: add,
  sub, mul, and, or, xor, not, udiv, urem, sdiv, srem, the three high products, the three shifts,
  zero and sign extension, extract, concatenation, `ofBool`, `ite`, and on Booleans `eq`, `ult`,
  `slt`, `bit`, and, or, not.
- **Statements** `Stmt S C Γ`: register write, next-pc write, CSR write at a literal number, a
  branch, a load of `n` bytes (binds its value), a store of `n` bytes, retire, trap with a cause and a
  value. Each effect names the rest of the instruction.
- **The system part** (milestone M4, CSR and system instructions; constructors added after the old
  ones, which keep their meaning): the privilege `Expr.priv` and the CSR access check `Expr.csrOK`; a
  CSR read and write at a computed number (`Stmt.rdcsr`, which binds the value, and `Stmt.wrcsr`,
  reached only where the interface's check passes: `Stmt.AccessOK`); the return from a trap handler
  (`Stmt.xret`, which binds the pc to resume at); and the outcomes `illegal`, `wait` and `trapAt` (a
  trap with a cause and no value at a pc).
- **Meaning:** `Expr.eval` and `Stmt.exec`, on any state `σ` with an interface `Iface S C σ`: pc,
  fall-through pc and its update, register read and write, memory read and write (each may fault),
  CSR read and write, the privilege, the CSR access check, the trap return. Expressions read the
  state before the instruction; effects change the current state.
- **Parameters:** `Sig` holds the ISA's widths (RV32: `LIFTRV.isemSig`, 32/5/12); `C` is its type
  of trap causes.
- **Route 2:** its expression language `IExpr` is a fragment of `Expr`. `IExpr.toISem` and
  `IExpr.toISem_eval` (`../RISCV/RTL_Derived_ILA_Simulator/LIFTRVIla/ISem.lean`) embed it with its
  value kept, so an ILA class read off the RTL can be an `ISem` term too.

### The reifier (`../Shared/LIFT/ISemReify.lean`)

`isem_table` takes a list of instruction kinds (a name, the fields, the model's instruction) and,
for each, runs `isem_reify`:
1. **Symbolic execution.** It unfolds the model's `execute` on the instruction, with the fields as
   variables, and simplifies with the ISA's simp set. A branch of the result is split, each side
   simplified under its condition. A memory call is replaced by its success value. What is left is
   a result and a chain of writes on the state. Values are read operator by operator into `Expr`.
2. **Proof.** Both sides, the model's `execute` and the term run on the model's state, are
   simplified with the same set; every `if` is split; every memory call is case-split on its
   result; each case closes by reflexivity. The kernel checks the proof. The reifier is not trusted.
3. **Output:** `sem_<NAME>` and `sem_<NAME>.eq`; a certified table (each row carries its proof);
   the dispatch `semOf` from the model's instruction type, and `semOf.sound`.

An ISA gives the reifier a `Config`: its widths, cause and instruction types, interface and run
function, its simp set, the names of its register and pc writes and memory calls, and its result
constructors.

### What G1 produced for RISC-V

- 62 terms: RV32I's base integer instructions (ClassI of the Sail proofs), M, and since M4 the CSR
  and system instructions (CSRRW, CSRRS, CSRRC and their immediate forms, ECALL, EBREAK, MRET, SRET,
  WFI, FENCE.I, FENCE.TSO, the reserved fences, ILLEGAL). They build, with their proofs, the table,
  `semOf` and its proof, in about 12 s.
- Each theorem holds for every machine and every field value, with no assumption. The terms keep
  every case `RV32_Arch_Model` has: a jump to a target with bit 1 set while `misa.C` is off traps; loads and
  stores check alignment, then go through the platform (RAM, ROM, CLINT, HTIF, or an access fault)
  behind the interface; division by zero.
- Term sizes (nodes): 1 for FENCE, 7 to 14 for the operations (14: DIV and DIVU), 24 to 33 for
  the jumps and branches, 11 for one-byte loads and stores, 28 for the others (the alignment test).
- Hand-written: the 46 rows (which instruction kinds exist and their fields), the configuration,
  and lemmas that turn Sail's spellings into `ISem` operators. These are proved once:
  - ISA-independent (`LIFT/ISemOps.lean`, 15 lemmas): a bit test `x[i] == 1`; signed and unsigned
    compares on `toInt`/`toNat`; an alignment test `x.toNat % n == 0`; Sail's arithmetic shift
    (sign extension, then extract); the low product and the three high products taken on `Int`;
    `-1` as all ones;
  - about `RV32_Arch_Model`'s helpers (`LIFTRV32Sail/ISemIface.lean`, 8 lemmas): Bare translation, `access`,
    `bool_to_bits`, `shift_right_arith`, and the four quotient and remainder formulas of Sail
    RISC-V's DIV, DIVU, REM, REMU (on `Int`, with Sail's division by zero and its clamp).
- The compressed instructions (M4: C) added no row in G1 (since G5a they have rows of their own, read off
  Sail's `execute_C_*`, `semOfC`): each one's `execute` is its base instruction's
  (`RV32_Arch_Model.expandC`, the call in its `execute_C_*`), so its term is that row's (`execute_C_eq_isem`,
  `RISCV/Sail_Refined_Simulator/LIFTRV32Sail/ISemTerms_Compressed.lean`), and Sail's `execute` on it is Sail's on the
  base instruction (`sail_execute_C_isem`, `Sail_Bridge/ExecCmp.lean`). Not covered (`semOf` gives `none`):
  `C_UNSUPPORTED` (decoded by nothing since M4's C slice) and LWU.

## G2 (done): the bridge to Sail through `ISem`

M2.4 proved `RV32_Arch_Model` equal to Sail's model with one lemma per instruction family (`Sail_Bridge/Exec*.lean`,
about 290 lines, plus the shared `Rel` and memory lemmas). G2 proves it through the `ISem` terms, in
two parts that compose with G1. The code is `../Shared/LIFT/ISemSim.lean` and
`../Shared/LIFT/ISemBridge.lean` (ISA-independent), and for RISC-V
`../RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Sail_Bridge/ISemSail*.lean` (lake: they import the Sail model).

### Once, for every term: the simulation (`LIFT/ISemSim.lean`)

- Two interfaces `I₁`, `I₂` (`Iface`, unchanged) and a relation `R` between their states form a
  simulation (`Sim`) when, under `R`, reads agree and writes keep `R`; memory operations only where
  an `ok` predicate accepts the access, CSR reads and writes only for accepted numbers.
- `Stmt.run_sim`, by induction on `Stmt` (and `Expr.eval_sim` on `Expr`): under a simulation, a term
  run on both from related states gives the same outcome and related final states, if it reads and
  writes only accepted CSRs (`Stmt.csrsIn`, syntactic) and every access its run on `I₁` reaches is
  accepted (`Stmt.AccessOK`).
- RISC-V: Sail's state gets a pure interface from Sail's own operations (`sailIface`: `readReg`,
  `rX_bits`/`wX_bits`, `mem_read`/`mem_write_value`, `read_CSR`/`write_CSR`). `Rel` with the frame
  is a simulation with `archIface` (`sailSim`), from M2.4's lemmas (`Rel.readReg`, `Rel.rX_bits`,
  `Rel.wX`, `Rel.setNextPC`, `Rel.mem_read`, `Rel.mem_write_value`, `Rel.writeBytes`); accepted
  accesses are `MemOK` (aligned, RAM, not a device), accepted CSR reads `misa`, no CSR write.
  `sail_sim` is the theorem for every term.

### Per instruction, generated: the second model's step is the term (`LIFT/ISemBridge.lean`)

- `isem_bridge cfg`, a tactic, is G1's proof procedure for a second model: on a goal
  `model s instr = run t env s` it simplifies both sides with one set, splits every `if`,
  case-splits every remaining memory call, and closes each case by `rfl`. The configuration
  (`BridgeConfig`, extending G1's `Config`) adds what a monadic, partial model needs: definitions
  to unfold in the hypotheses (the instruction's side condition) and lemmas to apply to them
  (each primitive action's value and state under the relation); their instances become rewrite
  rules.
- RISC-V (`Sail_Bridge/ISemSailReify.lean`, `sailBridge`): `RV32_Arch_Model`'s simp set (so both sides end in G1's
  normal form), Sail's instructions and spellings, the monad by rewriting (`sail_bind_apply`: a
  `bind` applied to a state is a `match` on the first result; `bind` is never unfolded in the
  proof, so the kernel checks rewrites and computes no hash-map operation), and Sail's actions
  under `Rel` and `ExecSide` (`rX_bits`, the pc reads, `jump_to`, `update_elp_state`,
  `is_fiom_active`, `vmem_read`/`vmem_write` on a `MemOK` access, `sailIface`'s reads).
- The rows are G1's: `sail_semOf_sound` splits `semOf` into its 46 cases and runs the tactic on
  each (`Sail_Bridge/ISemSailTerms.lean`). Every case closes; about 8 s for the 46 and the control. The
  program is not trusted: the kernel checks each case, and `#isem_bridge_refuses` (the control,
  built with the proofs) fails the build if the tactic proves Sail's ADD against SUB's term or LW
  against LH's.
- Why under hypotheses: Sail's `execute` can fail (a register missing from its map, an assertion
  such as `jump_to`'s even target) and reads registers the terms do not (Zicfilp in JALR, FIOM in
  FENCE), and its memory map faults on a byte never written. So its equation holds under `Rel` and
  the side condition, as M2.4's lemmas do.

### The composition

`exec_isem`: `RV32_Arch_Model.execute = archRun term` (G1, `execute_eq_isem`), `archRun term ~ sailRun term`
(`sail_sim_run`), `sailRun term = Sail's execute` (`sail_semOf_sound`). It gives M2.4's `ExecRel`
for every instruction in the table, under `Rel` and M2.4's `ExecSide`:
- **new:** the 8 kinds of M (`exec_M`), with no side condition;
- ClassI again (`exec_classI_isem`), except the RV64 shape `LOAD _ _ _ true 4` (no row; never
  decoded). M2.4's lemmas and `exec_classI` are unchanged.

Since M4's first slice the table's instructions are in the step and run theorems too, M included
(`Sail_Bridge/ClassIM.lean`: `StepIM`, `ClassIMRun`, `try_step_eq_classIM` to
`lift_eq_sail_from_image_classIM`). Those theorems are proved once for any steps with `StepSound`
(each step retires, has its execute lemma and an even `nextPC`, and leaves HTIF alone); ClassI and
ClassI with M are its instances.

Since M4's device accesses the same route covers the loads and stores that succeed on the CLINT or
HTIF (`DevOK`: LW, SW at a device register): the simulation with a wider memory predicate (`accOK`,
`MemOK` or `DevOK`; its memory fields proved on the device paths from `Rel`, `sailSimAcc`) and the
per-kind theorem for the loads and stores at a device, made by the same bridge tactic with the device
lemmas (`sail_semOf_sound_dev`, `Sail_Bridge/ISemSailDev.lean`). The run theorems are proved once for steps
that may write HTIF (`StepRun`: HTIF still running after each step; `StepSound`'s forms are its
instances), and once more for the last step, which sets HTIF's `done`: from a program image, `lift_run`
and Sail's own `loop` end together with the same exit code (`Sail_Bridge/ClassIMD.lean`,
`lift_eq_sail_to_end_from_image_classIMD`).

Since M4's traps the route covers the loads and stores that trap too: misaligned (`MisOK`; the terms
test the alignment and trap before the access, so the simulation needs nothing for them) and faulting
(`FaultOK`; the simulation's memory predicate `accOKT` adds them, both interfaces giving the same
fault), with the per-kind theorems made by the same bridge tactic (`sail_semOf_sound_mis`,
`sail_semOf_sound_fault`, `Sail_Bridge/ISemSailTrap.lean`). Sail's trap entry is proved equal to `RV32_Arch_Model`'s
once (`Rel.handle_exception`, `Sail_Bridge/Trap.lean`), and the run theorems are proved once for any steps
`RV32_Arch_Model` and Sail agree on, retiring or trapping (`StepAgree`, `StepRunAny`; the `StepRun` forms are its
instances): runs whose steps may trap go from a program image to the program's end with Sail
(`Sail_Bridge/ClassIMT.lean`, `lift_eq_sail_to_end_from_image_classIMT`).

Since M4's CSR and system instructions the table's 16 new kinds are in the step and run theorems too:
G1 gives each kind's result as its term's outcome (`exec_result_isem`: retire, illegal, a trap with or
without a value, wait), and each result is a step `RV32_Arch_Model` and Sail take alike (`StepAgree`): the new ones
are an illegal instruction (`StepIllegal`), ECALL's `Trap` (`StepCtl`) and WFI's wait (`StepWait`), with
no change to the run. Runs of ClassS steps go from a program image to the program's end with Sail
(`Sail_Bridge/ClassS.lean`, `lift_eq_sail_to_end_from_image_classS`).

### What is left

- The ROM: `Rel` relates RAM bytes only, and Sail's memory has no ROM byte at the oracle's start
  (route README).
- Since M4's C slice the compressed instructions are in the step and run theorems too (`ClassSIC`), each
  through its base instruction's row (no new row). Since M4's interrupts and fetch faults a pending interrupt is a step of
  its own (`handle_interrupt`, not an instruction's `execute`) that enters the run theorems through
  `StepAgree`, with no change to the run, and so is a fetch that fails (route README;
  `Sail_Bridge/ClassSI.lean`).

## G3 (done): the verified compiler `ISem` → fast code, and the engine `generated`

Today `Fast_Engine`'s fast path is written by hand and proved per instruction class (M2.3:
`Fast_Arch_Proof/{Rtype,Itype,Branch,Load,Store,MulDiv}.lean`). With `ISem`:

- **The compiler** maps each node to machine-word code: a 32-bit `add` to `UInt32` addition, `slt`
  to an `Int32` compare, `mulhss` to an `Int64` product shifted, `udiv` to `UInt32` division,
  `urem x 4` (the alignment test) to `x &&& 3`. Registers are `Fast_Engine`'s `Regs` (a `Vector UInt32 33`,
  at a register number masked to 5 bits), memory its pages. Widths other than 1, 8, 16, 32, 64 fall back
  to `BitVec`.
- **Its theorem, once:** for every term `t`, fields `env` and fast state `s`,
  `view (compileRun t env s) = Stmt.run archIface t env (view s)`. The proof is an induction on
  `Expr` and `Stmt` from two lemma sets: one lemma per operator and width (`UInt32` add is `BitVec`
  add, ...; LiveHD's `Translation/OpSpec` and `FastBV` are of this kind, ISA-independent), and one
  lemma per interface operation on `Fast_Engine`'s state (`rget` is `rX_bits` of the view, a page read is
  `mem_read` of the view under `PagesOK`, ...), per ISA.
- **Speed.** Interpreting a term at run time is slow. As LiveHD's TV route does with
  `reify_design`, a metaprogram specializes the compiler on each closed term and emits a plain Lean
  function per instruction kind (straight-line `UInt32` code), with the proof that it equals
  `compileRun sem_<NAME>` by unfolding. `Fast_Engine`'s step is then the decoder followed by those
  functions, and `Fast = Arch` follows from the compiler theorem and `semOf.sound`: M2.3's
  per-instruction modules are not needed for a new ISA.
- **Done so far** (`../Shared/LIFT/ISemCompile.lean`): values in machine kinds (`WK.of w`: `UInt32` up
  to width 32, `UInt64` up to 64, `BitVec` above; a word stands for its low `w` bits, so a field arrives
  as the decoder's `UInt32`); one function and one lemma per operator (the machine operation at the
  kind's full width, the exact-on-low-bits ones at every width, sign extension by two shifts, zero
  extension by a mask, extraction by a shift, concatenation, a bit test, a 5-bit shift amount; the
  `BitVec` operation otherwise); the target interface `FIface` and its lemmas `FIface.Sound`; the
  compiler `compileE`/`compileS`/`compileRun`, `none` for a constructor it does not compile (CSR reads
  and writes at a computed number, the trap return, the privilege, the CSR access check); and the
  theorem, once for every term (`compileRun_sound`): when the code returns an outcome and a state, the
  term run on the view gives the same. The shape is the code's: a load or store the target declines
  makes the code return `none`, and the caller runs the step another way. RISC-V's target on `Fast_Engine`'s
  state, proved against `RV32_Arch_Model`: `../RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Generated_Engine/IfaceSound.lean`
  (`fastIface_sound`, `compileRun_arch`).
- **The specializer** (`../Shared/LIFT/ISemGen.lean`): `isem_gen F forms P unfolding <helpers> for
  <terms>` partially evaluates `compileRunK F ρ fm sem_NAME (REnv.cons f0 …) c s k kf` (`fm`: the
  engine's promise `P` about each field's word, by its sort; RISC-V's `rvForm`: the decoder's I, S, B, J
  immediates are sign-extended, its U immediate is in place; the compiler's code in
  continuation style, `compileK`: each branch ends in `k o s'` or `kf ()`; `compileRunK_eq`: it is the
  direct code with its continuations) at elaboration time, unfolding only
  the compiler's functions, `F` and the named helpers, deciding the width tests (literals in a closed
  term) and the target's dispatch on the access size, and folding closed `UInt32` values. It emits
  `gen_NAME`, `@[inline]`, straight-line code, and `gen_NAME.eq`, proved by `rfl` in the kernel, so
  the specializer is not trusted. It refuses a term that does not compile and a result that still
  calls the compiler. RISC-V: the 46 RV32I and M kinds, about 1 s for all
  (`../RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Generated_Engine/Funs.lean`); `gen_ADDI` is
  `k .retire { npc := s.npc, x := s.regs, pages := s.pages, w := true, rd := regIdx f2, v := rget s.regs (regIdx f1) + f0 }`
  (since fix 4 the register write is handed over as the state's pending write, below).
  The functions are irreducible to the elaborator (proofs use `gen_NAME.eq`).
- **The engine `generated`** (`../RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Generated_Engine/{Step,Sound}.lean`,
  `Engine.lean`, `EngineSound.lean`): `Fast_Engine`'s guards, fetch and decoder, then the generated function of
  the decoded kind on the decoder's fields; on `retire`, `Fast_Engine`'s end of step; on anything else (a trap,
  a load or store that is not a plain RAM access) and on every word `Fast_Engine`'s decoder does not take,
  `Fast_Engine`'s slow path. Each arm passes the generated function its continuations (`retK done doneR slow`:
  the end of a retired step at the function's next pc, registers and pages, through `doneR` when a
  register write is pending, else `done`; else the slow path), so a branch ends in the end of a step
  with the next pc, as `fast`'s does, and no state record is built.
  `generatedEngine_sound`: it has the engine contract, with every arm proved by one lemma (`genK_spec`, from
  `genFin_spec`: the compiler's theorem, `semOf.sound` and M2.3's `fast_retire`) and the decoder's
  facts; no instruction is proved by hand. It is in `engines` beside `fast` and `arch`; the default
  stays `fast`. The plan's `Fast = Arch from the compiler theorem` is this engine's contract: M2.3's
  per-instruction modules are not used for its instruction semantics (only its decoder facts, the slow
  path and the end of step).
- **Speed fixes.** A per-kind benchmark (10 copies of one instruction in a loop, both engines in one
  binary, ABBA order, medians of 10, pinned to one CPU; a development machine under load from other
  builds, so indicative only) put `generated` at 0.45 of `fast` on a branch not taken, 0.63 taken, 0.75 to
  0.88 on the rest. The generated C showed why: every branch arm built the state record before its
  compare (the direct code returns `some (outcome, state)` from both sides of a `Stmt.ite`, and the
  record is built where they join). Fix 1, continuation style (`compileK`, `compileRunK_eq`, the arms'
  `retK`): no state record in `genStepF` (two allocations per step, the step's result, as in `fast`);
  measured `generated`/`fast`: branch not taken 1.05, taken 0.97, jal 0.95, add 0.96, addi 1.04, lui 0.90,
  auipc 0.92, loads and stores 0.98 to 1.04, mul 0.93; divu fell from 0.85 to 0.78 (the C of its arm
  has the same shape as before; not explained). Fix 3, the decoder's immediates (the fields' forms,
  `rvForm`: `sext` for the I, S, B, J immediates, `shl 12` for LUI's and AUIPC's): the inlined loop's
  machine code loses its 36 sign-extension shifts (`shl`/`sar` by 20, 19, 11: the decoder's
  `immI`/`immB`/`immJ` re-extended); measured against fix 1 in the same session (interleaved): jal 0.95
  -> 1.05 (its target, pc plus the immediate, is on the next fetch's path), auipc 0.91 -> 0.94, add and
  sltu 0.96 -> 0.98, lbu 0.98 -> 1.01, sb 1.03 -> 1.06; lui unchanged at 0.91: its immediate's machine
  code was already `fast`'s (`(w >>> 12) <<< 12` folded by clang to the same `and $0xfffff000`), so
  its remaining gap is elsewhere. Fix 4, the register write in one place: every arm wrote its register
  itself (each arm inlined `rset`, so `generated`'s loop had 43 calls of `lean_array_uset`, which clang left
  out of line as cold, cost 105 against the cold-call-site threshold 45; `fast`'s has 11, none on an
  ALU arm, since its arms share one join point `r` that does the write). The compiler's target state
  now holds one pending register write (`CS.regs`: the registers with it), the target's `wrReg`
  records the write instead of doing it, and the step's end does it: the arms hand the register and
  the value to one join point shared by them (`doneR`, as `fast`'s `r`), the arms that write no
  register end in `done`. The compiler, the specializer and their theorems are unchanged; the target's
  lemmas (`fastIface_sound`, `compileRun_arch`) and the arm lemma (`genK_spec`) read the registers
  with the pending write; `generatedEngine_sound`'s statement is unchanged. No build flag: `generated`'s loop has 9
  out-of-line calls of `lean_array_uset` (the stores' page writes, as in `fast`), and clang inlines
  `doneR`'s one write. Measured against master in the same session (per kind, the base and the new
  binary in turn, on one pinned CPU): `generated`/`fast` lui 0.95 -> 0.99, divu 0.78 -> 0.99, mul 0.94 ->
  1.01, auipc 0.92 -> 0.97, add 0.97 -> 1.03, addi 1.04 -> 1.13, lw 1.03 -> 1.12, the branches and
  stores unchanged within noise; M0's workloads, `generated`/`fast` count 1.05 -> 1.10, memcpy 1.02 -> 1.08,
  crc 1.04 -> 1.11, sort 1.00 -> 1.05, `fast` unchanged (its C is byte for byte master's). The
  server's timing decides.
- **What G1 taught for G3:**
  - expressions read the state before the instruction, and RISC-V writes one register at the end,
    so compiled code can read registers into locals first;
  - constants arrive as closed terms (`4294967294#32` for JALR's mask) and can be folded;
  - DIV and DIVU are an `ite` on a zero test around `sdiv`/`udiv`, M2.2's `div32` shape;
  - jumps read `misa.C` through `csr 0x301`: a profile with C fixed folds it away (G4).

## G4 (the knob engine done; more passes open): proved passes as knobs, every combination by instantiation

The plan's G4 is "proved optimization passes on ISem and on blocks"; with M5 it became one engine
composed of knobs (`RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Engine_Knobs.lean`, `pass/ISA/formats/isa_engine.md`
§2), each knob a pass proved once:

- **The instruction code** (`fast`: `Fast_Engine`'s hand-written arms; `generated`: G3's functions from the
  `ISem` terms). What a dispatch needs from a code is one contract (`Instruction_Code/Contract.lean`): the
  code's arms in continuation style are their direct form's `elim` (so every dispatch's arms run the same
  instruction), `miss` only at the unknown instruction, a store changes only its own word, and the code's
  step is `RV32_Arch_Model`'s driver step on the view. The generated arms meet it through G3's theorems alone
  (their step is `genStepF`, arm by arm, `stepOf_generated`); `isem_gen`'s output is unchanged.
- **The dispatch** (`step`; `cache`, M5b's decode cache; `block`, M5c's basic blocks), each proved once over
  any code with the contract (`Step_Dispatch/`, `Cache_Dispatch/`, `Block_Dispatch/`).
- **Every combination** has the engine contract by instantiation (`knobEngine_sound`), so every theorem
  about the selected engine (Sail, end to end, the RTL link) covers `generated+cache` and `generated+block`
  with no proof about them.
- **The code is specialized at compile time**: the code is a knob value, not a type class, and the
  dispatches' loops are `@[specialize code]`; through a class this toolchain's code generator turns the
  continuations into closures allocated at every step (`Instruction_Code/Code_Knob.lean`).

**The speed passes (2026-12-12).** M5a's ranked items 4 to 7, each measured against the binary before it
(the server, an idle core pair, 7 interleaved rounds on M0's workloads):
- landed, each a `@[csimp]` theorem, so the compiled code uses it and no statement changes: reads with one
  bound check and the page borrowed (`rd16F`, `rd32F`: the refcount-free fetch), writes with one bound check
  (`wr16F`, `wr32F`: check hoisting), the cache entry read in place (`stepCF`), and per-block fuel
  (`execBlockF`: the budget taken once per straight-line part of a run of blocks);
- the measurements: reads alone 1.12 times the binary before (`fast` 1.28, `generated` 1.19, `fast+cache` 1.06, `generated+cache` 0.97, `fast+block` 1.20, `generated+block` 1.04); writes alone 1.05 times the binary before (`fast` 1.00, `generated` 1.00, `fast+cache` 1.12, `generated+cache` 1.01, `fast+block` 0.94, `generated+block` 1.26); the cache entry alone 1.04 times the binary before (`fast` 0.99, `generated` 1.01, `fast+cache` 1.30, `generated+cache` 0.96, `fast+block` 0.82, `generated+block` 1.25); per-block fuel alone 0.99 times the binary before (`fast` 1.00, `generated` 1.00, `fast+cache` 1.02, `generated+cache` 0.98, `fast+block` 0.98, `generated+block` 0.95); the four together 1.16;
- not done: register promotion (in an interpreter registers are data). Its nearest steps were done on 2026-12-12
  (2026-12-13), each proved: the register file's size in its type (1.14 times the binary before it) and the
  engines folded to the profile's `misa` (1.01 times; the route README has the numbers per engine). On
  2026-12-14 the folding was kept for the engines over the hand-written arms only, and per-block fuel became a
  target slot (a run of blocks carries 9 values, as before per-block fuel).
- The block loops are large (6,000 to 13,000 lines of C), and an unrelated change moves their speed by up to
  20% either way (register allocation): each pass alone moved some engine down; the four together had the
  highest mean of the combinations measured, with no engine more than 1% below the binary before them
  (per-block fuel alone measured 0.99, but on top of the other three it measured 1.01 and took `fast+block`
  from 0.82 to 1.06 times the binary before them).

## G5a (done): `RV32_Arch_Model`'s instruction bodies read off Sail's own `execute`

G1 read `RV32_Arch_Model`'s hand-written instruction bodies into `ISem`, and G2 proved Sail's `execute` equal to those
terms. G5a reads Sail's own `execute_*` into `ISem` instead, so that the terms come from the reference model, and
`RV32_Arch_Model.execute` runs them. This is the "shorter path" of the next section: no `RV32_Arch_Model` source is
generated; the terms are.

- **The reading** (`../Shared/LIFT/ISemRead.lean`, ISA-independent): G1's symbolic execution on a second,
  monadic model, under hypotheses (a relation to the reference state and a side condition), with what such a
  model needs (`ReadConfig`, extending G2's `BridgeConfig`):
  - the hypotheses are simplified into the reading's normal form, and the configuration's lemmas applied to
    them step through the monad (each primitive action's value and state under the relation);
  - the expressions read the reference state; the effects are writes through the second model's own interface;
    a leaf is the monad's success, its result recognized through `Config.toResult`;
  - the model's actions on its state that the reading covers: a CSR read (`rdcsr`), a CSR write, the trap return
    (`xret`), and actions that do nothing on the states covered (Sail's CSR callbacks);
  - a `match` on a function of the privilege (Sail's `privToSail a.priv`) is split per privilege;
  - `decide`'s instances are re-synthesized after `simp` rewrote their condition (`normDecide`), so the lemmas
    about `decide` apply (Sail's `zopz0zI_s x y` on an immediate typed `xlenbits`);
  - a branch whose sides read to the same statement is that statement (Sail's FENCE: every case of its fence
    set retires).
  The reading is not trusted. Its output is a term, written to a generated module as Lean source (`termSrc`),
  checked against that module in the bridge's build, and proved equal to the second model's step by G2's bridge
  proof (`isem_bridge`, kernel-checked).
- **RISC-V's configuration** (`../RISCV/Sail_Refined_Simulator/LIFTRV32Sail/Sail_Bridge/ISemSailReadCfg.lean`,
  `sailRead`): G2's system configuration with the reading's side condition `ReadSide` (an even jump target; a
  load or store in RAM, at a device register, misaligned or faulting; a compressed instruction's is its base
  instruction's), the equations of Sail's data load and store on those accesses (`Rel.vmem_read_acc`,
  `Rel.vmem_write_acc`: the alignment check, then one access through `sailIface`), Sail's compressed instructions
  and register helpers, and four spelling lemmas (WFI's `mstatus.TW` in Sail's spelling, `writeReg` on a state,
  Sail's privilege compared with Machine, two register indices compared).
- **The tables** (`Sail_Bridge/ISemSailRead.lean`, `isem_read_table`): the 62 kinds of G1's table and the 28
  compressed kinds (C.ILLEGAL and the 27 of M4's C slice). For each, the build checks that the generated module's
  term is the reading, and, but for MRET and the six CSR kinds, proves Sail's `execute` equal to the term run on
  Sail's state under `Rel` and `ReadSide` (`sail_read.<NAME>`, 83 kinds, by the bridge's proof with a read
  configuration, `isem_read_bridge sailReadProof`: G2's `bridgeLoop`, and a write's `Option` fault split too).
  MRET and the six CSR kinds are proved by `ISemSailSys.lean`'s theorems, as G2's did: MRET's is given Sail's
  trap return under `Rel` (an existential the generic proof does not open), the CSR ones case on the access check
  and the source register by hand. By the dispatches: `sail_semOf_read` and `sail_semOfC_read`.
- **The generated module** (`../RISCV/Sail_Refined_Simulator/LIFTRV32Sail/ISemTerms.lean`): written by
  `gen_isem_terms.py` (this folder) from the same tables (`lake env lean` on a driver with `isem.read.emit`):
  `sem_<NAME>` (62), `sem_C_<NAME>` (28), the dispatches `semOf` and `semOfC` (`isem_dispatch`) with their rows
  and per-row `disp` theorems. It imports no Sail: route 1's simulators build without the Sail model.
  `tests/bridge_test.sh` checks it is what the script writes.
- **`RV32_Arch_Model.execute`** (`RV32_Arch_Model/Exec.lean`) is the term of `semOf i` (or `semOfC i`) run by `archRun`. On
  the instructions no decoder makes and no term covers (a load or store of a width other than 1, 2 or 4 bytes,
  LWU, the four `mul_op` forms the decoder never gives, `C_UNSUPPORTED`) it is M2.1's hand-written body, so that the
  statements made over every instruction (`execute_LOAD_eq` for every width, `execute_MUL_eq` for every `mul_op`)
  keep their meaning. G1's theorems keep their statements: `semOf.sound` and `execute_eq_isem` hold by definition,
  `sem_<NAME>.eq` per row (`isem_row_eqs`), `archTable`, `execute_expandC`.
- **The cross-check:** M2.1's bodies stay, renamed (`RV32_Arch_Model/Exec_Hand.lean`, `execute_hand`). G1's proof
  procedure shows each equal to the generated term (`execute_hand_eq_isem`, `execute_hand_eq_isemC`, by
  `isem_prove_terms`), so `execute = execute_hand` on every instruction (`execute_eq_hand`). The proofs written
  against the hand-written bodies before G5a (M2.3's fast path, M2.4's per-family lemmas, a core profile's proof against `RV32_Arch_Model`) use
  them through this equation (`execRel_hand` for M2.4's `ExecRel`); no statement changed.
- **The terms read.** Of the 62, 56 are G1's terms node for node: RV32I, M and the system instructions. So the
  46 kinds `generated` compiles are unchanged, and so are its functions and its code. The six CSR terms read the CSR
  where Sail does (only when the instruction reads it: `if is_CSR_Read then read_CSR csr else 0` is a branch of
  Sail's monad), where G1's read it always and selected the value; the two are equal (the cross-check proves it).
  The 28 compressed terms are new: each is its base instruction's term on Sail's transformed fields (C.JR adds 0
  to the register, as Sail's `sign_extend 0x000` does).

| piece | hand-written | generated / read from Sail |
|---|---|---|
| instruction bodies (90 kinds) | — (M2.1's stay only as the cross-check, and on the shapes no decoder makes) | the `ISem` terms, `ISemTerms.lean` |
| per-instruction equation, `RV32_Arch_Model` side | — | by definition (`semOf.sound`, `sem_<NAME>.eq`) |
| per-instruction equation, Sail side | MRET's trap return and the case splits of the six CSR kinds (`ISemSailSys.lean`) | `sail_read.<NAME>` (83 kinds), by the bridge proof |
| per-instruction `ExecRel` | — | `exec_isem` (G2's composition, unchanged) |
| the reading | — | `ISemRead.lean` (ISA-independent, not trusted) |
| configuration | `sailRead`, `ReadSide`, `vreadS`/`vwriteS` with their equations under `Rel`, 4 spelling lemmas | — |
| control layer | fetch, decode, traps, interrupts, the CSR file, MRET's handler, the memory map (`RV32_Arch_Model`'s other modules) | — |
| rows | the table of 90 kinds (names, fields, instruction) | — |

- **What blocks a construct, and what was done instead.** No kind is blocked. Two constructs of Sail's code are
  not read, and are stepped through by an equation proved once under `Rel` instead (the control layer): Sail's
  `vmem_read` and `vmem_write` (`VmemUtils.lean`: a `SailME.run` block with `SailME.throw` early exits around an
  `untilFuelM (fuel := n)` loop over the parts of a misaligned access), and Sail's CSR file (`read_CSR`,
  `write_CSR`: one `match` over every CSR number, on a number that is a field), read as `ISem`'s CSR read and
  write.
- **Cost** (lake, on the development machine under load): see the route README's G5a section.
- **Not done:** the control layer is still written by hand (the plan keeps it so); MRET's and the six CSR kinds' Sail
  equations need their case splits by hand; G5b and G5c.

## G5c stage 1 (done): RV64IMAC in Machine mode, mostly generation

G5c gives LIFT Sail's RV64 model (`../RISCV/Sail_Refined_Simulator/README_RV64.md`, prefix `LIFTRV64Sail`). Stage 1,
RV64IMAC with Zicsr, Zicntr and Zifencei in Machine mode, reuses G5a's reading unchanged: the intake makes the RV64
model with a profile (`Sail/intake/generate.sh --profile rv64imac`), the reading reads its `execute_*`, this folder's
`gen_isem_terms.py --profile rv64imac` writes the terms, and the RV64 `RV64_Arch_Model.execute` runs them.

- **The reading with Sail as its own reference.** RV32's reading (G5a) reads under `Rel`, its expressions on
  `RV32_Arch_Model`'s machine. The RV64 configuration (`LIFTRV64Sail/Sail_Bridge/ReadCfg.lean`, `sailRead64`) reads with
  Sail's state as the reference and the effects: `sailIface64` for both. The terms are syntax, so `RV64_Arch_Model` runs
  the same terms on its own machine. Sail's primitive actions are stepped through by the equations of `SailPrim s`
  (assumed in stage 1, about Sail alone; proved from the relation `Rel` in stage 2, `SailPrim.of_rel`) and equations
  proved for every state; the side condition `ReadSide` is RV32's kind.
- **No shared change.** `ISem`, `ISemRead`, `ISemTable` and `ISemBridge` are unchanged. The script gained a profile;
  its rv32imc output is the same. For RV64 it writes one dispatch per table (`semOf0` … `semOf10`, then `semOf`, the
  first that takes the instruction): Lean's `match` on one long table of rows grows faster than linearly (a 69-row
  RV64 dispatch took more than 6 GB and was stopped; tables of up to 34 rows build in seconds).
- **The reservation of LR/SC**, the one piece of RV64IMAC's state outside the pc, registers, memory and CSRs, is read
  and written at two CSR numbers no instruction reaches (0x8C0, 0x8C1; `check_CSR` refuses them). The intake's RV64
  patch makes it Sail model state (two registers), so the reading sees writes to it.
- **No kind is blocked.** 135 kinds are read (101 base, 34 compressed). All are proved by the bridge's proof
  (`sail_read64.<NAME>`; SC.W and SC.D after a case on the reservation, since the proof loop does not split an `if` in
  a `match` discriminant; the six CSR kinds and MRET after a case on the privilege and the access check, given Sail's
  CSR read, legalized write and MRET handler as equations through `sailIface64`, `Sys.lean`).

| piece | hand-written | generated / read from Sail |
|---|---|---|
| Sail's RV64 model | `configs/rv64imac_lift.json`, `patches/sail-riscv-rv64imac/` (A's clauses, the reservation as state), `RiscvExtrasLIFT64.lean` | `Sail/model/LeanRV64IMAC` |
| instruction bodies (135 kinds) | — | `LIFTRV64Sail/ISemTerms.lean` |
| per-kind equation, `RV64_Arch_Model` side | — | by definition (`semOf.sound`, `sem_<NAME>.disp`) |
| per-kind equation, Sail side | the cases before SC's, the CSR kinds' and MRET's proofs | `sail_read64.<NAME>` (135 kinds), the bridge's proof |
| configuration | `sailRead64`, `sailIface64`, `SailPrim`, `ReadSide`, the spelling lemmas (RV64's divisions, word shifts, `is_aligned_vaddr`, the AMO compares) | — |
| rows | the tables of 135 kinds | the dispatches |
| control layer | `LIFTRV64Sail/RV64_Arch_Model/` (fetch, decoder, traps, interrupts, CSR file, memory map, reset), the AMO fault fix-up | — |

## G5c stage 2 (done): S and U modes, Sv39 and Sail's TLB, still read off Sail

Stage 2 turns on S, U, Svbare and Sv39 in the RV64 profile (`configs/rv64imac_lift.json`; no Sail module changes)
and adds the control layer for them by hand (delegation, SRET's handler, the S-mode CSRs, Sv39 translation, the
page walk and Sail's 64-entry TLB, `LIFTRV64Sail/RV64_Arch_Model/Vmem.lean`). The instruction bodies stay read off Sail.

- **Effects `ISem` has no statement for**: a translation's TLB fill before a read (`ISem`'s read does not change the
  state), SC's check of the reservation against a translated address (an expression cannot translate), SRET's trap
  return (`ISem`'s one `xret` is MRET's) and SFENCE.VMA's flush. Each is a write to a CSR number no instruction
  reaches (0x8C2-0x8C6, after stage 1's reservation at 0x8C0, 0x8C1), with the same meaning in `RV64_Arch_Model`'s and
  Sail's interface. The memory accesses of both interfaces translate (a write keeps its TLB fill; a write of 0 bytes
  only translates: SC's fault check). `ISem` is unchanged.
- **One shared change, a generalization of the reading** (`LIFT/ISemRead.lean`): a memory access of a state that is a
  chain of writes on the current state is read as those writes, then the access on that state (the TLB fill before
  a load or an AMO's read); a CSR read through the second interface of a state the expressions do not read, in a
  branch condition or at a leaf, is read as those writes, then `rdcsr` (SC reads back its reservation check).
  Inputs the reading accepted before read as before: RV32's terms and stage 1's other terms are unchanged.
- **`SailPrim`'s fields** become translation-aware: each load and store as Sail's translation and access through
  `sailIface64` (`vread`, `vwrite`, `vreadRes`, `vwriteRes`, under `XlatNT` and `XlatWNT`: the translation is
  `XlatOK`, the physical read is `MemNT` and the physical write `WrNT`, with the access width first), the AMO's
  translation and accesses (`amoTrans`, `rXrw`, `amoEa`, `amoRead`, `amoWrite`, under `AmoOK`: `AmoXlat`, then `RamOK`
  on the fill), S and U enabled as misa's bits (`cES`, `cEU`), FIOM as the privilege and the envcfg CSRs (`fiom`),
  SRET's handler (`sret`, for any privilege argument: the handler reads neither it nor its pc) and SFENCE.VMA's flush
  (`flush`). 27 fields. `XlatOK` states what a term's several translations need of Sail's one: no failure in Sail's
  monad, a fill that writes only Sail's TLB register, a second translation on the fill with the same result and
  state, a fault `RV64_Arch_Model` names, and a physical address with the virtual one's page offset. `SailPrim` is proved
  from the relation between `RV64_Arch_Model`'s machine and Sail's state (`SailPrim.of_rel`, `Sail_Bridge/PrimRel.lean`).
- **136 kinds, all proved** by the bridge's proof: the new SFENCE.VMA and SRET in the tables, FENCE after a case on
  FIOM (its FIOM-on case collapses by `simp`: every fence set is a barrier), SC after cases on its translation and its
  reservation check.
- **Beyond the reading, by hand under `Rel`**: the per-instruction theorem for all 136 kinds (`exec_isem64`), the
  step, Sv39 translation, the run over the runner's own loop with its page-table fold, and the start, so that from a
  program image Sail's own start sequence and loop end as `RV64_Arch_Model`'s run does
  (`lift_eq_sail_to_end_from_image64_run`), for runs whose every step is in the class `StepOK64`.
  `../RISCV/Sail_Refined_Simulator/README_RV64.md` ("What is proved, and what is not") lists what the class leaves
  out.

| piece | hand-written | generated / read from Sail |
|---|---|---|
| Sail's RV64 model | `configs/rv64imac_lift.json` (S, U, Svbare, Sv39 on) | `Sail/model/LeanRV64IMAC` |
| instruction bodies (136 kinds) | — | `LIFTRV64Sail/ISemTerms.lean` |
| per-kind equation, Sail side | the cases before FENCE's, SC's, the CSR kinds' and MRET's proofs; FENCE's FIOM-on case | `sail_read64.<NAME>` (136 kinds), the bridge's proof |
| configuration | the effect numbers (`ISemIface.lean`, `Sail_Bridge/Iface.lean`), the translation-aware `SailPrim`, `XlatOK`, `XlatNT`, `XlatWNT`, `AmoXlat`, `AmoOK`, SFENCE.VMA's `match` as an `if` | — |
| control layer | S/U, delegation, SRET, the S-mode CSRs, Sv39 translation, the page walk and the TLB, fetch with translation, the AMO fix-ups | — |
| the bridge beyond the reading | `Rel`, `SailPrim.of_rel`, the simulation, `exec_isem64`, the step, Sv39 translation, the run with the page-table fold, the start (`LIFTRV64Sail/Sail_Bridge/`) | the integer registers' lemmas (`Sail_Bridge/Gen/Xregs.lean`, `gen_xregs64.py`) |

## Can `RV32_Arch_Model` itself be generated from Sail's Lean output?

G1 shows that `RV32_Arch_Model`'s instructions follow a small set of shapes (state passing, result pairs,
matches on `Result`) that an 18-field configuration describes. A generator that emits code in those
shapes is plausible. Item by item:

| step | mechanical? | what is hard |
|---|---|---|
| monad → state passing | yes for the instruction bodies: each `readReg r` becomes a field read, each `writeReg r v` a record update, each `throw` a `Result` value | early exits through exceptions inside loops; Sail's `assert` and internal errors, where `RV32_Arch_Model` must pick a value and say so (`tvec_addr` of a reserved mode, `privLevel_of_bits 0b10`) |
| register map → fields | yes: the register list comes from Sail's `Register` type (`gen_regs.py` already reads it) | which registers become state and which constants is a property of the configuration, to be proved or checked (M2.4's `Rel` holds the constants) |
| config reads → constants | yes, from the configuration file | the same: a register set once by `sail_model_init` must be shown never written again (no instruction reaches a write: an accessibility argument per CSR) |
| decode chain → one match | the match is mechanical (split on the opcode, then on the fields each pattern compares) | its proof: M2.4's decoder lemma covers 2^30 words by evaluation per opcode, about 500 lines; a generator would emit that proof too |
| integer arithmetic | Sail computes on `Int` (multiply, divide, compare) | each spelling needs a lemma that lowers it to a bit-vector operator; G1 needed 8 such lemmas for M |
| loops | Sail's `while` is now a total loop with fuel (patch 0002); `foreach` is bounded | `ISem` has no loops yet (G6 adds bounded ones) |
| recursion | Sail's `currentlyEnabled` calls itself with a termination measure | `RV32_Arch_Model` writes each call out; a generator must unfold it |
| size | — | the full model has 342 instruction constructors, above Lean's runtime limit of 243: route 1 uses a module subset |

A shorter path for the instruction bodies: skip generating `RV32_Arch_Model`'s `execute_*` source, and reify
Sail's own `execute_*` into `ISem` (a reading with G2's second configuration; G2 itself only proves
Sail's `execute` equal to `RV32_Arch_Model`'s terms). `RV32_Arch_Model.execute` would then be
`exec archIface (semOf i)` by definition, as the plan's G1 line says, and the bridge lemma per
instruction would be the reifier's proof. The control layer (`try_step`, traps, interrupts, fetch,
the decoder) is small and stays written by hand, mirroring Sail by name as now. **Done in G5a** (above).

## When

- G2 is done (above). G5a is done (above); G5c stages 1 (RV64IMAC, Machine mode) and 2 (S, U, Sv39) are done
  (above); G5b (RV32 for SoomRV) and G5c's later stages (F and D, then B, Zcb and
  Zicond) are next.
- G3 starts with or right after M4 (`Fast_Engine` covers what `RV32_Arch_Model` covers).
- An ISA without a formal spec cannot use the generator. It gets a hand-written `Arch_Model` (a model like RISC-V's `RV32_Arch_Model` and `RV64_Arch_Model`) as its spec,
  or route 2, which derives the model from the RTL and needs no ISA spec.
