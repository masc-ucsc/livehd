/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: `Arch_Model` = Sail per instruction, for every kind

Route 1's RV32 `exec_isem` (`LIFTRV32Sail/Sail_Bridge/ISemSailTerms.lean`) at RV64, with S, U and Sv39. For each of the
136 kinds (102 base, 34 compressed), under `Rel a s` and the instruction's side condition on `Arch_Model`'s machine
(`ExecSide`), Sail's `execute` on the instruction returns `Arch_Model`'s result (as Sail's) in a state related to
`Arch_Model`'s machine after it (`ExecRel`, route 1's RV32 form), in every privilege. Composed from three facts:
1. `Arch_Model.execute` runs the kind's term on the machine (`semOf.sound`, by definition); on an AMO the fix-ups are
   idle where the `ReadWrite` translation succeeds and the accesses are in RAM (`amoPre_of_side`; `amoFault_id`: no
   access of the term faults, since after the `ReadWrite` fill the read's and the write's translations give the same
   physical address, `translateAddr_rw_fill`);
2. the simulation (`Sim.lean`, `sail_sim64_run`): the term run on both models from related states gives the same
   outcome in related states, given `csrsIn` (by evaluation) and `AccessOKG` (from `ExecSide`, kind by kind);
3. Sail's `execute` is the term run on Sail's state (`sail_read64.<NAME>`, the reader's proof), under `SailPrim`
   (`SailPrim.of_rel`, for every Sail state related to a machine) and `ReadSide` (from `ExecSide` under `Rel`,
   `Rel.readSide`).

**The side condition** (`ExecSide`, on `Arch_Model`'s machine): a jump or branch target is even (Sail's `jump_to`
asserts it); a load's or store's bytes are in RAM outside the CLINT and the HTIF window (`MemOK`; aligned or not: a
misaligned access traps in both before it accesses) or 4 bytes in HTIF's window (`HtifOK`: the device's read and
write, `Device.lean`), at the physical address a translation the bridge covers gives (`LoadOK`, `StoreOK`, `XlatW`:
Bare, or Sv39 with the walk in RAM; for an SC, its probe's fill first, `wr0_fill`); an AMO's `ReadWrite` translation
covered and successful, at a physical address aligned in RAM outside the windows (`AmoAccOK`; its read and write
translate on the `ReadWrite` fill to that address, `translateAddr_rw_fill`). Every other kind has none: the CSR
instructions, MRET, SRET, SFENCE.VMA, WFI, ECALL and the rest are covered in every privilege and translation mode.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Sim
import LIFTRV64Sail.Sail_Bridge.DecDefs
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
  semOf0 semOf1 semOf2 semOf3 semOf4 semOf5 semOf6 semOf7 semOf8 semOf9 semOf10 semOf11)

variable {a : Arch_Model.Machine} {s : St}

/-! ## The side condition, on `Arch_Model`'s machine -/

/-- An AMO's access: aligned, in RAM, outside the CLINT and the HTIF window. -/
structure AmoArch (a : Arch_Model.Machine) (x : BitVec 64) (w : Nat) : Prop where
  mem : MemOK a x w
  lo : 0x80000000 ≤ x.toNat
  hi : x.toNat + w ≤ 0x100000000
  al : x.toNat % w = 0

/-- **A load's access the bridge covers**: its translation (`XlatW`: Bare, or Sv39 with the walk in RAM), and at the
physical address it gives, the bytes in RAM outside the windows or 4 bytes in HTIF's window (`memOK64`). -/
def LoadOK (a : Arch_Model.Machine) (x : BitVec 64) (w : Nat) : Prop :=
  XlatW a x .Read ∧ ∀ pa, Arch_Model.xlatPA a x .Read = .Ok pa → memOK64 a w pa

/-- **A store's access the bridge covers**, the same for a write. -/
def StoreOK (a : Arch_Model.Machine) (x : BitVec 64) (w : Nat) : Prop :=
  XlatW a x .Write ∧ ∀ pa, Arch_Model.xlatPA a x .Write = .Ok pa → memOK64 a w pa

/-- **An AMO's access the bridge covers**: its `ReadWrite` translation covered (`XlatW`: Bare, or Sv39 with the walk in
RAM) and successful, and the physical address it gives aligned in RAM outside the CLINT and the HTIF window. -/
def AmoAccOK (a : Arch_Model.Machine) (x : BitVec 64) (w : Nat) : Prop :=
  XlatW a x .ReadWrite ∧ ∃ pa, Arch_Model.xlatPA a x .ReadWrite = .Ok pa ∧ AmoArch a pa w

