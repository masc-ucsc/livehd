/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: a step whose fetch fails (milestone M4: interrupts and fetch faults)

Every step the proofs took so far fetched a 32-bit instruction from RAM (`FetchOK`). This module proves
a step whose fetch fails: both models stop the step with `Step_Fetch_Failure` and enter the trap.

**The fetch** (`RV32_Arch_Model/Step.lean`: `fetch`; Sail's `Fetch.lean`): two 16-bit reads. A misaligned pc (bit 1
set while C is off; bit 0 is never set, `Inv.pc0`) fails with `E_Fetch_Addr_Align` at the pc. Otherwise
the half-word at the pc is read (`mem_read InstructionFetch`, 2 bytes): it fails with
`E_Fetch_Access_Fault` at the pc in a device's region (the CLINT and HTIF answer only 4- and 8-byte
accesses, so a 2-byte fetch there always faults) or where there is no device and no memory
(`FetchFaultAt`). When it is read from RAM and is not a compressed instruction, the half-word at pc + 2 is
read the same way and can fail at pc + 2. `FetchFault` names the three cases; `Rel.fetch_fault`: Sail's
`fetch` returns `RV32_Arch_Model`'s error at `RV32_Arch_Model`'s address, state unchanged.

A fetch from the ROM is not here: `RV32_Arch_Model` reads 0 where the image has no byte, Sail fails on a byte never
written (route README). `FetchFaultAt` asks that a parcel outside the devices is outside RAM and the
ROM (`within_phys_mem` false), and the `hi` case reads its low half-word from RAM.

**Sail's side** (new for `InstructionFetch`, as `Fault.lean`'s are for `Read Data`):
`Rel.clint_load_fetch`, `Rel.htif_load_fetch`, `Rel.mem_read_mmio_fetch`, `Rel.mem_read_none_fetch`.

**The step** (`StepFetchFault`: no pending interrupt, a fetch that fails): both `run_hart_active`s return
`Step_Fetch_Failure`; both `try_step`s run `handle_exception` with the address as `mtval` (slice 2's
`Rel.handle_exception`), then `tick_pc`, and do not count `minstret` (`arch_try_step_fetchFault`,
`try_step_fetchFault`); the machine after the step is `fetchFaultResult a`. It is a step `RV32_Arch_Model` and Sail
agree on (`StepFetchFault.agree`, `StepAgree`).

Sail's monad is stepped by rewriting (`sail_rw`, `Device.lean`); no proof here unfolds `bind`.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.Fault
import LIFTRV32Sail.Sail_Bridge.Trap

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-! ## The side condition -/

/-- **A 2-byte fetch parcel at `x` that faults** in both models: in a device's region (the CLINT or HTIF's
window), or where there is no device and no memory (not RAM, not the ROM). -/
def FetchFaultAt (a : RV32_Arch_Model.Machine) (x : BitVec 32) : Prop :=
  RV32_Arch_Model.within_mmio_readable a (x.zeroExtend 34) 2 = true ∨
    (RV32_Arch_Model.within_mmio_readable a (x.zeroExtend 34) 2 = false ∧ RV32_Arch_Model.within_phys_mem a.plat (x.zeroExtend 34) 2 = false)

