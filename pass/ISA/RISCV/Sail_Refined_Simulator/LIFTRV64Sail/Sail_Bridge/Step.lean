/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the step

Route 1's RV32 step lemma (`LIFTRV32Sail/Sail_Bridge/Step.lean`, `StepBase.lean`, `ClassS.lean`) at RV64, for every
result of a step at once. `Arch_Model.try_step` and Sail's `try_step n true` (with `run_hart_active`) do the same
things in the same order:
1. `minstret_increment` from the counters' inhibit bit (`Rel.should_inc_minstret`);
2. a pending interrupt (`Rel.dispatchInterrupt`), else the fetch (`Rel.fetch64`: a misaligned pc traps; else the
   parcels are translated, with their TLB fills, and read from RAM: `Rel.fetch64` gives a state related to the machine
   after the fetch), the decoder (`ext_decode_eq`, `ext_decode_compressed_eq`), `nextPC` the next
   instruction, and `execute` (`exec_isem64`, `Exec.lean`);
3. the result's handler: an interrupt's trap entry, to Machine or to Supervisor (`Rel.handle_interrupt_M`,
   `Rel.handle_interrupt_S`), a fault's (`Rel.handle_exception`, delegated or not), an ECALL's trap
   (`Rel.exception_handler_trap`; `execute` traps only with `CTL_TRAP`, from the current privilege, `execute_trap`), an
   illegal instruction's trap, nothing for a retired instruction or WFI (a nop here);
4. `tick_pc` (`nextPC` is even after every result: `execute_nextPC_even`, the trap vectors) and `minstret`.

**The class of steps** (`StepOK64`, a predicate on `Arch_Model`'s machine alone), in every privilege: Sail's
interrupt assertion holds (`IntrOK`: S enabled or no interrupt delegated); when no interrupt is pending, a fetch that is
misaligned or whose translations the bridge covers (`XlatW`: Bare, or Sv39 with the walk in RAM) and whose parcels, at
the physical addresses they give, are in RAM outside the CLINT and the HTIF window, the second parcel's translation on
the machine after the first one's TLB fill (`FetchOK`); the instruction runs on the machine after the fetch's fills; and for the instruction the step executes, its loads, LRs
and stores at a physical address a covered translation gives (Bare, or Sv39 with the walk in RAM: `LoadOK`, `StoreOK`),
in RAM outside those windows or 4 bytes in HTIF's window (an SC's too), its AMO's `ReadWrite` translation covered and
successful into RAM (`AmoAccOK`) (`MemSide`). Every result is covered: a retired instruction, a trap of any cause (a
misaligned access, an illegal instruction, ECALL, EBREAK, a misaligned jump), delegated to Supervisor or not, MRET,
SRET, SFENCE.VMA, a CSR access, WFI, an interrupt to Machine or to Supervisor, a misaligned fetch.

**The step theorem** (`Rel.try_step64`): from every Sail state related to the machine, Sail's `try_step` succeeds, not
waiting, in a state related to `Arch_Model.try_step`'s machine (`StepAgree64`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.ExecPc
import LIFTRV64Sail.Sail_Bridge.DecodeCmp
import LIFTRV64Sail.Sail_Bridge.Decode
import LIFTRV64Sail.Sail_Bridge.Clock

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

variable {a : Arch_Model.Machine} {s : St}

/-! ## The fetch -/

/-- `Arch_Model`'s fetch result as Sail's. -/
def fetchToSail : Arch_Model.FetchResult → FetchResult
  | .F_Base w => .F_Base w
  | .F_RVC h => .F_RVC h
  | .F_Error e addr => .F_Error (excToSail e, addr)

