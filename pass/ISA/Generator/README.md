# Generating ISA simulators, for any ISA

This folder is for building a proved ISA simulator from a formal ISA spec, for any ISA. Its first
piece exists (milestone G1): `ISem`, an IR for what one instruction does, and a program that reads
a reference model's instructions into it, with proofs. The code is ISA-independent and lives in
`../Shared/LIFT` (prefix `LIFT`); RISC-V's use of it is in `../RISCV/Sail_Refined_Simulator`.
This folder holds the design and, later, the generator's scripts.

## Why a generator

Route 1 for RISC-V has three layers (`../RISCV/Sail_Refined_Simulator/README.md`):
1. Sail's model, the reference;
2. `Arch`, a plain model over `BitVec`, proved equal to Sail per instruction (M2.4);
3. `Fast`, the simulator over machine words, proved equal to `Arch` (M2.3).

Each layer was written by hand, and each proof was written instruction by instruction. The plan
(milestones G1 to G5) makes the flow a compiler, as LiveHD does for RTL: an IR, its meaning, and
passes proved once for all terms. Sail models exist for RISC-V, Arm (from Arm's ASL), CHERI, MIPS
and others, so a generator would give each of them a proved simulator.

## G1 (done): `ISem`, and `Arch`'s instructions read into it

### The IR (`../Shared/LIFT/ISem.lean`)

- **Expressions** `Expr S Γ t`: a bit vector of any width, or a Boolean. They read the state before
  the instruction (`pc`, the fall-through pc `npc`, `reg r`, `csr c`), the instruction's fields and
  the values of earlier loads (typed variables of the context `Γ`), and constants. Operators: add,
  sub, mul, and, or, xor, not, udiv, urem, sdiv, srem, the three high products, the three shifts,
  zero and sign extension, extract, concatenation, `ofBool`, `ite`, and on Booleans `eq`, `ult`,
  `slt`, `bit`, and, or, not.
- **Statements** `Stmt S C Γ`: register write, next-pc write, CSR write (an extension point, unused
  by RV32I and M), a branch, a load of `n` bytes (binds its value), a store of `n` bytes, retire,
  trap with a cause and a value. Each effect names the rest of the instruction.
- **Meaning:** `Expr.eval` and `Stmt.exec`, on any state `σ` with an interface `Iface S C σ`: pc,
  fall-through pc and its update, register read and write, memory read and write (each may fault),
  CSR read and write. Expressions read the state before the instruction; effects change the
  current state.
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

- 46 terms: RV32I's base integer instructions (ClassI of the Sail proofs) and M. They build, with
  their 46 proofs, the table, `semOf` and its proof, in about 19 s.
- Each theorem holds for every machine and every field value, with no assumption. The terms keep
  every case `Arch` has: a jump to a target with bit 1 set while `misa.C` is off traps; loads and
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
  - about `Arch`'s helpers (`LIFTRVSail/ISemIface.lean`, 8 lemmas): Bare translation, `access`,
    `bool_to_bits`, `shift_right_arith`, and the four quotient and remainder formulas of Sail
    RISC-V's DIV, DIVU, REM, REMU (on `Int`, with Sail's division by zero and its clamp).
- Not covered (`semOf` gives `none`): CSR instructions, ECALL, EBREAK, MRET, SRET, WFI, FENCE.I,
  FENCE.TSO, the reserved fences, illegal and compressed instructions. They need what `ISem` does
  not have yet: a statement that reads the current state (a CSR write returns the legalized value,
  read back), and outcomes other than a trap with a value (`MRET`'s return, ECALL's trap without a
  value, WFI's wait).

## G2: generate the bridge to Sail

M2.4 proved `Arch` equal to Sail's model with one lemma per instruction family (`Bridge/Exec*.lean`,
about 290 lines, plus the shared `Rel` and memory lemmas). With `ISem`, the bridge splits in two.

- **Once, for every term:** an `ISem` interface on Sail's state (`readReg`/`writeReg` on its register
  map, `mem_read`/`mem_write_value` through lean-sail) and a simulation: if `Rel a s`, every
  interface operation on `a` and on `s` gives related results. Most of these lemmas exist already
  (`Rel.rX_bits`, `Rel.wX`, `Rel.setNextPC`, `Rel.vmem_read`, `Rel.vmem_write`). By induction on
  `Stmt`, `exec` on the two interfaces then keeps `Rel`, for every term.
- **Per instruction, generated:** Sail's `execute` on the instruction equals the same term run on
  Sail's interface. This is the reifier's proof with a second configuration: Sail's code is
  monadic (`SailM`, an `EStateM` over hash maps), so the simplification works on binds rather than
  nested writes, and the simp set holds the M2.4 normalizations (`sail_simp`,
  `to_bits_truncate_eq`).
- Then `Arch = Sail` on an instruction is the composition: `Arch.execute = exec_Arch term`
  (G1), `exec_Arch term ~ exec_Sail term` (once), `exec_Sail term = Sail.execute` (generated).
- What is hard: Sail's monadic code has more shapes than `Arch`'s (early returns through
  exceptions, `match` on `ExceptT` results, the misaligned-access split loop); Sail's memory map
  faults on a byte never written (the "every RAM byte present" invariant); the decoder lemma stays
  separate (it is not an `execute`).
