/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: `Arch_Model` = Sail per instruction, for every kind

Route 1's RV32 `exec_isem` (`LIFTRVSail/Sail_Bridge/ISemSailTerms.lean`) at RV64. For each of the 135 kinds (101
base, 34 compressed), under `Rel a s` in Machine mode and the instruction's side condition on `Arch_Model`'s machine
(`ExecSide`), Sail's `execute` on the instruction returns `Arch_Model`'s result (as Sail's) in a state related to
`Arch_Model`'s machine after it (`ExecRel`, route 1's RV32 form). Composed from three facts:
1. `Arch_Model.execute` runs the kind's term on the machine (`semOf.sound`, by definition), and on an AMO whose
   accesses are in RAM the fix-up `amoFault` changes nothing (`amoFault_id`: no access of the term faults);
2. the simulation (`Sim.lean`, `sail_sim64_run`): the term run on both models from related states gives the same
   outcome in related states, given `csrsIn` (every term reads at a literal number only `csrRd64`'s and writes only
   `csrWr64`'s, by evaluation) and `AccessOKX` (from `ExecSide`, kind by kind);
3. Sail's `execute` is the term run on Sail's state (`sail_read64.<NAME>`, the reader's proof), under `SailPrim`
   (from `Rel` in Machine mode, `SailPrim.of_rel`) and `ReadSide` (from `ExecSide` under `Rel`, `Rel.readSide`).

**The side condition** (`ExecSide`, on `Arch_Model`'s machine): a jump or branch target is even (Sail's `jump_to`
asserts it; a decoded offset is even and so is the pc); a load's or store's bytes are in RAM outside the CLINT and the
HTIF window (`MemOK`; aligned or not: a misaligned access traps in both before it accesses); an AMO's address is
aligned, in RAM, outside the windows (`AmoOK`). Every other kind has none.

**Machine mode.** In User mode (reached only by an MRET while `mstatus.MPP` holds its reset value) Sail's loads and
stores stop with an internal error in translation (`Mem.lean`), so `SailPrim` holds in Machine mode only.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Sim
import LIFTRV64Sail.Sail_Bridge.Sys
import LIFTRV64Sail.Arch_Model.Exec

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxRecDepth 4000
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem
open LIFTRV64Sail.ISem (archIface archRdCsr archWrCsr resValidCsr resAddrCsr isemSig64 archRun toResult semOf semOfC
  semOf0 semOf1 semOf2 semOf3 semOf4 semOf5 semOf6 semOf7 semOf8 semOf9 semOf10)

variable {a : Arch_Model.Machine} {s : St}

/-! ## The side condition, on `Arch_Model`'s machine -/

/-- An AMO's access: aligned, in RAM, outside the CLINT and the HTIF window. -/
structure AmoOK (a : Arch_Model.Machine) (x : BitVec 64) (w : Nat) : Prop where
  mem : MemOK a x w
  lo : 0x80000000 ≤ x.toNat
  hi : x.toNat + w ≤ 0x100000000
  al : x.toNat % w = 0

/-- **The side condition of an instruction** on the machine it executes on (route 1's RV32 `ExecSide`): a jump or
branch target even, a load's or store's bytes in RAM outside the windows (`MemOK`), an AMO's address aligned there
(`AmoOK`). The shapes are `ReadSide`'s (`ReadCfg.lean`) with `Arch_Model`'s pc and registers. -/
def ExecSide (a : Arch_Model.Machine) : Arch_Model.Instr → Prop
  | .JAL imm _ => (a.pc + imm.signExtend 64).getLsbD 0 = false
  | .BTYPE imm _ _ _ => (a.pc + imm.signExtend 64).getLsbD 0 = false
  | .C_J imm => (a.pc + ((imm ++ 0#1).signExtend 21).signExtend 64).getLsbD 0 = false
  | .C_BEQZ imm _ => (a.pc + ((imm ++ 0#1).signExtend 13).signExtend 64).getLsbD 0 = false
  | .C_BNEZ imm _ => (a.pc + ((imm ++ 0#1).signExtend 13).signExtend 64).getLsbD 0 = false
  | .LOAD imm rs1 _ _ w => MemOK a (Arch_Model.rX_bits a rs1 + imm.signExtend 64) w
  | .STORE imm _ rs1 w => MemOK a (Arch_Model.rX_bits a rs1 + imm.signExtend 64) w
  | .LOADRES _ _ rs1 w _ => MemOK a (Arch_Model.rX_bits a rs1) w
  | .STORECON _ _ _ rs1 w _ => MemOK a (Arch_Model.rX_bits a rs1) w
  | .AMO _ _ _ _ rs1 w _ => AmoOK a (Arch_Model.rX_bits a rs1) w
  | .C_LW uimm rsc _ =>
    MemOK a (Arch_Model.rX_bits a ((1#1 ++ rsc).setWidth 5) + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_LD uimm rsc _ =>
    MemOK a (Arch_Model.rX_bits a ((1#1 ++ rsc).setWidth 5) + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | .C_SW uimm rsc1 _ =>
    MemOK a (Arch_Model.rX_bits a ((1#1 ++ rsc1).setWidth 5) + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_SD uimm rsc1 _ =>
    MemOK a (Arch_Model.rX_bits a ((1#1 ++ rsc1).setWidth 5) + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | .C_LWSP uimm _ => MemOK a (Arch_Model.rX_bits a 2#5 + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_LDSP uimm _ => MemOK a (Arch_Model.rX_bits a 2#5 + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | .C_SWSP uimm _ => MemOK a (Arch_Model.rX_bits a 2#5 + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_SDSP uimm _ => MemOK a (Arch_Model.rX_bits a 2#5 + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | _ => True

/-! ## The side condition under `Rel` is the reading's -/

theorem Rel.memNT (h : Rel a s) {x : BitVec 64} {w : Nat} (hm : MemOK a x w) : MemNT s x w :=
  ⟨_, h.mem_read (AccessType.Read Data) x w hm.mmio_r hm.phys hm.ram, fun _ he => by cases he⟩

theorem Rel.wrNT (h : Rel a s) {x : BitVec 64} {w : Nat} (hm : MemOK a x w) : WrNT s x w :=
  fun d => ⟨_, _, h.mem_write_value x w d hm.mmio_w hm.phys, Or.inl rfl⟩

theorem Rel.ramOK (h : Rel a s) {x : BitVec 64} {w : Nat} (hm : AmoOK a x w) : RamOK s x w :=
  ⟨hm.lo, hm.hi, hm.al, by rw [h.within_mmio_readable, hm.mem.mmio_r], by rw [h.within_mmio_writable, hm.mem.mmio_w]⟩

/-- Under `Rel`, `Arch_Model`'s side condition is the reading's (`ReadSide`, on Sail's state). -/
theorem Rel.readSide (h : Rel a s) {i : Arch_Model.Instr} (hs : ExecSide a i) : ReadSide s i := by
  cases i <;> simp only [ExecSide, ReadSide, h.sailPc_eq, h.sailRdReg_eq] at hs ⊢ <;>
    first | trivial | exact hs | exact h.memNT hs | exact h.wrNT hs | exact h.ramOK hs

/-! ## The AMO fix-up changes nothing on an access in RAM -/

/-- The term traps with no literal load access fault (`Stmt.trap` with that cause). -/
def noLF : {Γ : List Ty} → Stmt isemSig64 Arch_Model.ExceptionType Γ → Bool
  | _, .trap c _ => c != .E_Load_Access_Fault
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k | _, .load _ _ k | _, .store _ _ _ k | _, .rdcsr _ k
  | _, .wrcsr _ _ k | _, .xret k => noLF k
  | _, .ite _ x y => noLF x && noLF y
  | _, .ret | _, .illegal | _, .wait | _, .trapAt _ _ => true

/-- A term whose every access on `Arch_Model`'s run is `MemOK` and which has no literal load access fault ends with
no load access fault: its loads and stores do not fault. -/
theorem exec_noLF {a0 : Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (m : Arch_Model.Machine),
    t.AccessOKX archIface memOK64 csrRd64 csrWr64 a0 env m → noLF t = true →
    ∀ v, (t.exec archIface a0 env m).1 ≠ .trap .E_Load_Access_Fault v
  | _, _, .ret, _, _, _, v => by simp [Stmt.exec]
  | _, env, .trap c x, _, _, hn, v => by
    simp only [noLF, bne_iff_ne, ne_eq] at hn
    simp only [Stmt.exec, ne_eq, Outcome.trap.injEq, not_and]
    exact fun hc => absurd hc hn
  | _, env, .wreg r x k, m, hok, hn, v => exec_noLF env k _ hok hn v
  | _, env, .setpc x k, m, hok, hn, v => exec_noLF env k _ hok hn v
  | _, env, .wcsr c x k, m, hok, hn, v => exec_noLF env k _ hok hn v
  | _, env, .ite c x y, m, hok, hn, v => by
    simp only [noLF, Bool.and_eq_true] at hn
    simp only [LIFT.ISem.Stmt.AccessOKX] at hok
    simp only [Stmt.exec]
    split
    · next hc => simp only [hc, ↓reduceIte] at hok; exact exec_noLF env x m hok hn.1 v
    · next hc => simp only [hc, Bool.false_eq_true, ↓reduceIte] at hok; exact exec_noLF env y m hok hn.2 v
  | _, env, .load n x k, m, hok, hn, v => by
    simp only [LIFT.ISem.Stmt.AccessOKX] at hok
    simp only [Stmt.exec, arch_rdMem hok.1]
    exact exec_noLF _ k m (hok.2 _ (arch_rdMem hok.1)) hn v
  | _, env, .store n x y k, m, hok, hn, v => by
    simp only [LIFT.ISem.Stmt.AccessOKX] at hok
    simp only [Stmt.exec, arch_wrMem hok.1]
    exact exec_noLF _ k _ (hok.2 _ (arch_wrMem hok.1 _)) hn v
  | _, env, .rdcsr c k, m, hok, hn, v => exec_noLF _ k _ hok.2 hn v
  | _, env, .wrcsr c x k, m, hok, hn, v => exec_noLF _ k _ hok.2 hn v
  | _, env, .xret k, m, hok, hn, v => exec_noLF _ k _ hok hn v
  | _, _, .illegal, _, _, _, v => by simp [Stmt.exec]
  | _, _, .wait, _, _, _, v => by simp [Stmt.exec]
  | _, _, .trapAt c x, _, _, _, v => by simp [Stmt.exec]

/-- `amoFault` changes only a load access fault. -/
theorem amoFault_id (i : Arch_Model.Instr) (o : Outcome Arch_Model.ExceptionType 64)
    (ho : ∀ v, o ≠ .trap .E_Load_Access_Fault v) : Arch_Model.amoFault i (toResult o) = toResult o := by
  cases o with
  | trap e v =>
    cases e <;> simp only [toResult, Arch_Model.amoFault]
    exact absurd rfl (ho v)
  | _ => rfl

/-! ## The composition -/

/-- **`Arch_Model` = Sail on one instruction** (route 1's RV32 `ExecRel`): Sail's `execute` returns `Arch_Model`'s
result, as Sail's, in a state related to `Arch_Model`'s machine after the instruction. -/
def ExecRel (a : Arch_Model.Machine) (s : St) (i : Arch_Model.Instr) : Prop :=
  ∃ s', LeanRV64IMAC.Functions.execute (Instr.toSail i) s = .ok (resToSail (Arch_Model.execute a i).1) s' ∧
    Rel (Arch_Model.execute a i).2 s'

/-- What the composition needs of an instruction's row (its term `t`, its fields `env`): Sail's `execute` is the term
run on Sail's state, the term's literal CSR numbers are accepted, its accesses on `Arch_Model`'s run are, and it has no
literal load access fault. -/
structure RowOK (a : Arch_Model.Machine) (s : St) (i : Arch_Model.Instr) {Γ : List Ty}
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (env : Env Γ) : Prop where
  sail : LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 t env s
  csrs : t.csrsIn csrRd64 csrWr64 = true
  acc : t.AccessOKX archIface memOK64 csrRd64 csrWr64 a env a
  nolf : noLF t = true

/-- `Arch_Model.execute` on a row of `semOf`: its term run on the machine, the AMO fix-up idle. -/
theorem arch_execute_semOf {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hx : semOf i = some x)
    (hacc : x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a) (hn : noLF x.t = true) :
    Arch_Model.execute a i = archRun x.t x.env a := by
  have he := amoFault_id i (x.t.run archIface x.env a).1 (exec_noLF x.env x.t a hacc hn)
  simp only [Arch_Model.execute, hx, archRun, he]

theorem execRel_of_row (h : Rel a s) {i : Arch_Model.Instr} {Γ : List Ty} {t : Stmt isemSig64 Arch_Model.ExceptionType Γ}
    {env : Env Γ} (hr : RowOK a s i t env) (he : Arch_Model.execute a i = archRun t env a) : ExecRel a s i := by
  obtain ⟨h1, h2⟩ := sail_sim64_run h t env hr.csrs hr.acc
  unfold ExecRel
  refine ⟨(t.run sailIface64 env s).2, ?_, ?_⟩
  · rw [hr.sail, h1, he]
  · rw [he]; exact h2

/-! ## The rows, table by table -/

open Lean Elab Tactic Meta in
/-- Sail's `execute` on a row is its term run on Sail's state: `sail_read64.<NAME>` for the term `sem_<NAME>` the
goal names (the reader's theorem of that row), with `SailPrim` and `ReadSide` from the context. -/
elab "sail_row" : tactic => withMainContext do
  let ty ← instantiateMVars (← getMainTarget)
  let isTerm : Expr → Bool := fun e => match e with
    | .const n _ => n.getPrefix == `LIFTRV64Sail.ISem && (match n with
        | .str _ s => "sem_".isPrefixOf s
        | _ => false)
    | _ => false
  let some c := ty.find? isTerm | throwError "sail_row: no term in the goal"
  let nm := match c.constName! with
    | .str _ s => String.ofList (s.toList.drop 4)
    | _ => ""
  let thm := mkIdent (`LIFTRV64Sail.Sail_Bridge.sail_read64 ++ Name.mkSimple nm)
  evalTactic (← `(tactic| (apply $thm <;> assumption)))

set_option hygiene false in
/-- `AccessOKX` of a row's term from the side condition `hs`: unfold the term, evaluate `AccessOKX` on `Arch_Model`'s
interface, and close the access conditions with `hs` (an AMO's load and store, SC's store after its test). -/
macro "acc_tac" : tactic => `(tactic| (
  try simp only [ExecSide, BitVec.zeroExtend] at hs
  isem_unfold
  simp [LIFT.ISem.Stmt.AccessOKX, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, memOK64,
    csrWr64, resValidCsr, resAddrCsr]
  try (intros; first | exact hs | exact ⟨hs, fun _ _ => hs⟩ | exact ⟨hs.mem, fun _ _ => hs.mem⟩)))

/-! ### The CSR rows: their accesses follow their check -/

macro "acc_simp" : tactic => `(tactic| (isem_unfold; simp [LIFT.ISem.Stmt.AccessOKX, Expr.eval, Env.get_cons_here,
  Env.get_cons_there, archIface, memOK64, csrWr64, resValidCsr, resAddrCsr]))

theorem acc_CSRRW (a : Arch_Model.Machine) (c : BitVec 12) (rs1 rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRW.AccessOKX archIface memOK64 csrRd64 csrWr64 a (.cons c (.cons rs1 (.cons rd .nil))) a := by
  acc_simp
  try (intro hc; by_cases hz : rd = 0#5 <;> simp_all)

theorem acc_CSRRWI (a : Arch_Model.Machine) (c : BitVec 12) (imm rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRWI.AccessOKX archIface memOK64 csrRd64 csrWr64 a (.cons c (.cons imm (.cons rd .nil))) a := by
  acc_simp
  try (intro hc; by_cases hz : rd = 0#5 <;> simp_all)

theorem acc_CSRRS (a : Arch_Model.Machine) (c : BitVec 12) (rs1 rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRS.AccessOKX archIface memOK64 csrRd64 csrWr64 a (.cons c (.cons rs1 (.cons rd .nil))) a := by
  acc_simp
  intro hc
  by_cases hz : rs1 = 0#5
  · simp_all
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    simp_all

theorem acc_CSRRC (a : Arch_Model.Machine) (c : BitVec 12) (rs1 rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRC.AccessOKX archIface memOK64 csrRd64 csrWr64 a (.cons c (.cons rs1 (.cons rd .nil))) a := by
  acc_simp
  intro hc
  by_cases hz : rs1 = 0#5
  · simp_all
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    simp_all

theorem acc_CSRRSI (a : Arch_Model.Machine) (c : BitVec 12) (imm rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRSI.AccessOKX archIface memOK64 csrRd64 csrWr64 a (.cons c (.cons imm (.cons rd .nil))) a := by
  acc_simp
  intro hc
  by_cases hz : imm = 0#5
  · simp_all
  · have hz' : (imm == 0#5) = false := by simpa using hz
    simp_all

theorem acc_CSRRCI (a : Arch_Model.Machine) (c : BitVec 12) (imm rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRCI.AccessOKX archIface memOK64 csrRd64 csrWr64 a (.cons c (.cons imm (.cons rd .nil))) a := by
  acc_simp
  intro hc
  by_cases hz : imm = 0#5
  · simp_all
  · have hz' : (imm == 0#5) = false := by simpa using hz
    simp_all

/-- `AccessOKX` of a CSR row (the lemmas above). -/
macro "acc_csr" : tactic => `(tactic| first
  | with_reducible apply acc_CSRRW | with_reducible apply acc_CSRRWI | with_reducible apply acc_CSRRS
  | with_reducible apply acc_CSRRC | with_reducible apply acc_CSRRSI | with_reducible apply acc_CSRRCI)

theorem semOf0_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf0 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf0 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf0_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf0 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf0 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOf1_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf1 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf1 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf1_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf1 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf1 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOf2_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf2 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf2 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf2_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf2 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf2 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOf3_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf3 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf3 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf3_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf3 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf3 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOf4_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf4 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf4 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf4_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf4 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf4 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOf5_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf5 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf5 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf5_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf5 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf5 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOf6_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf6 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf6 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf6_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf6 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf6 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOf7_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf7 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf7 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf7_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf7 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf7 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_csr, rfl⟩)

theorem semOf8_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf8 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf8 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf8_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf8 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf8 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOf9_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf9 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf9 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf9_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf9 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf9 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOf10_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf10 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf10 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf10_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf10 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true := by
  unfold semOf10 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl⟩)

theorem semOfC_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOfC i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOfC at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOfC_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOfC i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKX archIface memOK64 csrRd64 csrWr64 a x.env a ∧ noLF x.t = true ∧
      semOf i = none := by
  unfold semOfC at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by acc_tac, rfl, rfl⟩)

/-! ## `Arch_Model` = Sail on every kind -/

theorem orElse_some {α : Type} {o₁ o₂ : Option α} {x : α} (h : (o₁ <|> o₂) = some x) : o₁ = some x ∨ o₂ = some x := by
  cases o₁ with
  | none => exact Or.inr h
  | some y => exact Or.inl h

/-- A row of `semOf` (the 101 base kinds): the three facts, from one of the eleven tables. -/
theorem semOf_rowOK (h : Rel a s) (hpm : a.priv = .machine) {i : Arch_Model.Instr}
    {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i) (hx : semOf i = some x) :
    RowOK a s i x.t x.env := by
  have hp := SailPrim.of_rel h hpm
  have hr := h.readSide hs
  unfold semOf at hx
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf0_row hs hx; exact ⟨semOf0_sail hp hr hx, c, ac, n⟩
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf1_row hs hx; exact ⟨semOf1_sail hp hr hx, c, ac, n⟩
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf2_row hs hx; exact ⟨semOf2_sail hp hr hx, c, ac, n⟩
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf3_row hs hx; exact ⟨semOf3_sail hp hr hx, c, ac, n⟩
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf4_row hs hx; exact ⟨semOf4_sail hp hr hx, c, ac, n⟩
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf5_row hs hx; exact ⟨semOf5_sail hp hr hx, c, ac, n⟩
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf6_row hs hx; exact ⟨semOf6_sail hp hr hx, c, ac, n⟩
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf7_row hs hx; exact ⟨semOf7_sail hp hr hx, c, ac, n⟩
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf8_row hs hx; exact ⟨semOf8_sail hp hr hx, c, ac, n⟩
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf9_row hs hx; exact ⟨semOf9_sail hp hr hx, c, ac, n⟩
  · obtain ⟨c, ac, n⟩ := semOf10_row hs hx; exact ⟨semOf10_sail hp hr hx, c, ac, n⟩

/-- The kinds of stage 1: an instruction of `semOf`'s tables (101 base kinds) or of `semOfC`'s (34 compressed). -/
def covered (i : Arch_Model.Instr) : Prop := (semOf i).isSome = true ∨ (semOfC i).isSome = true

/-- **`Arch_Model` = Sail per instruction, for every kind of stage 1** (route 1's RV32 `exec_isem`): under `Rel` in
Machine mode and the instruction's side condition `ExecSide`, Sail's `execute` returns `Arch_Model`'s result in a
state related to `Arch_Model`'s machine after it. -/
theorem exec_isem64 (h : Rel a s) (hpm : a.priv = .machine) {i : Arch_Model.Instr} (hi : covered i)
    (hs : ExecSide a i) : ExecRel a s i := by
  rcases hi with hi | hi
  · obtain ⟨x, hx⟩ := Option.isSome_iff_exists.mp hi
    have hr := semOf_rowOK h hpm hs hx
    exact execRel_of_row h hr (arch_execute_semOf hx hr.acc hr.nolf)
  · obtain ⟨x, hx⟩ := Option.isSome_iff_exists.mp hi
    obtain ⟨c, ac, n, h0⟩ := semOfC_row hs hx
    have hr : RowOK a s i x.t x.env := ⟨semOfC_sail (SailPrim.of_rel h hpm) (h.readSide hs) hx, c, ac, n⟩
    exact execRel_of_row h hr (by simp only [Arch_Model.execute, h0, hx] <;> rfl)

end LIFTRV64Sail.Sail_Bridge