/-- The pc is misaligned for this `misa`: bit 1 set while C is off (bit 0 is clear, `Inv.pc0`). -/
def Misaligned (a : Arch_Model.Machine) : Prop :=
  (Arch_Model.access a.pc 1 != 0#1 && !Arch_Model.currentlyEnabled a .Ext_Zca) = true

/-- **The fetch's translation is Bare**: Machine mode or `satp`'s mode Bare (`MPRV` does not apply to a fetch). -/
def FetchBare (a : Arch_Model.Machine) : Prop := Arch_Model.translationMode a a.priv = .Bare

/-- **A fetch the bridge covers**: a misaligned pc (Sail and `Arch_Model` both trap before they read), or the pc's
translation covered (`XlatW`: Bare, or Sv39 with the walk in RAM) and, at the physical address it gives, the parcel in
RAM outside the CLINT and the HTIF window; when that parcel is not compressed, the same for the second parcel, on the
machine after the first translation's TLB fill. -/
def FetchOK (a : Arch_Model.Machine) : Prop :=
  Misaligned a ∨
    (XlatW a a.pc .InstructionFetch ∧
      ∀ pa, Arch_Model.xlatPA a a.pc .InstructionFetch = .Ok pa → MemOK a pa 2 ∧
        (Arch_Model.isRVC (Arch_Model.readBytes a.mem 2 pa.toNat) = false →
          XlatW a (a.pc + 2#64) .InstructionFetch ∧
          ∀ pa2, Arch_Model.xlatPA (Arch_Model.xlatFill a a.pc .InstructionFetch) (a.pc + 2#64) .InstructionFetch =
            .Ok pa2 → MemOK a pa2 2))

/-- `Arch_Model`'s fetch translation where it is Bare: the address, the machine unchanged. -/
theorem arch_xlat_fetch (hb : FetchBare a) (v : BitVec 64) :
    Arch_Model.translateAddr a v .InstructionFetch = (.Ok v, a) := by
  have e : Arch_Model.effectivePrivilege .InstructionFetch a.csr.mstatus a.priv = a.priv := by
    simp [Arch_Model.effectivePrivilege]
  simp only [Arch_Model.translateAddr, e]
  rw [show Arch_Model.translationMode a a.priv = .Bare from hb]

/-- Sail's fetch translation where `Arch_Model`'s is Bare: the address, the state unchanged. -/
theorem Rel.xlat_fetch (h : Rel a s) (hb : FetchBare a) (v : BitVec 64) :
    LeanRV64IMAC.Functions.translateAddr (.Virtaddr v) (AccessType.InstructionFetch ()) s =
      .ok (.Ok (.Physaddr v, ())) s :=
  h.translateAddr_bare _ v (by
    have e : ((AccessType.InstructionFetch () : AccessType Unit) != AccessType.InstructionFetch ()) = false := rfl
    simp only [effPrivA, e, Bool.false_and, Bool.false_eq_true, ite_false]
    exact hb)

theorem arch_mem_read_ifetch {p : BitVec 64} {n : Nat} (hm : MemOK a p n) :
    Arch_Model.mem_read a .InstructionFetch p n = .Ok (Arch_Model.readBytes a.mem n p.toNat) := by
  simp only [Arch_Model.mem_read, Arch_Model.checked_mem_read, hm.mmio_r, hm.phys, Arch_Model.phys_mem_read,
    Arch_Model.read_ram, Bool.false_eq_true, ite_false, ite_true]

theorem Rel.fetch_mis (h : Rel a s) (hal : Misaligned a) :
    LeanRV64IMAC.Functions.fetch () s = .ok (fetchToSail (Arch_Model.fetch a).1) s := by
  unfold Misaligned at hal
  have hc : (Arch_Model.access a.pc 0 != 0#1 ||
      (Arch_Model.access a.pc 1 != 0#1 && !Arch_Model.currentlyEnabled a .Ext_Zca)) = true := by
    rw [hal, Bool.or_true]
  have ha : (Arch_Model.fetch a).1 = .F_Error .E_Fetch_Addr_Align a.pc := by
    unfold Arch_Model.fetch; rw [hc]; rfl
  rw [ha]
  have hz := h.cE_Zca
  simp only [Arch_Model.access, bne_iff_ne, ne_eq, Bool.and_eq_true, Bool.not_eq_eq_eq_not, Bool.not_true,
    decide_eq_true_eq] at hal
  obtain ⟨h1, h2⟩ := hal
  have hb1 : a.pc[1] = true := by
    cases hb : a.pc[1]
    · simp [hb] at h1
    · rfl
  sail_simp64 [LeanRV64IMAC.Functions.fetch, get_config_rvfi, ext_fetch_check_pc, h.readReg .PC _ rfl, hz,
    sail_access_eq, fetchToSail, excToSail, hb1, h2]

theorem Rel.fetch_al (h : Rel a s) (hal : ¬ Misaligned a) (hw : XlatW a a.pc .InstructionFetch)
    (hw2 : ∀ pa, Arch_Model.xlatPA a a.pc .InstructionFetch = .Ok pa → MemOK a pa 2 ∧
        (Arch_Model.isRVC (Arch_Model.readBytes a.mem 2 pa.toNat) = false →
          XlatW a (a.pc + 2#64) .InstructionFetch ∧
          ∀ pa2, Arch_Model.xlatPA (Arch_Model.xlatFill a a.pc .InstructionFetch) (a.pc + 2#64) .InstructionFetch =
            .Ok pa2 → MemOK a pa2 2)) :
    ∃ s', LeanRV64IMAC.Functions.fetch () s = .ok (fetchToSail (Arch_Model.fetch a).1) s' ∧
      Rel (Arch_Model.fetch a).2 s' := by
  have hal : (Arch_Model.access a.pc 1 != 0#1 && !Arch_Model.currentlyEnabled a .Ext_Zca) = false := by
    simpa [Misaligned] using hal
  have h0 : a.pc[0] = false := by simpa using h.inv.pc0
  have hz := h.cE_Zca
  have hc : (Arch_Model.access a.pc 0 != 0#1 ||
      (Arch_Model.access a.pc 1 != 0#1 && !Arch_Model.currentlyEnabled a .Ext_Zca)) = false := by
    rw [hal, Bool.or_false]; simp [Arch_Model.access, h0]
  have hal' : (¬BitVec.ofBool a.pc[1] = 0#1 ∧ Arch_Model.currentlyEnabled a .Ext_Zca = false) = False := by
    simp only [Arch_Model.access, bne_iff_ne, ne_eq, Bool.and_eq_false_iff, Bool.not_eq_eq_eq_not, Bool.not_true] at hal
    simp only [eq_iff_iff, iff_false, not_and]
    intro h1; rcases hal with h2 | h2
    · simp at h2; exact absurd h2 h1
    · simpa using h2
  have E1 := h.translateAddr_eq .InstructionFetch a.pc hw
  obtain ⟨hfill1, hrel1⟩ := h.fill .InstructionFetch a.pc hw
  rw [hfill1] at hrel1
  simp only [accToSail] at E1
  have hs1 := fill_same a a.pc .InstructionFetch
  obtain ⟨t1, ht1⟩ := translateAddr_frame a a.pc .InstructionFetch
  have hfa : Arch_Model.fetch a =
      match Arch_Model.translateAddr a a.pc .InstructionFetch with
      | (.Err e, m) => (.F_Error e m.pc, m)
      | (.Ok ppclo, m) =>
        match Arch_Model.mem_read m .InstructionFetch ppclo 2 with
        | .Err e => (.F_Error e m.pc, m)
        | .Ok ilo =>
          if Arch_Model.isRVC ilo then (.F_RVC ilo, m)
          else
            match Arch_Model.translateAddr m (m.pc + 2#64) .InstructionFetch with
            | (.Err e, m') => (.F_Error e (m.pc + 2#64), m')
            | (.Ok ppchi, m') =>
              match Arch_Model.mem_read m' .InstructionFetch ppchi 2 with
              | .Err e => (.F_Error e (m.pc + 2#64), m')
              | .Ok ihi => (.F_Base (ihi ++ ilo), m') := by
    unfold Arch_Model.fetch
    simp only [hc, Bool.false_eq_true, ite_false]
    try rfl
  rw [hfa]
  have hxp : Arch_Model.xlatPA a a.pc .InstructionFetch = (Arch_Model.translateAddr a a.pc .InstructionFetch).1 := rfl
  have hxf : Arch_Model.xlatFill a a.pc .InstructionFetch = (Arch_Model.translateAddr a a.pc .InstructionFetch).2 := rfl
  rw [hxp, hxf] at hw2
  have hwf : ∀ v, XlatW a v .InstructionFetch → XlatW (Arch_Model.translateAddr a a.pc .InstructionFetch).2 v
      .InstructionFetch := fun v hv => hv.fill a.pc .InstructionFetch
  generalize Arch_Model.translateAddr a a.pc .InstructionFetch = X1 at E1 hrel1 hs1 ht1 hw2 hwf
  obtain ⟨r1, m1⟩ := X1
  simp only at ht1 hrel1 hs1 hw2 hwf E1
  have hpc : m1.pc = a.pc := by rw [ht1]
  have hpc1 := hrel1.readReg .PC _ rfl
  simp only [expect, hpc] at hpc1
  cases r1 with
  | Err e =>
    simp only [hpc]
    refine ⟨_, ?_, hrel1⟩
    sail_simp64 [LeanRV64IMAC.Functions.fetch, get_config_rvfi, ext_fetch_check_pc, h.readReg .PC _ rfl, hz,
      sail_access_eq, fetchToSail, h0, hal', E1, xaToSail, hpc1]
  | Ok pa =>
    obtain ⟨hm, hrest⟩ := hw2 pa rfl
    have hm1 := hm.congr_mhc hs1
    have hr0 := hrel1.mem_read (AccessType.InstructionFetch ()) pa 2 hm1.mmio_r hm1.phys hm1.ram
    rw [hs1.mem] at hr0
    simp only [arch_mem_read_ifetch hm1, hs1.mem, hpc]
    cases hrvc : Arch_Model.isRVC (Arch_Model.readBytes a.mem 2 pa.toNat)
    · obtain ⟨hW, hm2⟩ := hrest hrvc
      have hW' := hwf _ hW
      have E2 := hrel1.translateAddr_eq .InstructionFetch (a.pc + 2#64) hW'
      obtain ⟨hfill2, hrel2⟩ := hrel1.fill .InstructionFetch (a.pc + 2#64) hW'
      rw [hfill2] at hrel2
      simp only [accToSail] at E2
      have hs2 := fill_same m1 (a.pc + 2#64) .InstructionFetch
      have hrvc' : LeanRV64IMAC.Functions.isRVC (Arch_Model.readBytes a.mem 2 pa.toNat) = false := hrvc
      simp only [Bool.false_eq_true, ite_false]
      have hm2t : ∀ pa2, (Arch_Model.translateAddr m1 (a.pc + 2#64) .InstructionFetch).1 = .Ok pa2 →
          MemOK a pa2 2 := hm2
      generalize Arch_Model.translateAddr m1 (a.pc + 2#64) .InstructionFetch = X2 at E2 hrel2 hs2 hm2t
      obtain ⟨r2, m2⟩ := X2
      simp only at hrel2 hs2 E2 hm2t
      cases r2 with
      | Err e =>
        refine ⟨_, ?_, hrel2⟩
        sail_simp64 [LeanRV64IMAC.Functions.fetch, get_config_rvfi, ext_fetch_check_pc, h.readReg .PC _ rfl, hz,
          sail_access_eq, fetchToSail, h0, hal', E1, xaToSail, hpc1, hr0, hrvc', Sail.BitVec.addInt, E2]
      | Ok pa2 =>
        have hm2' := ((hm2t pa2 rfl).congr_mhc hs1).congr_mhc hs2
        have hr2 := hrel2.mem_read (AccessType.InstructionFetch ()) pa2 2 hm2'.mmio_r hm2'.phys hm2'.ram
        rw [hs2.mem, hs1.mem] at hr2
        simp only [arch_mem_read_ifetch hm2', hs2.mem, hs1.mem]
        refine ⟨_, ?_, hrel2⟩
        sail_simp64 [LeanRV64IMAC.Functions.fetch, get_config_rvfi, ext_fetch_check_pc, h.readReg .PC _ rfl, hz,
          sail_access_eq, fetchToSail, h0, hal', E1, xaToSail, hpc1, hr0, hrvc', Sail.BitVec.addInt, E2, hr2]
    · have hrvc' : LeanRV64IMAC.Functions.isRVC (Arch_Model.readBytes a.mem 2 pa.toNat) = true := hrvc
      simp only [ite_true]
      refine ⟨_, ?_, hrel1⟩
      sail_simp64 [LeanRV64IMAC.Functions.fetch, get_config_rvfi, ext_fetch_check_pc, h.readReg .PC _ rfl, hz,
        sail_access_eq, fetchToSail, h0, hal', E1, xaToSail, hpc1, hr0, hrvc']

/-- **Sail's fetch is `Arch_Model`'s, under `Rel`**, on a fetch the bridge covers, in every privilege and translation
mode the bridge covers: the result, and a state related to `Arch_Model`'s machine after the fetch (its TLB fills). -/
theorem Rel.fetch64 (h : Rel a s) (hf : FetchOK a) :
    ∃ s', LeanRV64IMAC.Functions.fetch () s = .ok (fetchToSail (Arch_Model.fetch a).1) s' ∧
      Rel (Arch_Model.fetch a).2 s' := by
  by_cases hal : Misaligned a
  · have ha : (Arch_Model.fetch a).2 = a := by
      unfold Arch_Model.fetch
      have hc : (Arch_Model.access a.pc 0 != 0#1 ||
          (Arch_Model.access a.pc 1 != 0#1 && !Arch_Model.currentlyEnabled a .Ext_Zca)) = true := by
        simp only [Misaligned] at hal; rw [hal, Bool.or_true]
      rw [hc]; rfl
    exact ⟨s, h.fetch_mis hal, by rw [ha]; exact h⟩
  · rcases hf with hf | ⟨hw, hw2⟩
    · exact absurd hf hal
    · exact h.fetch_al hal hw hw2

theorem low_of_append (ihi ilo : BitVec 16) (hr : ¬ Arch_Model.isRVC ilo = true) :
    (ihi ++ ilo).extractLsb 1 0 = 0b11#2 := by
  simp only [Arch_Model.isRVC, Bool.not_eq_true', Bool.not_eq_eq_eq_not, Bool.not_true, beq_eq_false_iff_ne, ne_eq,
    Decidable.not_not, beq_iff_eq] at hr
  rw [← hr]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_extractLsb, BitVec.getLsbD_append]
  have h16 : i < 16 := by omega
  simp [h16]

/-- A 32-bit instruction's low two bits are 0b11: the fetch returns a word only when its low parcel is not
compressed. -/
theorem fetch_base_low {w : BitVec 32} (hf : (Arch_Model.fetch a).1 = .F_Base w) : w.extractLsb 1 0 = 0b11#2 := by
  unfold Arch_Model.fetch at hf
  split at hf
  · simp at hf
  · rcases h1 : Arch_Model.translateAddr a a.pc .InstructionFetch with ⟨r1, m1⟩
    rw [h1] at hf
    cases r1 with
    | Err e => simp at hf
    | Ok p1 =>
      simp only at hf
      cases h2 : Arch_Model.mem_read m1 .InstructionFetch p1 2 with
      | Err e => rw [h2] at hf; simp at hf
      | Ok ilo =>
        rw [h2] at hf
        simp only at hf
        by_cases hr : Arch_Model.isRVC ilo = true
        · rw [ite_eq_left hr] at hf; simp at hf
        · rw [ite_eq_right hr] at hf
          rcases h3 : Arch_Model.translateAddr m1 (m1.pc + 2#64) .InstructionFetch with ⟨r2, m2⟩
          rw [h3] at hf
          cases r2 with
          | Err e => simp at hf
          | Ok p2 =>
            simp only at hf
            cases h4 : Arch_Model.mem_read m2 .InstructionFetch p2 2 with
            | Err e => rw [h4] at hf; simp at hf
            | Ok ihi =>
              rw [h4] at hf
              simp only [Arch_Model.FetchResult.F_Base.injEq] at hf
              subst hf
              exact low_of_append _ _ hr

/-! ## The landing pad: Zicfilp is off -/

theorem Rel.lpad (h : Rel a s) : is_landing_pad_expected () s = .ok false s := by
  csr_rw [is_landing_pad_expected, h.readReg .elp _ rfl, landing_pad_bits_backwards]
  rfl

/-! ## The instruction a step executes, and the class -/

/-- The instruction a step from `a` executes, if it executes one: no interrupt pending, the fetch returns a parcel or
a word, and (for a parcel) C is on. -/
def instrOf (a : Arch_Model.Machine) : Option Arch_Model.Instr :=
  match Arch_Model.dispatchInterrupt a a.priv with
  | some _ => none
  | none =>
    match Arch_Model.fetch a with
    | (.F_Error _ _, _) => none
    | (.F_RVC h, m) => if Arch_Model.currentlyEnabled m .Ext_Zca then some (Arch_Model.ext_decode_compressed h) else none
    | (.F_Base w, m) => some (Arch_Model.ext_decode m w)

/-- The memory part of the side condition (`ExecSide` without the jump targets, which hold of every decoded
instruction from an even pc): loads and stores at the physical address a covered translation gives, in RAM outside the
windows or 4 bytes in HTIF's window; an AMO's `ReadWrite` translation covered and successful, into RAM. -/
def MemSide (a : Arch_Model.Machine) : Arch_Model.Instr → Prop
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

/-- **The class of steps** (a predicate on `Arch_Model`'s machine alone), in every privilege: Sail's interrupt
assertion holds (`IntrOK`); when no interrupt is pending, a fetch the bridge covers; and the memory side condition of
the instruction the step executes. -/
structure StepOK64 (a : Arch_Model.Machine) : Prop where
  intr : IntrOK a
  fetch : Arch_Model.dispatchInterrupt a a.priv = none → FetchOK a
  mem : ∀ i, instrOf a = some i → MemSide (Arch_Model.fetch a).2 i

/-- An interrupt delegated to Supervisor is taken from User or Supervisor mode with S enabled (under `IntrOK`: with
`mideleg` 0 nothing is delegated). -/
theorem arch_dispatch_super (hi : IntrOK a) {p : LIFTRV.Priv} {i : Arch_Model.InterruptType}
    (hd : Arch_Model.dispatchInterrupt a p = some (i, .supervisor)) :
    p ≠ .machine ∧ Arch_Model.currentlyEnabled a .Ext_S = true := by
  refine ⟨arch_dispatchInterrupt_super hd, ?_⟩
  rcases hi with hS | h0
  · exact hS
  · exfalso
    unfold Arch_Model.dispatchInterrupt Arch_Model.getPendingSet at hd
    simp only [h0, BitVec.and_zero, bne_self_eq_false, Bool.and_false, Bool.false_eq_true, ite_false] at hd
    split at hd
    · exact absurd hd (by simp)
    · rename_i ip q' he
      split at he
      · simp only [Option.some.injEq, Prod.mk.injEq] at he
        obtain ⟨-, rfl⟩ := he
        split at hd <;> simp at hd
      · exact absurd he (by simp)

theorem MemOK.npc {m : Arch_Model.Machine} {x : BitVec 64} {w : Nat} (hm : MemOK m x w) (v : BitVec 64) :
    MemOK (Arch_Model.set_next_pc m v) x w := ⟨hm.pos, hm.ram, hm.mmio_r, hm.mmio_w⟩

theorem AmoArch.npc {m : Arch_Model.Machine} {x : BitVec 64} {w : Nat} (hm : AmoArch m x w) (v : BitVec 64) :
    AmoArch (Arch_Model.set_next_pc m v) x w := ⟨hm.mem.npc v, hm.lo, hm.hi, hm.al⟩

theorem HtifOK.congr {m m' : Arch_Model.Machine} {x : BitVec 64} {n : Nat} (hm : HtifOK m x n)
    (hh : m'.htif = m.htif) : HtifOK m' x n := by
  refine ⟨hm.w4, hm.clint, ?_⟩
  have := hm.htif
  unfold Arch_Model.within_htif_writable at this ⊢
  rw [hh]; exact this

theorem memOK64.npc {m : Arch_Model.Machine} {x : BitVec 64} {n : Nat} (hm : memOK64 m n x) (v : BitVec 64) :
    memOK64 (Arch_Model.set_next_pc m v) n x := by
  rcases hm with hm | hm
  · exact Or.inl (hm.npc v)
  · exact Or.inr (hm.congr rfl)

/-- The class of a data access on a machine with the same memory, HTIF, CSRs, privilege and TLB. -/
theorem XlatW.congrX {m m' : Arch_Model.Machine} (h : SameX m m') {x : BitVec 64} {ac : Arch_Model.AccessType}
    (hw : XlatW m x ac) : XlatW m' x ac := by
  intro hm
  have htm : ∀ q, Arch_Model.translationMode m' q = Arch_Model.translationMode m q := by
    intro q; simp only [Arch_Model.translationMode, h.mhc.csr]
  rw [htm, h.mhc.csr, h.priv] at hm
  have := WalkOK.congr h.mhc _ _ _ (hw hm)
  rw [h.mhc.csr]; exact this

theorem xlatPA_congrX {m m' : Arch_Model.Machine} (h : SameX m m') (x : BitVec 64) (ac : Arch_Model.AccessType) :
    Arch_Model.xlatPA m' x ac = Arch_Model.xlatPA m x ac := by
  simp only [Arch_Model.xlatPA, translateAddr_congr h]

theorem LoadOK.congrX {m m' : Arch_Model.Machine} (h : SameX m m') {x : BitVec 64} {w : Nat} (hm : LoadOK m x w) :
    LoadOK m' x w :=
  ⟨hm.1.congrX h, fun pa hp => (hm.2 pa (by rw [← xlatPA_congrX h]; exact hp)).congr_mhc h.mhc⟩

theorem StoreOK.congrX {m m' : Arch_Model.Machine} (h : SameX m m') {x : BitVec 64} {w : Nat} (hm : StoreOK m x w) :
    StoreOK m' x w :=
  ⟨hm.1.congrX h, fun pa hp => (hm.2 pa (by rw [← xlatPA_congrX h]; exact hp)).congr_mhc h.mhc⟩

theorem AmoAccOK.congrX {m m' : Arch_Model.Machine} (h : SameX m m') {x : BitVec 64} {w : Nat} (hm : AmoAccOK m x w) :
    AmoAccOK m' x w := by
  obtain ⟨hw, pa, hpa, ham⟩ := hm
  exact ⟨hw.congrX h, pa, by rw [xlatPA_congrX h]; exact hpa, ⟨ham.mem.congr_mhc h.mhc, ham.lo, ham.hi, ham.al⟩⟩

theorem MemSide.npc {m : Arch_Model.Machine} {i : Arch_Model.Instr} (hm : MemSide m i) (v : BitVec 64) :
    MemSide (Arch_Model.set_next_pc m v) i := by
  have hx : SameX m (Arch_Model.set_next_pc m v) := ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩
  cases i
  all_goals (try (exact True.intro))
  all_goals first | exact hm.congrX hx | exact AmoAccOK.congrX hx hm

theorem sext_even {n : Nat} (v : Nat) (x : BitVec n) (hx : x.getLsbD 0 = false) (hn : 0 < n) :
    (x.signExtend v).getLsbD 0 = false := by
  rw [BitVec.getLsbD_signExtend]
  by_cases hv : 0 < v
  · simpa [hn, hv] using hx
  · simp [hv]

theorem signExtend_even {n : Nat} (x : BitVec n) (hx : x.getLsbD 0 = false) (hn : 0 < n) :
    (x.signExtend 64).getLsbD 0 = false := sext_even 64 x hx hn

/-- A compressed jump's or branch's offset (`imm ++ 0`, widened) is even. -/
theorem c_off_even {n : Nat} (k : Nat) (imm : BitVec n) (hk : 0 < k) :
    ((BitVec.signExtend k (imm ++ 0#1)).signExtend 64).getLsbD 0 = false :=
  sext_even 64 _ (sext_even k _ (append_zero_lsb imm) (by omega)) hk

/-- The side condition of a decoded instruction on the machine it executes on: its memory part from the class, its
jump targets even since the pc is and a decoded offset is. -/
theorem side_of_mem {m : Arch_Model.Machine} {i : Arch_Model.Instr} (hm : MemSide m i) (hpc : m.pc.getLsbD 0 = false)
    (ho : offsetEven i) : ExecSide m i := by
  cases i
  all_goals (try (exact True.intro))
  all_goals (try (exact hm))
  case JAL imm rd => exact add_bit0_64 _ _ hpc (signExtend_even imm ho (by omega))
  case BTYPE imm _ _ _ => exact add_bit0_64 _ _ hpc (signExtend_even imm ho (by omega))
  case C_J imm => exact add_bit0_64 _ _ hpc (c_off_even 21 imm (by omega))
  case C_BEQZ imm _ => exact add_bit0_64 _ _ hpc (c_off_even 13 imm (by omega))
  case C_BNEZ imm _ => exact add_bit0_64 _ _ hpc (c_off_even 13 imm (by omega))

end LIFTRV64Sail.Sail_Bridge