/-- **The side condition of an instruction** on the machine it executes on (route 1's RV32 `ExecSide`): a jump or
branch target even; a load's (and LR's) or store's (and SC's) access covered (`LoadOK`, `StoreOK`); an AMO's
translation covered and successful into RAM (`AmoAccOK`). The shapes are `ReadSide`'s (`ReadCfg.lean`) with
`Arch_Model`'s pc and registers. -/
def ExecSide (a : Arch_Model.Machine) : Arch_Model.Instr → Prop
  | .JAL imm _ => (a.pc + imm.signExtend 64).getLsbD 0 = false
  | .BTYPE imm _ _ _ => (a.pc + imm.signExtend 64).getLsbD 0 = false
  | .C_J imm => (a.pc + ((imm ++ 0#1).signExtend 21).signExtend 64).getLsbD 0 = false
  | .C_BEQZ imm _ => (a.pc + ((imm ++ 0#1).signExtend 13).signExtend 64).getLsbD 0 = false
  | .C_BNEZ imm _ => (a.pc + ((imm ++ 0#1).signExtend 13).signExtend 64).getLsbD 0 = false
  | .LOAD imm rs1 _ _ w => LoadOK a (Arch_Model.rX_bits a rs1 + imm.signExtend 64) w
  | .STORE imm _ rs1 w => StoreOK a (Arch_Model.rX_bits a rs1 + imm.signExtend 64) w
  | .LOADRES _ _ rs1 w _ => LoadOK a (Arch_Model.rX_bits a rs1) w
  | .STORECON _ _ _ rs1 w _ => StoreOK a (Arch_Model.rX_bits a rs1) w
  | .AMO _ _ _ _ rs1 w _ => AmoAccOK a (Arch_Model.rX_bits a rs1) w
  | .C_LW uimm rsc _ =>
    LoadOK a (Arch_Model.rX_bits a ((1#1 ++ rsc).setWidth 5) + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_LD uimm rsc _ =>
    LoadOK a (Arch_Model.rX_bits a ((1#1 ++ rsc).setWidth 5) + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | .C_SW uimm rsc1 _ =>
    StoreOK a (Arch_Model.rX_bits a ((1#1 ++ rsc1).setWidth 5) + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_SD uimm rsc1 _ =>
    StoreOK a (Arch_Model.rX_bits a ((1#1 ++ rsc1).setWidth 5) + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | .C_LWSP uimm _ => LoadOK a (Arch_Model.rX_bits a 2#5 + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_LDSP uimm _ => LoadOK a (Arch_Model.rX_bits a 2#5 + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | .C_SWSP uimm _ => StoreOK a (Arch_Model.rX_bits a 2#5 + ((uimm ++ 0b00#2).zeroExtend 12).signExtend 64) 4
  | .C_SDSP uimm _ => StoreOK a (Arch_Model.rX_bits a 2#5 + ((uimm ++ 0b000#3).zeroExtend 12).signExtend 64) 8
  | _ => True

/-! ## The side condition under `Rel` is the reading's -/

/-- A data read in HTIF's window faults only with the load access fault. -/
theorem htif_read_err {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) {e : Arch_Model.ExceptionType}
    (he : Arch_Model.mmio_read a .Read x 4 = .Err e) : e = .E_Load_Access_Fault := by
  revert he
  unfold Arch_Model.mmio_read Arch_Model.htif_load
  simp only [hh.clint, Bool.false_eq_true, ite_false]
  repeat' split
  all_goals
    intro he
    first
      | (simp only [Arch_Model.Result.Err.injEq] at he; subst he; rfl)
      | (simp at he)

/-- A data write in HTIF's window succeeds or faults with the store/AMO access fault. -/
theorem htif_write_res {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) (d : BitVec (8 * 4)) :
    (Arch_Model.mmio_write a x 4 d).1 = .Ok true ∨ (Arch_Model.mmio_write a x 4 d).1 = .Err .E_SAMO_Access_Fault := by
  unfold Arch_Model.mmio_write Arch_Model.htif_store
  simp only [hh.clint, hh.htif, Bool.false_eq_true, ite_false, ite_true]
  split
  · exact Or.inr rfl
  · exact Or.inl rfl

theorem Rel.memNT (h : Rel a s) {x : BitVec 64} {w : Nat} (hm : memOK64 a w x) : MemNT s x w := by
  rcases hm with hm | hm
  · exact ⟨_, h.mem_read (AccessType.Read Data) x w hm.mmio_r hm.phys hm.ram, fun _ he => by cases he⟩
  · obtain rfl := hm.w4
    refine ⟨_, h.mem_read_htif hm, fun e he => ?_⟩
    cases hr : Arch_Model.mmio_read a .Read x 4 with
    | Ok v => rw [hr] at he; cases he
    | Err e' => rw [hr] at he; cases he; rw [htif_read_err hm hr]; rfl

theorem Rel.wrNT (h : Rel a s) {x : BitVec 64} {w : Nat} (hm : memOK64 a w x) : WrNT s x w := by
  rcases hm with hm | hm
  · exact fun d => ⟨_, _, h.mem_write_value x w d hm.mmio_w hm.phys, Or.inl rfl⟩
  · obtain rfl := hm.w4
    intro d
    obtain ⟨s', e, -⟩ := h.mem_write_value_htif hm d
    refine ⟨_, _, e, ?_⟩
    rcases htif_write_res hm d with hr | hr <;> rw [hr] <;> simp [resultToSail, excToSail]

theorem Rel.ramOK (h : Rel a s) {x : BitVec 64} {w : Nat} (hm : AmoArch a x w) : RamOK s x w :=
  ⟨hm.lo, hm.hi, hm.al, by rw [h.within_mmio_readable, hm.mem.mmio_r], by rw [h.within_mmio_writable, hm.mem.mmio_w]⟩

/-- Where translation is Bare, Sail's translation of a data access is `XlatOK`: the identity, the state (with its TLB
register set to the value it holds), the same again, no fault, the page offset kept. -/
theorem Rel.xlatOK_bare (h : Rel a s) (hb : XlatBare a) (t : AccessType Unit) (ht : t ≠ .InstructionFetch ())
    (x : BitVec 64) : XlatOK s x t := by
  refine ⟨⟨.Ok (.Physaddr x, ()), tlbToSail a.tlb, ?_⟩, ?_, ?_, ?_⟩
  · rw [St.setReg_self s .tlb _ h.tlb_get]; exact h.xlat_bare hb t ht x
  · intro r hr
    rw [h.sailFill_bare hb t ht x] at hr ⊢
    exact hr
  · intro e he
    rw [h.sailXlat_bare hb t ht x] at he
    cases he
  · intro pa hpa
    rw [h.sailXlat_bare hb t ht x] at hpa
    cases hpa
    rfl

theorem memOK64.congr_mhc {m m' : Arch_Model.Machine} (h : SameMHC m m') {n : Nat} {x : BitVec 64}
    (hm : memOK64 m n x) : memOK64 m' n x := by
  rcases hm with hm | hm
  · exact Or.inl (hm.congr_mhc h)
  · exact Or.inr (hm.congr_mhc h)

theorem fill_same (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    SameMHC m (Arch_Model.translateAddr m v ac).2 := by
  obtain ⟨t, ht⟩ := translateAddr_frame m v ac
  rw [ht]; exact ⟨rfl, rfl, rfl⟩

/-- A physical address the bridge's translation gives, as Sail's. -/
theorem Rel.sailXlat_ok (h : Rel a s) {ac : Arch_Model.AccessType} {x : BitVec 64} (hw : XlatW a x ac) {pa : BitVec 64}
    (hpa : sailXlat s x (accToSail ac) = .Ok pa) : Arch_Model.xlatPA a x ac = .Ok pa := by
  rw [h.sailXlat_gen ac x hw] at hpa
  cases hx : Arch_Model.xlatPA a x ac with
  | Ok q => rw [hx] at hpa; cases hpa; rfl
  | Err e => rw [hx] at hpa; cases hpa

theorem Rel.xlatNT (h : Rel a s) {x : BitVec 64} {w : Nat} (hm : LoadOK a x w) : XlatNT s x w := by
  refine ⟨h.xlatOK .Read x hm.1, fun pa hpa => ?_⟩
  have hp := h.sailXlat_ok (ac := .Read) hm.1 hpa
  exact (h.fill .Read x hm.1).2.memNT ((hm.2 pa hp).congr_mhc (fill_same a x .Read))

theorem Rel.xlatWNT (h : Rel a s) {x : BitVec 64} {w : Nat} (hm : StoreOK a x w) : XlatWNT s x w := by
  refine ⟨h.xlatOK .Write x hm.1, fun pa hpa => ?_⟩
  have hp := h.sailXlat_ok (ac := .Write) hm.1 hpa
  exact (h.fill .Write x hm.1).2.wrNT ((hm.2 pa hp).congr_mhc (fill_same a x .Write))

/-- An access in RAM where translation is Bare is a store the bridge covers. -/
theorem StoreOK_of_bare {x : BitVec 64} {w : Nat} (hm : memOK64 a w x) (hb : XlatBare a) : StoreOK a x w := by
  refine ⟨XlatW_of_bare hb x .Write (by decide), fun pa hpa => ?_⟩
  rw [arch_xlatPA_bare hb x .Write (by decide)] at hpa
  cases hpa; exact hm

/-- **An AMO's access under `Rel`** (`AmoOK`, the reading's): its translation `AmoXlat` (`Rel.amoXlat`), and the
physical address in RAM outside the MMIO windows on the fill. -/
theorem Rel.amoOK (h : Rel a s) {x : BitVec 64} {w : Nat} (hm : AmoAccOK a x w) : AmoOK s x w := by
  obtain ⟨hw, pa, hpa, ham⟩ := hm
  obtain ⟨hx, hp, hrel⟩ := h.amoXlat hw hpa
  refine ⟨hx, ?_⟩
  rw [hp]
  exact hrel.ramOK ⟨ham.mem.congr_mhc (fill_same a x .ReadWrite), ham.lo, ham.hi, ham.al⟩

set_option maxHeartbeats 8000000 in
/-- Under `Rel`, `Arch_Model`'s side condition is the reading's (`ReadSide`, on Sail's state). -/
theorem Rel.readSide (h : Rel a s) {i : Arch_Model.Instr} (hs : ExecSide a i) : ReadSide s i := by
  cases i <;> simp only [ExecSide, ReadSide, h.sailPc_eq, h.sailRdReg_eq] at hs ⊢ <;>
    first
      | exact True.intro
      | with_reducible exact hs
      | with_reducible exact h.xlatNT hs
      | with_reducible exact h.xlatWNT hs
      | with_reducible exact h.xlatWNT (StoreOK_of_bare hs.1 hs.2)
      | with_reducible exact h.amoOK hs

/-! ## The AMO fix-up changes nothing on an access in RAM -/

/-- The term traps with no literal load access or page fault (`Stmt.trap` with that cause). -/
def noLF : {Γ : List Ty} → Stmt isemSig64 Arch_Model.ExceptionType Γ → Bool
  | _, .trap c _ => c != .E_Load_Access_Fault && c != .E_Load_Page_Fault
  | _, .wreg _ _ k | _, .setpc _ k | _, .wcsr _ _ k | _, .load _ _ k | _, .store _ _ _ k | _, .rdcsr _ k
  | _, .wrcsr _ _ k | _, .xret k => noLF k
  | _, .ite _ x y => noLF x && noLF y
  | _, .ret | _, .illegal | _, .wait | _, .trapAt _ _ => true

/-- A write in RAM (or of no byte) whose translation succeeds succeeds. -/
theorem arch_wrMem_ok {m : Arch_Model.Machine} {n : Nat} {x : BitVec 64} (hm : memRAMW64 m n x) (v : BitVec (8 * n)) :
    ∃ m', archIface.wrMem m n x v = (none, m') := by
  obtain ⟨pa, hp, hm⟩ := hm
  have hT : Arch_Model.translateAddr m x .Write = (.Ok pa, Arch_Model.xlatFill m x .Write) := by
    simp only [Arch_Model.xlatPA] at hp; simp only [Arch_Model.xlatFill, ← hp]
  show ∃ m', LIFTRV64Sail.ISem.archWrMem m n x v = (none, m')
  rcases hm with rfl | hm
  · exact ⟨Arch_Model.xlatFill m x .Write, by simp only [LIFTRV64Sail.ISem.archWrMem, hT, beq_self_eq_true, ite_true]⟩
  · have hn : (n == 0) = false := by have := hm.pos; simp; omega
    have hm' : MemOK (Arch_Model.xlatFill m x .Write) pa n := hm.congr_mhc (fill_same m x .Write)
    refine ⟨{ Arch_Model.xlatFill m x .Write with
      mem := Arch_Model.writeBytes (Arch_Model.xlatFill m x .Write).mem pa.toNat n v }, ?_⟩
    simp only [LIFTRV64Sail.ISem.archWrMem, hT, hn, Bool.false_eq_true, ite_false, Arch_Model.mem_write_value,
      Arch_Model.checked_mem_write, hm'.mmio_w, hm'.phys, Arch_Model.write_ram, ite_true]

/-- A term whose every access on `Arch_Model`'s run is in RAM and which has no literal load access or page fault ends
with neither: its loads and stores do not fault. -/
theorem exec_noLF {a0 : Arch_Model.Machine} : ∀ {Γ : List Ty} (env : Env Γ)
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (m : Arch_Model.Machine),
    t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a0 env m → noLF t = true →
    ∀ v, (t.exec archIface a0 env m).1 ≠ .trap .E_Load_Access_Fault v ∧
      (t.exec archIface a0 env m).1 ≠ .trap .E_Load_Page_Fault v
  | _, _, .ret, _, _, _, v => by simp [Stmt.exec]
  | _, env, .trap c x, _, _, hn, v => by
    simp only [noLF, Bool.and_eq_true, bne_iff_ne, ne_eq] at hn
    simp only [Stmt.exec, ne_eq, Outcome.trap.injEq, not_and]
    exact ⟨fun hc => absurd hc hn.1, fun hc => absurd hc hn.2⟩
  | _, env, .wreg r x k, m, hok, hn, v => exec_noLF env k _ hok hn v
  | _, env, .setpc x k, m, hok, hn, v => exec_noLF env k _ hok hn v
  | _, env, .wcsr c x k, m, hok, hn, v => exec_noLF env k _ hok.2 hn v
  | _, env, .ite c x y, m, hok, hn, v => by
    simp only [noLF, Bool.and_eq_true] at hn
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    simp only [Stmt.exec]
    split
    · next hc => simp only [hc, ↓reduceIte] at hok; exact exec_noLF env x m hok hn.1 v
    · next hc => simp only [hc, Bool.false_eq_true, ↓reduceIte] at hok; exact exec_noLF env y m hok hn.2 v
  | _, env, .load n x k, m, hok, hn, v => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    obtain ⟨pa, hp, hm⟩ := hok.1
    simp only [Stmt.exec, arch_rdMem hp hm]
    exact exec_noLF _ k m (hok.2 _ (arch_rdMem hp hm)) hn v
  | _, env, .store n x y k, m, hok, hn, v => by
    simp only [LIFT.ISem.Stmt.AccessOKG] at hok
    obtain ⟨m', hm'⟩ := arch_wrMem_ok hok.1 (y.eval archIface env a0)
    simp only [Stmt.exec, hm']
    exact exec_noLF _ k _ (hok.2 _ hm') hn v
  | _, env, .rdcsr c k, m, hok, hn, v => exec_noLF _ k _ hok.2 hn v
  | _, env, .wrcsr c x k, m, hok, hn, v => exec_noLF _ k _ hok.2 hn v
  | _, env, .xret k, m, hok, hn, v => exec_noLF _ k _ hok hn v
  | _, _, .illegal, _, _, _, v => by simp [Stmt.exec]
  | _, _, .wait, _, _, _, v => by simp [Stmt.exec]
  | _, _, .trapAt c x, _, _, _, v => by simp [Stmt.exec]

/-- `amoFault` changes only a load access or page fault. -/
theorem amoFault_id (i : Arch_Model.Instr) (o : Outcome Arch_Model.ExceptionType 64)
    (ho : ∀ v, o ≠ .trap .E_Load_Access_Fault v ∧ o ≠ .trap .E_Load_Page_Fault v) :
    Arch_Model.amoFault i (toResult o) = toResult o := by
  cases o with
  | trap e v =>
    cases e <;> simp only [toResult, Arch_Model.amoFault]
    · exact absurd rfl (ho v).1
    · exact absurd rfl (ho v).2
  | _ => rfl

/-- The AMO fix-up before the term is idle where translation is Bare: the `ReadWrite` translation succeeds. -/
theorem amoPre_bare (hb : XlatBare a) (i : Arch_Model.Instr) : Arch_Model.amoPre a i = none := by
  cases i <;> simp only [Arch_Model.amoPre]
  split <;> simp only [arch_xlatPA_bare hb _ .ReadWrite (by decide)]

/-! ## The composition -/

/-- **`Arch_Model` = Sail on one instruction** (route 1's RV32 `ExecRel`): Sail's `execute` returns `Arch_Model`'s
result, as Sail's, in a state related to `Arch_Model`'s machine after the instruction. -/
def ExecRel (a : Arch_Model.Machine) (s : St) (i : Arch_Model.Instr) : Prop :=
  ∃ s', LeanRV64IMAC.Functions.execute (Instr.toSail i) s = .ok (resToSail (Arch_Model.execute a i).1) s' ∧
    Rel (Arch_Model.execute a i).2 s'

/-- What the composition needs of an instruction's row (its term `t`, its fields `env`): Sail's `execute` is the term
run on Sail's state, the term's literal CSR numbers are accepted, its accesses on `Arch_Model`'s run are, and an AMO's
are in RAM with no literal load access or page fault (its fix-up after the term idle). -/
structure RowOK (a : Arch_Model.Machine) (s : St) (i : Arch_Model.Instr) {Γ : List Ty}
    (t : Stmt isemSig64 Arch_Model.ExceptionType Γ) (env : Env Γ) : Prop where
  sail : LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 t env s
  csrs : t.csrsIn csrRd64 csrWr64 = true
  acc : t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a env a
  ram : i.isAMO = true → t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a env a ∧ noLF t = true

/-- `Arch_Model.execute` on a row of `semOf`: its term run on the machine, the AMO fix-ups idle. -/
theorem arch_execute_semOf {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hx : semOf i = some x)
    (hpre : Arch_Model.amoPre a i = none)
    (hram : i.isAMO = true →
      x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) :
    Arch_Model.execute a i = archRun x.t x.env a := by
  unfold Arch_Model.execute
  rw [hx]
  dsimp only
  split
  · next hA =>
    obtain ⟨hacc, hn⟩ := hram hA
    have he := amoFault_id i (x.t.run archIface x.env a).1 (exec_noLF x.env x.t a hacc hn)
    rw [hpre]; simp only [archRun, he]
  · rfl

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

/-- The class and the physical address on the machine after a translation's fill, as on the machine before. -/
theorem XlatW_fill_eq (m : Arch_Model.Machine) (v' : BitVec 64) (ac' : Arch_Model.AccessType) (v : BitVec 64)
    (ac : Arch_Model.AccessType) : XlatW (Arch_Model.xlatFill m v' ac') v ac = XlatW m v ac := by
  apply propext
  obtain ⟨t, ht⟩ := translateAddr_frame m v' ac'
  simp only [Arch_Model.xlatFill, ht]
  constructor
  · intro hw hm
    exact WalkOK.congr (m := { m with tlb := t }) (m' := m) ⟨rfl, rfl, rfl⟩ _ _ _ (hw hm)
  · intro hw hm
    exact WalkOK.congr (m := m) (m' := { m with tlb := t }) ⟨rfl, rfl, rfl⟩ _ _ _ (hw hm)

theorem xlatPA_fill_eq (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    Arch_Model.xlatPA (Arch_Model.xlatFill m v ac) v ac = Arch_Model.xlatPA m v ac := by
  simp only [Arch_Model.xlatPA, Arch_Model.xlatFill, translateAddr_idem]

theorem memOK64_fill_eq (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) (n : Nat)
    (x : BitVec 64) : memOK64 (Arch_Model.xlatFill m v ac) n x = memOK64 m n x := by
  apply propext
  have hs := fill_same m v ac
  exact ⟨fun h => h.congr_mhc ⟨hs.1.symm, hs.2.symm, hs.3.symm⟩, fun h => h.congr_mhc hs⟩

theorem memOK64_resv (m : Arch_Model.Machine) (b : Bool) (n : Nat) (x : BitVec 64) :
    memOK64 { m with res_valid := b } n x = memOK64 m n x :=
  propext ⟨fun h => memOK64.congr_mhc (m := { m with res_valid := b }) (m' := m) ⟨rfl, rfl, rfl⟩ h,
    fun h => memOK64.congr_mhc (m := m) (m' := { m with res_valid := b }) ⟨rfl, rfl, rfl⟩ h⟩

theorem memOK64_resa (m : Arch_Model.Machine) (v : BitVec 64) (n : Nat) (x : BitVec 64) :
    memOK64 { m with res_addr := v } n x = memOK64 m n x :=
  propext ⟨fun h => memOK64.congr_mhc (m := { m with res_addr := v }) (m' := m) ⟨rfl, rfl, rfl⟩ h,
    fun h => memOK64.congr_mhc (m := m) (m' := { m with res_addr := v }) ⟨rfl, rfl, rfl⟩ h⟩

theorem XlatW_resv (m : Arch_Model.Machine) (b : Bool) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    XlatW { m with res_valid := b } v ac = XlatW m v ac :=
  propext ⟨fun hw hm => WalkOK.congr (m := { m with res_valid := b }) (m' := m) ⟨rfl, rfl, rfl⟩ _ _ _ (hw hm),
    fun hw hm => WalkOK.congr (m := m) (m' := { m with res_valid := b }) ⟨rfl, rfl, rfl⟩ _ _ _ (hw hm)⟩

theorem XlatW_resa (m : Arch_Model.Machine) (r : BitVec 64) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    XlatW { m with res_addr := r } v ac = XlatW m v ac :=
  propext ⟨fun hw hm => WalkOK.congr (m := { m with res_addr := r }) (m' := m) ⟨rfl, rfl, rfl⟩ _ _ _ (hw hm),
    fun hw hm => WalkOK.congr (m := m) (m' := { m with res_addr := r }) ⟨rfl, rfl, rfl⟩ _ _ _ (hw hm)⟩

theorem xlatPA_resv (m : Arch_Model.Machine) (b : Bool) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    Arch_Model.xlatPA { m with res_valid := b } v ac = Arch_Model.xlatPA m v ac := by
  simp only [Arch_Model.xlatPA, translateAddr_congr (m := m) (m' := { m with res_valid := b }) ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩]

theorem xlatPA_resa (m : Arch_Model.Machine) (r : BitVec 64) (v : BitVec 64) (ac : Arch_Model.AccessType) :
    Arch_Model.xlatPA { m with res_addr := r } v ac = Arch_Model.xlatPA m v ac := by
  simp only [Arch_Model.xlatPA, translateAddr_congr (m := m) (m' := { m with res_addr := r }) ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩]

/-- Where data translation is Bare, the class holds. -/
theorem XlatW_bare_eq {m : Arch_Model.Machine} (hb : XlatBare m) (v : BitVec 64) (ac : Arch_Model.AccessType)
    (hac : ac ≠ .InstructionFetch) : XlatW m v ac = True :=
  propext ⟨fun _ => trivial, fun _ => XlatW_of_bare hb v ac hac⟩

/-- The access conditions do not read the reservation. -/
theorem MemOK_resv (a : Arch_Model.Machine) (b : Bool) (x : BitVec 64) (n : Nat) :
    MemOK { a with res_valid := b } x n ↔ MemOK a x n :=
  ⟨fun h => ⟨h.pos, h.ram, h.mmio_r, h.mmio_w⟩, fun h => ⟨h.pos, h.ram, h.mmio_r, h.mmio_w⟩⟩

theorem MemOK_resa (a : Arch_Model.Machine) (v x : BitVec 64) (n : Nat) :
    MemOK { a with res_addr := v } x n ↔ MemOK a x n :=
  ⟨fun h => ⟨h.pos, h.ram, h.mmio_r, h.mmio_w⟩, fun h => ⟨h.pos, h.ram, h.mmio_r, h.mmio_w⟩⟩

theorem HtifOK_resv (a : Arch_Model.Machine) (b : Bool) (x : BitVec 64) (n : Nat) :
    HtifOK { a with res_valid := b } x n ↔ HtifOK a x n :=
  ⟨fun h => ⟨h.w4, h.clint, h.htif⟩, fun h => ⟨h.w4, h.clint, h.htif⟩⟩

theorem HtifOK_resa (a : Arch_Model.Machine) (v x : BitVec 64) (n : Nat) :
    HtifOK { a with res_addr := v } x n ↔ HtifOK a x n :=
  ⟨fun h => ⟨h.w4, h.clint, h.htif⟩, fun h => ⟨h.w4, h.clint, h.htif⟩⟩

theorem XlatBare_resv (a : Arch_Model.Machine) (b : Bool) : XlatBare { a with res_valid := b } ↔ XlatBare a := Iff.rfl

theorem XlatBare_resa (a : Arch_Model.Machine) (v : BitVec 64) : XlatBare { a with res_addr := v } ↔ XlatBare a :=
  Iff.rfl

set_option hygiene false in
/-- The access conditions left after `acc_tac`'s evaluation, from the side condition `hs`. -/
macro "acc_close" : tactic => `(tactic| first
  | exact hs
  | exact hs.1
  | exact ⟨hs.1, fun _ _ => hs.1⟩
  | exact hs.2
  | exact hs.2 _ (by assumption)
  | exact Or.inl hs.1.mem
  | exact ⟨Or.inl hs.1.mem, fun _ _ => Or.inl hs.1.mem⟩
  | exact ⟨hs.1.mem, fun _ _ => hs.1.mem⟩)

set_option hygiene false in
/-- `AccessOKG` of a row's term from the side condition `hs`: unfold the term, evaluate `AccessOKG` on `Arch_Model`'s
interface (where translation is Bare the TLB fills and the translations are the identity), and close the access
conditions with `hs`. -/
macro "acc_tac" : tactic => `(tactic| (
  try simp only [ExecSide, LoadOK, StoreOK, BitVec.zeroExtend] at hs
  isem_unfold
  simp [LIFT.ISem.Stmt.AccessOKG, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, memOKR64, memOKW64,
    wok64, csrWr64, LIFTRV64Sail.ISem.archWrCsr, LIFTRV64Sail.ISem.archWrMem, resValidCsr, resAddrCsr,
    LIFTRV64Sail.ISem.xlatRCsr, LIFTRV64Sail.ISem.xlatRWCsr, LIFTRV64Sail.ISem.resChkCsr, LIFTRV64Sail.ISem.sretCsr,
    LIFTRV64Sail.ISem.sfenceCsr, csrRd64, arch_xlatFill_bare, arch_xlatPA_bare, arch_xlat_bare, MemOK_resv, MemOK_resa,
    HtifOK_resv, HtifOK_resa, XlatBare_resv, XlatBare_resa, XlatW_fill_eq, xlatPA_fill_eq, memOK64_fill_eq,
    memOK64_resv, memOK64_resa, XlatW_resv, XlatW_resa, xlatPA_resv, xlatPA_resa, XlatW_bare_eq, hs]
  try (intros; acc_close)))

/-- A write of no byte that succeeds leaves the machine of its translation's TLB fill (SC's probe). -/
theorem wr0_fill {m s' : Arch_Model.Machine} {x : BitVec 64} {v : BitVec (8 * 0)}
    (h : LIFTRV64Sail.ISem.archWrMem m 0 x v = (none, s')) : s' = Arch_Model.xlatFill m x .Write := by
  unfold Arch_Model.xlatFill
  simp only [LIFTRV64Sail.ISem.archWrMem, beq_self_eq_true, ite_true] at h
  rcases hT : Arch_Model.translateAddr m x .Write with ⟨r, m'⟩
  rw [hT] at h
  cases r <;> simp at h
  exact h.symm

set_option hygiene false in
/-- `AccessOKG` of an SC row: the probe's fill, then the rest of the term on the filled machine. -/
macro "sc_tac" : tactic => `(tactic| (
  try simp only [ExecSide, LoadOK, StoreOK, BitVec.zeroExtend] at hs
  isem_unfold
  simp [LIFT.ISem.Stmt.AccessOKG, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, memOKR64, memOKW64,
    wok64, csrWr64, LIFTRV64Sail.ISem.archWrCsr, resValidCsr, resAddrCsr,
    LIFTRV64Sail.ISem.xlatRCsr, LIFTRV64Sail.ISem.xlatRWCsr, LIFTRV64Sail.ISem.resChkCsr, LIFTRV64Sail.ISem.sretCsr,
    LIFTRV64Sail.ISem.sfenceCsr, csrRd64, hs]
  intro _ s' hs'
  obtain rfl := wr0_fill hs'
  simp [XlatW_fill_eq, xlatPA_fill_eq, memOK64_fill_eq, memOK64_resv, memOK64_resa, XlatW_resv, XlatW_resa,
    xlatPA_resv, xlatPA_resa, hs]
  try (intros; acc_close)))

theorem MemOK_fill_eq (m : Arch_Model.Machine) (v : BitVec 64) (ac : Arch_Model.AccessType) (x : BitVec 64) (n : Nat) :
    MemOK (Arch_Model.xlatFill m v ac) x n = MemOK m x n := by
  apply propext
  have hs := fill_same m v ac
  exact ⟨fun h => h.congr_mhc ⟨hs.1.symm, hs.2.symm, hs.3.symm⟩, fun h => h.congr_mhc hs⟩

/-- What an AMO's side condition gives its term: the class of the three translations, the physical address the read's
and the write's translations give on the `ReadWrite` fill (`translateAddr_rw_fill`), and that address in RAM. -/
theorem AmoAccOK.facts {x : BitVec 64} {w : Nat} (hs : AmoAccOK a x w) : ∃ pa,
    XlatW a x .Read ∧ XlatW a x .Write ∧ XlatW a x .ReadWrite ∧
      Arch_Model.xlatPA (Arch_Model.xlatFill a x .ReadWrite) x .Read = .Ok pa ∧
      Arch_Model.xlatPA (Arch_Model.xlatFill a x .ReadWrite) x .Write = .Ok pa ∧
      memOK64 a w pa ∧ MemOK a pa w := by
  obtain ⟨hw, pa, hpa, hm⟩ := hs
  obtain ⟨hR, hW⟩ := translateAddr_rw_fill a x pa hpa
  refine ⟨pa, by rw [XlatW_rw a x .Read (by decide)]; exact hw, by rw [XlatW_rw a x .Write (by decide)]; exact hw, hw,
    by simp only [Arch_Model.xlatPA, hR], by simp only [Arch_Model.xlatPA, hW], Or.inl hm.mem, hm.mem⟩

set_option hygiene false in
/-- `AccessOKG` of an AMO row's term from its side condition `hs` (`AmoAccOK`): the `ReadWrite` fill, then the read and
the write at the physical address their translations give on the fill. -/
macro "amo_acc" : tactic => `(tactic| (
  have hF := AmoAccOK.facts hs
  obtain ⟨pa, hxr, hxw, hxrw, h1, h2, h3, h4⟩ := hF
  isem_unfold
  simp [LIFT.ISem.Stmt.AccessOKG, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, memOKR64, memOKW64,
    wok64, csrWr64, LIFTRV64Sail.ISem.archWrCsr, resValidCsr, resAddrCsr,
    LIFTRV64Sail.ISem.xlatRCsr, LIFTRV64Sail.ISem.xlatRWCsr, LIFTRV64Sail.ISem.resChkCsr, LIFTRV64Sail.ISem.sretCsr,
    LIFTRV64Sail.ISem.sfenceCsr, csrRd64, XlatW_fill_eq, memOK64_fill_eq, h1, h2, h3, hxr, hxw, hxrw]))

set_option hygiene false in
/-- `AccessOKG` of an AMO row's term with the RAM accesses alone (`memRAMR64`, `memRAMW64`), from its side
condition. -/
macro "acc_ram" : tactic => `(tactic| (
  have hF := AmoAccOK.facts hs
  obtain ⟨pa, hxr, hxw, hxrw, h1, h2, h3, h4⟩ := hF
  isem_unfold
  simp [LIFT.ISem.Stmt.AccessOKG, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, memRAMR64, memRAMW64,
    wok64, csrWr64, LIFTRV64Sail.ISem.archWrCsr, resValidCsr, resAddrCsr,
    LIFTRV64Sail.ISem.xlatRCsr, LIFTRV64Sail.ISem.xlatRWCsr, LIFTRV64Sail.ISem.resChkCsr, LIFTRV64Sail.ISem.sretCsr,
    LIFTRV64Sail.ISem.sfenceCsr, csrRd64, MemOK_fill_eq, h1, h2, h4, hxr, hxw, hxrw]))

set_option hygiene false in
/-- The AMO part of a row (`RowOK.ram`): vacuous but for the AMO rows. -/
macro "amo_tac" : tactic => `(tactic| first
  | (intro hA; simp [Arch_Model.Instr.isAMO] at hA; done)
  | (intro _; exact ⟨by acc_ram, rfl⟩))

/-! ### The CSR rows: their accesses follow their check -/

macro "acc_simp" : tactic => `(tactic| (isem_unfold; simp [LIFT.ISem.Stmt.AccessOKG, Expr.eval, Env.get_cons_here,
  Env.get_cons_there, archIface, memOKR64, memOKW64, wok64, csrWr64, resValidCsr, resAddrCsr]))

theorem acc_CSRRW (a : Arch_Model.Machine) (c : BitVec 12) (rs1 rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRW.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a (.cons c (.cons rs1 (.cons rd .nil))) a := by
  acc_simp
  try (intro hc; by_cases hz : rd = 0#5 <;> simp_all)

theorem acc_CSRRWI (a : Arch_Model.Machine) (c : BitVec 12) (imm rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRWI.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a (.cons c (.cons imm (.cons rd .nil))) a := by
  acc_simp
  try (intro hc; by_cases hz : rd = 0#5 <;> simp_all)

theorem acc_CSRRS (a : Arch_Model.Machine) (c : BitVec 12) (rs1 rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRS.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a (.cons c (.cons rs1 (.cons rd .nil))) a := by
  acc_simp
  intro hc
  by_cases hz : rs1 = 0#5
  · simp_all
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    simp_all

theorem acc_CSRRC (a : Arch_Model.Machine) (c : BitVec 12) (rs1 rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRC.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a (.cons c (.cons rs1 (.cons rd .nil))) a := by
  acc_simp
  intro hc
  by_cases hz : rs1 = 0#5
  · simp_all
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    simp_all

theorem acc_CSRRSI (a : Arch_Model.Machine) (c : BitVec 12) (imm rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRSI.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a (.cons c (.cons imm (.cons rd .nil))) a := by
  acc_simp
  intro hc
  by_cases hz : imm = 0#5
  · simp_all
  · have hz' : (imm == 0#5) = false := by simpa using hz
    simp_all

theorem acc_CSRRCI (a : Arch_Model.Machine) (c : BitVec 12) (imm rd : BitVec 5) :
    LIFTRV64Sail.ISem.sem_CSRRCI.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a (.cons c (.cons imm (.cons rd .nil))) a := by
  acc_simp
  intro hc
  by_cases hz : imm = 0#5
  · simp_all
  · have hz' : (imm == 0#5) = false := by simpa using hz
    simp_all

/-- `AccessOKG` of a CSR row (the lemmas above). -/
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
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf0 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf1_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf1 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf1 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf1_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf1 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf1 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf2_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf2 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf2 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf2_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf2 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf2 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf3_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf3 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf3 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf3_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf3 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf3 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf4_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf4 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf4 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf4_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf4 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf4 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf5_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf5 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf5 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf5_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf5 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf5 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf6_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf6 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf6 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf6_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf6 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf6 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf7_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf7 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf7 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf7_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf7 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf7 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf8_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf8 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf8 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf8_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf8 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf8 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf9_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf9 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf9 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf9_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf9 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf9 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf10_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf10 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf10 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf10_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf10 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf10 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOf11_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOf11 i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOf11 at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOf11_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOf11 i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      (i.isAMO = true →
        x.t.AccessOKG archIface memRAMR64 memRAMW64 csrRd64 csrWr64 wok64 a x.env a ∧ noLF x.t = true) := by
  unfold semOf11 at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (amo_acc; done) | (acc_tac; done) | acc_csr | (sc_tac; done), by amo_tac⟩)

theorem semOfC_sail {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hp : SailPrim s)
    (hr : ReadSide s i) (hx : semOfC i = some x) :
    LeanRV64IMAC.Functions.execute (Instr.toSail i) s = sailRun64 x.t x.env s := by
  unfold semOfC at hx
  split at hx <;> first | contradiction | (cases hx; sail_row)

theorem semOfC_row {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i)
    (hx : semOfC i = some x) :
    x.t.csrsIn csrRd64 csrWr64 = true ∧ x.t.AccessOKG archIface memOKR64 memOKW64 csrRd64 csrWr64 wok64 a x.env a ∧
      semOf i = none := by
  unfold semOfC at hx
  split at hx <;> first | contradiction | (cases hx; exact ⟨rfl, by first | (acc_tac; done) | acc_csr, rfl⟩)

/-- The compressed kinds are no AMOs. -/
theorem semOfC_notAMO {i : Arch_Model.Instr} {x : Inst isemSig64 Arch_Model.ExceptionType} (hx : semOfC i = some x) :
    i.isAMO = false := by
  cases i <;> first | rfl | (unfold LIFTRV64Sail.ISem.semOfC at hx; simp at hx)

/-! ## `Arch_Model` = Sail on every kind -/

theorem orElse_some {α : Type} {o₁ o₂ : Option α} {x : α} (h : (o₁ <|> o₂) = some x) : o₁ = some x ∨ o₂ = some x := by
  cases o₁ with
  | none => exact Or.inr h
  | some y => exact Or.inl h

/-- A row of `semOf` (the 102 base kinds): the three facts, from one of the twelve tables. -/
theorem semOf_rowOK (h : Rel a s) {i : Arch_Model.Instr}
    {x : Inst isemSig64 Arch_Model.ExceptionType} (hs : ExecSide a i) (hx : semOf i = some x) :
    RowOK a s i x.t x.env := by
  have hp := SailPrim.of_rel h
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
  rcases orElse_some hx with hx | hx
  · obtain ⟨c, ac, n⟩ := semOf10_row hs hx; exact ⟨semOf10_sail hp hr hx, c, ac, n⟩
  · obtain ⟨c, ac, n⟩ := semOf11_row hs hx; exact ⟨semOf11_sail hp hr hx, c, ac, n⟩

/-- An AMO's side condition says its `ReadWrite` translation succeeds, so its fix-up before the term is idle. -/
theorem amoPre_of_side {i : Arch_Model.Instr} (hs : ExecSide a i) : Arch_Model.amoPre a i = none := by
  cases i <;> try rfl
  obtain ⟨-, pa, hpa, -⟩ := hs
  simp only [Arch_Model.amoPre, hpa, ite_self]

/-- **`Arch_Model` = Sail per instruction, for every kind** (route 1's RV32 `exec_isem`): under `Rel`, in every
privilege, and the instruction's side condition `ExecSide` (for a load, store or AMO: a translation the bridge covers,
Bare or Sv39 with the walk in RAM, and the bytes at its physical address in RAM or HTIF's window), Sail's `execute` returns `Arch_Model`'s result in a state related to `Arch_Model`'s machine after
it. -/
theorem exec_isem64 (h : Rel a s) {i : Arch_Model.Instr} (hi : covered i) (hs : ExecSide a i) : ExecRel a s i := by
  rcases hi with hi | hi
  · obtain ⟨x, hx⟩ := Option.isSome_iff_exists.mp hi
    have hr := semOf_rowOK h hs hx
    exact execRel_of_row h hr (arch_execute_semOf hx (amoPre_of_side hs) hr.ram)
  · obtain ⟨x, hx⟩ := Option.isSome_iff_exists.mp hi
    obtain ⟨c, ac, h0⟩ := semOfC_row hs hx
    have hA : i.isAMO = false := semOfC_notAMO hx
    have hr : RowOK a s i x.t x.env :=
      ⟨semOfC_sail (SailPrim.of_rel h) (h.readSide hs) hx, c, ac, fun h1 => by rw [hA] at h1; cases h1⟩
    exact execRel_of_row h hr (by simp only [Arch_Model.execute, h0, hx] <;> rfl)

end LIFTRV64Sail.Sail_Bridge