- For M4 the same scheme covers the CSR instructions and traps once `ISem` has the statements
  listed above; the relation `Rel` already covers the whole state.

## G3: the verified compiler `ISem` → fast code

Today `Fast`'s fast path is written by hand and proved per instruction class (M2.3:
`Proof/{Rtype,Itype,Branch,Load,Store,MulDiv}.lean`). With `ISem`:

- **The compiler** maps each node to machine-word code: a 32-bit `add` to `UInt32` addition, `slt`
  to an `Int32` compare, `mulhss` to an `Int64` product shifted, `udiv` to `UInt32` division,
  `urem x 4` (the alignment test) to `x &&& 3`. Registers are `Fast`'s `Array UInt32`, memory its
  pages. Widths other than 1, 8, 16, 32, 64 fall back to `BitVec`.
- **Its theorem, once:** for every term `t`, fields `env` and fast state `s`,
  `view (compileRun t env s) = Stmt.run archIface t env (view s)`. The proof is an induction on
  `Expr` and `Stmt` from two lemma sets: one lemma per operator and width (`UInt32` add is `BitVec`
  add, ...; LiveHD's `Translation/OpSpec` and `FastBV` are of this kind, ISA-independent), and one
  lemma per interface operation on `Fast`'s state (`rget` is `rX_bits` of the view, a page read is
  `mem_read` of the view under `PagesOK`, ...), per ISA.
- **Speed.** Interpreting a term at run time is slow. As LiveHD's TV route does with
  `reify_design`, a metaprogram specializes the compiler on each closed term and emits a plain Lean
  function per instruction kind (straight-line `UInt32` code), with the proof that it equals
  `compileRun sem_<NAME>` by unfolding. `Fast`'s step is then the decoder followed by those
  functions, and `Fast = Arch` follows from the compiler theorem and `semOf.sound`: M2.3's
  per-instruction modules are not needed for a new ISA.
- **What G1 taught for G3:**
  - expressions read the state before the instruction, and RISC-V writes one register at the end,
    so compiled code can read registers into locals first;
  - constants arrive as closed terms (`4294967294#32` for JALR's mask) and can be folded;
  - DIV and DIVU are an `ite` on a zero test around `sdiv`/`udiv`, M2.2's `div32` shape;
  - jumps read `misa.C` through `csr 0x301`: a profile with C fixed folds it away (G4).

## Can `Arch` itself be generated from Sail's Lean output?

G1 shows that `Arch`'s instructions follow a small set of shapes (state passing, result pairs,
matches on `Result`) that an 18-field configuration describes. A generator that emits code in those
shapes is plausible. Item by item:

| step | mechanical? | what is hard |
|---|---|---|
| monad → state passing | yes for the instruction bodies: each `readReg r` becomes a field read, each `writeReg r v` a record update, each `throw` a `Result` value | early exits through exceptions inside loops; Sail's `assert` and internal errors, where `Arch` must pick a value and say so (`tvec_addr` of a reserved mode, `privLevel_of_bits 0b10`) |
| register map → fields | yes: the register list comes from Sail's `Register` type (`gen_regs.py` already reads it) | which registers become state and which constants is a property of the configuration, to be proved or checked (M2.4's `Rel` holds the constants) |
| config reads → constants | yes, from the configuration file | the same: a register set once by `sail_model_init` must be shown never written again (no instruction reaches a write: an accessibility argument per CSR) |
| decode chain → one match | the match is mechanical (split on the opcode, then on the fields each pattern compares) | its proof: M2.4's decoder lemma covers 2^30 words by evaluation per opcode, about 500 lines; a generator would emit that proof too |
| integer arithmetic | Sail computes on `Int` (multiply, divide, compare) | each spelling needs a lemma that lowers it to a bit-vector operator; G1 needed 8 such lemmas for M |
| loops | Sail's `while` is now a total loop with fuel (patch 0002); `foreach` is bounded | `ISem` has no loops yet (G6 adds bounded ones) |
| recursion | Sail's `currentlyEnabled` calls itself with a termination measure | `Arch` writes each call out; a generator must unfold it |
| size | — | the full model has 342 instruction constructors, above Lean's runtime limit of 243: route 1 uses a module subset |

A shorter path for the instruction bodies: skip generating `Arch`'s `execute_*` source, and reify
Sail's own `execute_*` into `ISem` (G2's second configuration). `Arch.execute` would then be
`exec archIface (semOf i)` by definition, as the plan's G1 line says, and the bridge lemma per
instruction would be the reifier's proof. The control layer (`try_step`, traps, interrupts, fetch,
the decoder) is small and stays written by hand, mirroring Sail by name as now.

## When

- G2 can start now. It needs Sail's monadic shapes in the reifier and the interface on Sail's
  state.
- G3 starts with or right after M4 (`Fast` covers what `Arch` covers).
- An ISA without a formal spec cannot use the generator. It gets a hand-written `Arch` as its spec,
  or route 2, which derives the model from the RTL and needs no ISA spec.