/-- **A fetch that fails** (next to `FetchOK`), in one of three ways. -/
inductive FetchFault (a : RV32_Arch_Model.Machine) : Prop where
  /-- the pc has bit 1 set while C is off: `E_Fetch_Addr_Align` at the pc -/
  | misaligned (hal : (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) = true)
  /-- the half-word at the pc faults: `E_Fetch_Access_Fault` at the pc -/
  | lo (hal : (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) = false)
      (hf : FetchFaultAt a a.pc)
  /-- the half-word at the pc is read from RAM and is not a compressed instruction, and the half-word at
  pc + 2 faults: `E_Fetch_Access_Fault` at pc + 2 -/
  | hi (hal : (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) = false)
      (hram : ∀ k, k < 2 → inRAM a.plat (a.pc.toNat + k))
      (hm : RV32_Arch_Model.within_mmio_readable a (a.pc.zeroExtend 34) 2 = false)
      (hw : RV32_Arch_Model.isRVC (RV32_Arch_Model.readBytes a.mem 2 a.pc.toNat) = false)
      (hf : FetchFaultAt a (a.pc + 2#32))

theorem FetchFaultAt.congr {a a' : RV32_Arch_Model.Machine} {x : BitVec 32} (h : FetchFaultAt a x) (hh : a'.htif = a.htif)
    (hp : a'.plat = a.plat := by rfl) : FetchFaultAt a' x := by
  unfold FetchFaultAt RV32_Arch_Model.within_mmio_readable RV32_Arch_Model.within_htif_readable RV32_Arch_Model.within_htif_writable at h ⊢
  rw [hh, hp]; exact h

/-- `FetchFault` reads only the pc, the memory, `misa` and HTIF. -/
theorem FetchFault.congr {a a' : RV32_Arch_Model.Machine} (h : FetchFault a) (hpc : a'.pc = a.pc) (hm : a'.mem = a.mem)
    (hh : a'.htif = a.htif) (hmisa : a'.csr.misa = a.csr.misa) (hp : a'.plat = a.plat := by rfl) : FetchFault a' := by
  have hc : (RV32_Arch_Model.access a'.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a' .Ext_Zca) =
      (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) := by
    simp only [RV32_Arch_Model.currentlyEnabled, hpc, hmisa]
  cases h with
  | misaligned hal => exact .misaligned (hc ▸ hal)
  | lo hal hf => exact .lo (hc ▸ hal) (hpc ▸ hf.congr hh hp)
  | hi hal hram hmm hw hf =>
    refine .hi (hc ▸ hal) (by rw [hpc, hp]; exact hram) ?_ (by rw [hpc, hm]; exact hw) (hpc ▸ hf.congr hh hp)
    have := hmm
    unfold RV32_Arch_Model.within_mmio_readable RV32_Arch_Model.within_htif_readable RV32_Arch_Model.within_htif_writable at this ⊢
    rw [hpc, hh, hp]; exact this

/-! ## `RV32_Arch_Model`'s fetch -/

/-- `RV32_Arch_Model`'s 2-byte instruction fetch at a `FetchFaultAt` parcel: an access fault. -/
theorem arch_mem_read_fetchFault {x : BitVec 32} (hf : FetchFaultAt a x) :
    RV32_Arch_Model.mem_read a .InstructionFetch (x.zeroExtend 34) 2 = .Err .E_Fetch_Access_Fault := by
  rcases hf with hm | ⟨hm, hp⟩
  · simp only [RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hm, ite_true, RV32_Arch_Model.mmio_read]
    split
    · simp [RV32_Arch_Model.clint_load, RV32_Arch_Model.accessFault]
    · split
      · simp [RV32_Arch_Model.htif_load, RV32_Arch_Model.accessFault]
      · rfl
  · simp [RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hm, hp, RV32_Arch_Model.accessFault]

/-- `RV32_Arch_Model`'s read of the half-word at the pc from RAM. -/
theorem arch_mem_read_lo (hram : ∀ k, k < 2 → inRAM a.plat (a.pc.toNat + k))
    (hm : RV32_Arch_Model.within_mmio_readable a (a.pc.zeroExtend 34) 2 = false) :
    RV32_Arch_Model.mem_read a .InstructionFetch (a.pc.zeroExtend 34) 2 = .Ok (RV32_Arch_Model.readBytes a.mem 2 a.pc.toNat) := by
  have hz0 : (a.pc.zeroExtend 34).toNat = a.pc.toNat := by simp; omega
  have hp0 := phys_of_ram (a.pc.zeroExtend 34) 2 (by omega) (fun k hk => by rw [hz0]; exact hram k hk)
  simp only [RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hm, hp0, RV32_Arch_Model.phys_mem_read, RV32_Arch_Model.read_ram, hz0,
    Bool.false_eq_true, ite_false, ite_true]

/-- The misalignment test of both `fetch`es, with bit 0 clear (`Inv.pc0`). -/
theorem fetch_align_eq (h0 : a.pc[0] = false) :
    (RV32_Arch_Model.access a.pc 0 != 0#1 || (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca)) =
      (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) := by
  have : (RV32_Arch_Model.access a.pc 0 != 0#1) = false := by simp [RV32_Arch_Model.access, h0]
  rw [this, Bool.false_or]

/-- `RV32_Arch_Model`'s fetch at a misaligned pc. -/
theorem arch_fetch_misaligned (h0 : a.pc[0] = false)
    (hal : (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) = true) :
    RV32_Arch_Model.fetch a = .F_Error .E_Fetch_Addr_Align a.pc := by
  unfold RV32_Arch_Model.fetch; rw [fetch_align_eq h0, hal]; rfl

/-- `RV32_Arch_Model`'s fetch when the half-word at the pc faults. -/
theorem arch_fetch_lo (h0 : a.pc[0] = false)
    (hal : (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) = false) (hf : FetchFaultAt a a.pc) :
    RV32_Arch_Model.fetch a = .F_Error .E_Fetch_Access_Fault a.pc := by
  unfold RV32_Arch_Model.fetch; rw [fetch_align_eq h0, hal]
  simp only [Bool.false_eq_true, ite_false, arch_translateAddr, arch_mem_read_fetchFault hf]

/-- `RV32_Arch_Model`'s fetch when the half-word at the pc is a 32-bit instruction's from RAM and the one at pc + 2
faults. -/
theorem arch_fetch_hi (h0 : a.pc[0] = false)
    (hal : (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) = false)
    (hram : ∀ k, k < 2 → inRAM a.plat (a.pc.toNat + k)) (hm : RV32_Arch_Model.within_mmio_readable a (a.pc.zeroExtend 34) 2 = false)
    (hw : RV32_Arch_Model.isRVC (RV32_Arch_Model.readBytes a.mem 2 a.pc.toNat) = false) (hf : FetchFaultAt a (a.pc + 2#32)) :
    RV32_Arch_Model.fetch a = .F_Error .E_Fetch_Access_Fault (a.pc + 2#32) := by
  unfold RV32_Arch_Model.fetch; rw [fetch_align_eq h0, hal]
  simp only [Bool.false_eq_true, ite_false, arch_translateAddr, arch_mem_read_lo hram hm, hw,
    arch_mem_read_fetchFault hf]

/-- **`RV32_Arch_Model`'s fetch on a `FetchFault` fetch fails.** -/
theorem arch_fetch_fault (hf : FetchFault a) (h0 : a.pc[0] = false) : ∃ e v, RV32_Arch_Model.fetch a = .F_Error e v := by
  cases hf with
  | misaligned hal => exact ⟨_, _, arch_fetch_misaligned h0 hal⟩
  | lo hal hfa => exact ⟨_, _, arch_fetch_lo h0 hal hfa⟩
  | hi hal hram hm hw hfa => exact ⟨_, _, arch_fetch_hi h0 hal hram hm hw hfa⟩

/-! ## Sail's side: a 2-byte instruction fetch that faults -/

/-- Sail's CLINT load of 2 bytes for a fetch faults, state unchanged. -/
theorem Rel.clint_load_fetch (h : Rel a s) (p : BitVec 34) :
    LeanRV32IMC.Functions.clint_load (AccessType.InstructionFetch ()) (.Physaddr p) 2 s =
      .ok (Sail.Result.Err (ExceptionType.E_Fetch_Access_Fault ())) s := by
  sail_rw [LeanRV32IMC.Functions.clint_load, h.readReg .plat_clint_base _ rfl, Nat.reduceBEq, Bool.or_false,
    Bool.and_false]

/-- Sail's HTIF load of 2 bytes for a fetch faults, state unchanged. -/
theorem Rel.htif_load_fetch (h : Rel a s) (p b : BitVec 34) (hb : a.htif.tohost_base = some b) :
    LeanRV32IMC.Functions.htif_load (AccessType.InstructionFetch ()) (.Physaddr p) 2 s =
      .ok (Sail.Result.Err (ExceptionType.E_Fetch_Access_Fault ())) s := by
  have hbr := h.readReg .htif_tohost_base _ rfl
  simp only [expect, hb] at hbr
  sail_rw [LeanRV32IMC.Functions.htif_load, hbr, Nat.reduceBEq, Bool.false_and]

/-- **A 2-byte fetch in a device's region**: Sail's `mem_read` gives an access fault, state unchanged. -/
theorem Rel.mem_read_mmio_fetch (h : Rel a s) (p : BitVec 34) (hm : RV32_Arch_Model.within_mmio_readable a p 2 = true) :
    LeanRV32IMC.Functions.mem_read (AccessType.InstructionFetch ()) (.Physaddr p) 2 false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_Fetch_Access_Fault ())) s := by
  have hmr : LeanRV32IMC.Functions.mmio_read (AccessType.InstructionFetch ()) (.Physaddr p) 2 s =
      .ok (Sail.Result.Err (ExceptionType.E_Fetch_Access_Fault ())) s := by
    cases hc : RV32_Arch_Model.within_clint a.plat p 2
    · have hh : RV32_Arch_Model.within_htif_readable a p 2 = true := by
        simp only [RV32_Arch_Model.within_mmio_readable, hc, Bool.false_or, Bool.and_eq_true] at hm; exact hm.1
      obtain ⟨b, hb⟩ := htif_base_of (a := a) (p := p) (w := 2) hh
      sail_rw [LeanRV32IMC.Functions.mmio_read, h.within_clint, hc, h.within_htif_readable, hh,
        h.htif_load_fetch p b hb]
    · sail_rw [LeanRV32IMC.Functions.mmio_read, h.within_clint, hc, h.clint_load_fetch p]
  sail_rw [LeanRV32IMC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_readable, hm, hmr, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true, MemoryOpResult_add_meta, MemoryOpResult_drop_meta]

/-- **A 2-byte fetch where there is no device and no memory**: Sail's `mem_read` gives an access fault,
state unchanged. -/
theorem Rel.mem_read_none_fetch (h : Rel a s) (p : BitVec 34) (hm : RV32_Arch_Model.within_mmio_readable a p 2 = false)
    (hp : RV32_Arch_Model.within_phys_mem a.plat p 2 = false) :
    LeanRV32IMC.Functions.mem_read (AccessType.InstructionFetch ()) (.Physaddr p) 2 false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_Fetch_Access_Fault ())) s := by
  sail_rw [LeanRV32IMC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_readable, hm, h.within_phys_mem, hp, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true, MemoryOpResult_drop_meta]

/-- **A 2-byte fetch at a `FetchFaultAt` parcel**: Sail's `mem_read` gives an access fault, state unchanged. -/
theorem Rel.mem_read_fetchFault (h : Rel a s) {x : BitVec 32} (hf : FetchFaultAt a x) :
    LeanRV32IMC.Functions.mem_read (AccessType.InstructionFetch ()) (.Physaddr (x.zeroExtend 34)) 2 false false
      false s = .ok (Sail.Result.Err (ExceptionType.E_Fetch_Access_Fault ())) s := by
  rcases hf with hm | ⟨hm, hp⟩
  · exact h.mem_read_mmio_fetch _ hm
  · exact h.mem_read_none_fetch _ hm hp

/-! ## Sail's fetch = `RV32_Arch_Model`'s on a fetch that fails -/

theorem sail_access_eq (x : BitVec 32) (i : Nat) : Sail.BitVec.access x i = RV32_Arch_Model.access x i := rfl

/-- **Sail's `fetch` on a fetch that fails is `RV32_Arch_Model`'s**, under `Rel`: the same error at the same address,
state unchanged. -/
theorem Rel.fetch_fault (h : Rel a s) (hf : FetchFault a) :
    ∃ e v, RV32_Arch_Model.fetch a = .F_Error e v ∧
      LeanRV32IMC.Functions.fetch () s = .ok (FetchResult.F_Error (excToSail e, v)) s := by
  have h0 : a.pc[0] = false := by simpa using h.inv.pc0
  have hal0 := fetch_align_eq (a := a) h0
  have hz := h.cE_Zca
  have hz0 : (a.pc.zeroExtend 34).toNat = a.pc.toNat := by simp; omega
  cases hf with
  | misaligned hal =>
    refine ⟨.E_Fetch_Addr_Align, a.pc, arch_fetch_misaligned h0 hal, ?_⟩
    have hc : (Sail.BitVec.access a.pc 0 != 0#1 ||
        (Sail.BitVec.access a.pc 1 != 0#1 && LeanRV32IMC.Functions.not (RV32_Arch_Model.currentlyEnabled a .Ext_Zca))) = true := by
      simp only [sail_access_eq, LeanRV32IMC.Functions.not]; rw [hal0, hal]
    sail_rw [LeanRV32IMC.Functions.fetch, ext_fetch_check_pc, h.readReg .PC _ rfl, hz, hc]
    rfl
  | lo hal hfa =>
    refine ⟨.E_Fetch_Access_Fault, a.pc, arch_fetch_lo h0 hal hfa, ?_⟩
    have hc : (Sail.BitVec.access a.pc 0 != 0#1 ||
        (Sail.BitVec.access a.pc 1 != 0#1 && LeanRV32IMC.Functions.not (RV32_Arch_Model.currentlyEnabled a .Ext_Zca))) = false := by
      simp only [sail_access_eq, LeanRV32IMC.Functions.not]; rw [hal0, hal]
    sail_rw [LeanRV32IMC.Functions.fetch, ext_fetch_check_pc, h.readReg .PC _ rfl, hz, hc, h.translateAddr,
      h.mem_read_fetchFault hfa]
    rfl
  | hi hal hram hm hw hfa =>
    refine ⟨.E_Fetch_Access_Fault, a.pc + 2#32, arch_fetch_hi h0 hal hram hm hw hfa, ?_⟩
    have hc : (Sail.BitVec.access a.pc 0 != 0#1 ||
        (Sail.BitVec.access a.pc 1 != 0#1 && LeanRV32IMC.Functions.not (RV32_Arch_Model.currentlyEnabled a .Ext_Zca))) = false := by
      simp only [sail_access_eq, LeanRV32IMC.Functions.not]; rw [hal0, hal]
    have hp0 := phys_of_ram (a.pc.zeroExtend 34) 2 (by omega) (fun k hk => by rw [hz0]; exact hram k hk)
    have hr0 := h.mem_read (AccessType.InstructionFetch ()) (a.pc.zeroExtend 34) 2 hm hp0
      (fun k hk => by rw [hz0]; exact hram k hk)
    rw [hz0] at hr0
    have hrvc : LeanRV32IMC.Functions.isRVC (RV32_Arch_Model.readBytes a.mem 2 a.pc.toNat) = false := hw
    have hadd : Sail.BitVec.addInt a.pc 2 = a.pc + 2#32 := rfl
    sail_rw [LeanRV32IMC.Functions.fetch, ext_fetch_check_pc, h.readReg .PC _ rfl, hz, hc, h.translateAddr, hr0,
      hrvc, hadd, h.mem_read_fetchFault hfa]
    rfl

/-! ## A step whose fetch fails -/

/-- **A step whose fetch fails**: no pending interrupt, and a `FetchFault` fetch. -/
structure StepFetchFault (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fault : FetchFault a

/-- **The machine after a step whose fetch fails**: the trap of `fetch`'s error with its address as
`mtval`, entered from the machine with `minstret_increment` set (`handle_exception`), then `tick_pc`;
`minstret` is not counted. -/
def fetchFaultResult (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  match RV32_Arch_Model.fetch a with
  | .F_Error e v => RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_exception (withInc a) v e)
  | _ => a

theorem fetchFaultResult_eq {e : RV32_Arch_Model.ExceptionType} {v : BitVec 32} (hf : RV32_Arch_Model.fetch a = .F_Error e v) :
    fetchFaultResult a = RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_exception (withInc a) v e) := by
  simp only [fetchFaultResult, hf]

/-- `fetch` does not read `minstret_increment`. -/
theorem fetch_withInc : RV32_Arch_Model.fetch (withInc a) = RV32_Arch_Model.fetch a := rfl

/-- `RV32_Arch_Model`'s step on a step whose fetch fails: `handle_exception`, then `tick_pc`; no `minstret`. -/
theorem arch_try_step_fetchFault (hs : StepFetchFault a) (hinv : Inv a) :
    RV32_Arch_Model.try_step a = .stepped false (fetchFaultResult a) := by
  obtain ⟨e, v, hf⟩ := arch_fetch_fault hs.fault (by simpa using hinv.pc0)
  have hint : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hf' : RV32_Arch_Model.fetch (withInc a) = .F_Error e v := by rw [fetch_withInc]; exact hf
  rw [fetchFaultResult_eq hf]
  unfold RV32_Arch_Model.try_step RV32_Arch_Model.run_hart_active
  simp only [withInc] at hint hf'
  simp only [hint, hf']
  rfl

/-- **The step lemma for a step whose fetch fails.** Under `Rel`, Sail's `try_step` succeeds (not waiting):
its `fetch` returns `RV32_Arch_Model`'s error and address, its `handle_exception` enters the trap as `RV32_Arch_Model`'s does
(`Rel.handle_exception`), `tick_pc` moves the pc to the trap vector, and `minstret` is not counted. Its
state holds `fetchFaultResult a`, the frame kept. -/
theorem try_step_fetchFault (h : Rel a s) (hs : StepFetchFault a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (fetchFaultResult a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  obtain ⟨e, v, hf, hfs⟩ := h1.fetch_fault (hs.fault.congr rfl rfl rfl rfl)
  have hfa : RV32_Arch_Model.fetch a = .F_Error e v := by rw [← fetch_withInc]; exact hf
  have hint' : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hd := h1.dispatchInterrupt
  rw [hint'] at hd
  obtain ⟨s3, hexc, h3, hf3⟩ := h1.handle_exception v e
  have h4 := h3.tickPC (handle_exception_nextPC_even _ v e)
  rw [fetchFaultResult_eq hfa]
  refine ⟨_, ?_, h4, ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf3).trans
    (Frame.setModeled _ .PC _ (by simp))⟩
  sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl, h.should_inc_minstret,
    h1.readReg .hart_state _ rfl, run_hart_active, h1.readReg .cur_privilege _ rfl, hd, Option.map_none, hfs,
    ext_fetch_hook, bits_of_virtaddr, hexc, h3.readReg .hart_state _ rfl, LeanRV32IMC.Functions.tick_pc,
    h3.readReg .nextPC _ rfl, h4.readReg .PC _ rfl, pc_write_callback, h4.readReg .minstret_increment _ rfl,
    Bool.false_and, ext_post_step_hook]

/-- On a step whose fetch fails, the machine after the step is `fetchFaultResult`. -/
theorem stepNext_fetchFault (hs : StepFetchFault a) (hinv : Inv a) : stepNext a = fetchFaultResult a := by
  simp only [stepNext, arch_try_step_fetchFault hs hinv]

/-- **A step whose fetch fails is one the run theorems can take** (`StepAgree`). -/
theorem StepFetchFault.agree (hs : StepFetchFault a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_fetchFault hs hinv]; exact arch_try_step_fetchFault hs hinv
  sail := fun _ h n => by rw [stepNext_fetchFault hs hinv]; exact try_step_fetchFault h hs n

/-- A fetch fault leaves HTIF alone. -/
theorem fetchFaultResult_htif (hs : StepFetchFault a) (hinv : Inv a) : (fetchFaultResult a).htif = a.htif := by
  obtain ⟨e, v, hf⟩ := arch_fetch_fault hs.fault (by simpa using hinv.pc0)
  rw [fetchFaultResult_eq hf]
  simp only [RV32_Arch_Model.tick_pc, RV32_Arch_Model.handle_exception, RV32_Arch_Model.exception_handler, arch_exception_delegatee,
    RV32_Arch_Model.trap_handler, RV32_Arch_Model.set_next_pc]

end LIFTRV32Sail.Sail_Bridge
