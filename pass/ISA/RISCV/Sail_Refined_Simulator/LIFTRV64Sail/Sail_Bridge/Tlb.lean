/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: Sail's TLB under `Rel`

`Rel` (`Rel.lean`) relates Sail's register `tlb` to `RV64_Arch_Model`'s TLB entry by entry (`tlbToSail`). This module
proves:
- the conversion is onto (`tlbOfSail`, `tlbToSail_ofSail`), so any value Sail writes to `tlb` is an `RV64_Arch_Model` TLB
  (`Rel.setTlb`: `Rel` after Sail sets its TLB, with `RV64_Arch_Model`'s machine holding that TLB);
- SFENCE.VMA's flush: Sail's `flush_TLB` (a loop over the 64 entries, emptying each one `flush_TLB_Entry` selects) is
  `RV64_Arch_Model`'s `flush_TLB` (a map over the entries) under `Rel` (`Rel.flush_TLB`), and depends on the address only
  through its bits 56..12 (`sfenceEnc` keeps them, `flush_TLB_sfence`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Csr

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

/-! ## The conversion -/

/-- Sail's TLB entry as `RV64_Arch_Model`'s. -/
def entryOfSail (e : TLB_Entry) : RV64_Arch_Model.TLB_Entry :=
  { asid := e.asid, global := e.global, vpn := e.vpn, levelMask := e.levelMask, ppn := e.ppn, pte := e.pte,
    pteAddr := match e.pteAddr with | .Physaddr p => p }

/-- Sail's TLB as `RV64_Arch_Model`'s. -/
def tlbOfSail (t : Vector (Option TLB_Entry) 64) : RV64_Arch_Model.TLB := t.map (Option.map entryOfSail)

theorem entryToSail_ofSail (e : TLB_Entry) : entryToSail (entryOfSail e) = e := by
  rcases e with ⟨asid, global, vpn, levelMask, ppn, pte, ⟨p⟩⟩
  rfl

theorem tlbToSail_ofSail (t : Vector (Option TLB_Entry) 64) : tlbToSail (tlbOfSail t) = t := by
  apply Vector.ext
  intro i hi
  simp only [tlbToSail, tlbOfSail, Vector.getElem_map, Option.map_map]
  cases t[i] with
  | none => rfl
  | some e => simp [entryToSail_ofSail]

variable {a : RV64_Arch_Model.Machine} {s : St}

/-- **`Rel` after Sail sets its TLB register**: `RV64_Arch_Model`'s machine with that TLB. -/
theorem Rel.setTlb (h : Rel a s) (t : Vector (Option TLB_Entry) 64) :
    Rel { a with tlb := tlbOfSail t } (s.setReg .tlb t) :=
  h.setReg .tlb t (by simp only [expect, tlbToSail_ofSail]) (by expect_ne) rfl rfl (h.inv.csr rfl rfl h.inv.pc0)

/-- Sail's TLB register under `Rel`. -/
theorem Rel.tlb_get (h : Rel a s) : s.regs.get? .tlb = some (tlbToSail a.tlb) := h.o .tlb _ rfl

/-! ## SFENCE.VMA's flush -/

/-- Sail's `flush_TLB_Entry` on an `RV64_Arch_Model` entry is `RV64_Arch_Model`'s. -/
theorem flush_TLB_Entry_eq (e : RV64_Arch_Model.TLB_Entry) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) :
    LeanRV64IMAC.Functions.flush_TLB_Entry (entryToSail e) asid addr = RV64_Arch_Model.flush_TLB_Entry e asid addr := by
  cases asid <;> cases addr <;>
    simp [LeanRV64IMAC.Functions.flush_TLB_Entry, RV64_Arch_Model.flush_TLB_Entry, entryToSail, sign_extend,
      Sail.BitVec.signExtend, Sail.BitVec.extractLsb, LeanRV64IMAC.Functions.pagesize_bits,
      LeanRV64IMAC.Functions.not] <;> rfl

/-- One step of Sail's flush loop, on `RV64_Arch_Model`'s TLB: entry `i` emptied when `flush_TLB_Entry` selects it. -/
def flushStep (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) (t : RV64_Arch_Model.TLB) (i : Nat) :
    RV64_Arch_Model.TLB :=
  match t[i]! with
  | some e => if RV64_Arch_Model.flush_TLB_Entry e asid addr then t.setIfInBounds i none else t
  | none => t

/-- The first `k` steps of the loop. -/
def flushUpTo (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) (t : RV64_Arch_Model.TLB) : Nat → RV64_Arch_Model.TLB
  | 0 => t
  | k + 1 => flushStep asid addr (flushUpTo asid addr t k) k

/-- The entry `flush_TLB` leaves in a slot. -/
def flushE (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) : Option RV64_Arch_Model.TLB_Entry → Option RV64_Arch_Model.TLB_Entry
  | some e => if RV64_Arch_Model.flush_TLB_Entry e asid addr then none else some e
  | none => none

theorem flushStep_get (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) (X : RV64_Arch_Model.TLB) (k j : Nat)
    (hj : j < 64) : (flushStep asid addr X k)[j] = if j = k then flushE asid addr X[j] else X[j] := by
  unfold flushStep
  split
  · rename_i e he
    split
    · rename_i hf
      rw [Vector.getElem_setIfInBounds hj]
      by_cases hjk : j = k
      · subst hjk
        rw [getElem!_pos X j hj] at he
        simp [he, flushE, hf]
      · simp [hjk, Ne.symm hjk]
    · rename_i hf
      by_cases hjk : j = k
      · subst hjk
        rw [getElem!_pos X j hj] at he
        simp [he, flushE, hf]
      · simp [hjk]
  · rename_i he
    by_cases hjk : j = k
    · subst hjk
      rw [getElem!_pos X j hj] at he
      simp [he, flushE]
    · simp [hjk]

theorem flushUpTo_get (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) (t : RV64_Arch_Model.TLB) :
    ∀ (k j : Nat) (hj : j < 64), (flushUpTo asid addr t k)[j] = if j < k then flushE asid addr t[j] else t[j]
  | 0, j, hj => by simp [flushUpTo]
  | k + 1, j, hj => by
    rw [flushUpTo, flushStep_get _ _ _ _ _ hj, flushUpTo_get asid addr t k j hj]
    by_cases hjk : j = k
    · subst hjk; simp
    · by_cases hlt : j < k
      · simp [hjk, hlt, show j < k + 1 by omega]
      · simp [hjk, hlt, show ¬ j < k + 1 by omega]

/-- After 64 steps the loop has flushed what `RV64_Arch_Model`'s `flush_TLB` flushes. -/
theorem flushUpTo_64 (a : RV64_Arch_Model.Machine) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) :
    flushUpTo asid addr a.tlb 64 = (RV64_Arch_Model.flush_TLB a asid addr).tlb := by
  apply Vector.ext
  intro j hj
  rw [flushUpTo_get _ _ _ 64 j hj, if_pos hj]
  simp only [RV64_Arch_Model.flush_TLB, Vector.getElem_map]
  cases a.tlb[j] <;> rfl

/-- Sail's TLB at an index: `RV64_Arch_Model`'s entry, converted. -/
theorem tlbToSail_get (X : RV64_Arch_Model.TLB) (k : Nat) (hk : k < 64) :
    (tlbToSail X)[(k : Int)]! = Option.map entryToSail X[k] := by
  show (tlbToSail X)[(k : Int).toNat]! = _
  rw [Int.toNat_natCast, getElem!_pos (tlbToSail X) k hk]
  simp only [tlbToSail, Vector.getElem_map]

/-- Emptying a slot commutes with the conversion. -/
theorem tlbToSail_set (X : RV64_Arch_Model.TLB) (k : Nat) :
    Sail.vectorUpdate (tlbToSail X) k none = tlbToSail (X.setIfInBounds k none) := by
  apply Vector.ext
  intro j hj
  simp only [Sail.vectorUpdate, Vector.set!_eq_setIfInBounds, tlbToSail, Vector.getElem_map,
    Vector.getElem_setIfInBounds hj]
  split <;> rfl

/-- The state of Sail's flush loop after `k` steps. -/
def flushSt (s : St) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) (t : RV64_Arch_Model.TLB) (k : Nat) : St :=
  s.setReg .tlb (tlbToSail (flushUpTo asid addr t k))

set_option hygiene false in
/-- The proof of one step of Sail's flush loop at index `k` (`hk : k < 64`), on the state `flushSt s asid addr t k`:
the TLB read from the state, the entry at `k`, and its flush or not. -/
macro "flush_body_tac" : tactic => `(tactic| (
  have hX : (flushUpTo asid addr t k)[k] = t[k] := by rw [flushUpTo_get _ _ _ k k hk]; simp
  have hr : (PreSail.readReg Register.tlb : SailM _) (flushSt s asid addr t k) =
      .ok (tlbToSail (flushUpTo asid addr t k)) (flushSt s asid addr t k) :=
    readReg_of_get (setReg_get_same _ _ _)
  simp only [EStateM.bind, Sail.readReg, hr, tlbToSail_get _ k hk, hX]
  simp only [flushSt, flushUpTo, flushStep, getElem!_pos (flushUpTo asid addr t k) k hk, hX]
  cases htk : t[k] with
  | none => rfl
  | some e =>
    simp only [Option.map, flush_TLB_Entry_eq]
    split
    · simp only [EStateM.bind, Sail.readReg, readReg_of_get (setReg_get_same _ _ _), Sail.writeReg, writeReg_eq,
        Int.toNat_natCast, tlbToSail_set, St.setReg_setReg, EStateM.pure]
    · rfl))

/-- One step of Sail's flush loop (its body at index `k`, the TLB read from the state). -/
theorem flush_body (s : St) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) (t : RV64_Arch_Model.TLB) (k : Nat)
    (hk : k < 64) :
    (EStateM.bind (PreSail.readReg Register.tlb) fun (d : RegisterType Register.tlb) =>
        match d[(k : Int)]! with
        | none => EStateM.pure (ForInStep.yield ())
        | some entry =>
          EStateM.bind
            (if LeanRV64IMAC.Functions.flush_TLB_Entry entry asid addr = true then
              EStateM.bind (PreSail.readReg Register.tlb) fun d =>
                Sail.writeReg Register.tlb (Sail.vectorUpdate d (k : Int).toNat none)
            else EStateM.pure ())
            fun x => EStateM.pure (ForInStep.yield x) : SailM (ForInStep Unit)) (flushSt s asid addr t k) =
      .ok (ForInStep.yield ()) (flushSt s asid addr t (k + 1)) := by
  flush_body_tac

/-- Sail's flush loop (an inclusive range from 0 to 63, step 1) from step `k` to its end, by induction on the steps
left. -/
theorem flush_loop (s : St) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) (t : RV64_Arch_Model.TLB)
    (g : Int → Unit → SailM (ForInStep Unit))
    (hg : ∀ k : Nat, k < 64 → g k () (flushSt s asid addr t k) = .ok (ForInStep.yield ()) (flushSt s asid addr t (k + 1)))
    (r : IntRange) (hr0 : r.start = 0) (hr1 : r.step = 1) (hr2 : r.stop = 63) :
    ∀ (n k : Nat) (i : Int) (hs : (i - r.start) % r.step = 0), i = k → k + n = 64 →
      IntRange.forIn'.loop r (fun i _ b => g i b) () i hs (flushSt s asid addr t k) =
        .ok () (flushSt s asid addr t 64)
  | 0, k, i, hs, hik, hkn => by
    have hk : k = 64 := by omega
    subst hk; subst hik
    rw [IntRange.forIn'.loop]
    have hm : ¬ (((64 : Nat) : Int) ∈ r) := by
      simp only [Membership.mem, hr0, hr1, hr2, show (1 : Int) > 0 by decide, ite_true, Int.emod_one, and_true]
      omega
    rw [dif_neg hm]
    rfl
  | n + 1, k, i, hs, hik, hkn => by
    subst hik
    rw [IntRange.forIn'.loop]
    have hm : ((k : Nat) : Int) ∈ r := by
      simp only [Membership.mem, hr0, hr1, hr2, show (1 : Int) > 0 by decide, ite_true, Int.emod_one, and_true]
      omega
    rw [dif_pos hm]
    simp only [bind, EStateM.bind, hg k (by omega)]
    exact flush_loop s asid addr t g hg r hr0 hr1 hr2 n (k + 1) _ _ (by rw [hr1]; push_cast; rfl) (by omega)

/-- Sail's flush loop over the whole range, from the TLB `t` held in `flushSt s … 0`. -/
theorem forIn_flush (s : St) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) (t : RV64_Arch_Model.TLB)
    (r : IntRange) (hr0 : r.start = 0) (hr1 : r.step = 1) (hr2 : r.stop = 63) (g : Int → Unit → SailM (ForInStep Unit))
    (hg : ∀ k : Nat, k < 64 → g k () (flushSt s asid addr t k) = .ok (ForInStep.yield ()) (flushSt s asid addr t (k + 1))) :
    forIn r () g (flushSt s asid addr t 0) = .ok () (flushSt s asid addr t 64) :=
  flush_loop s asid addr t g hg r hr0 hr1 hr2 64 0 r.start _ hr0 (by omega)

/-- **Sail's `flush_TLB` under `Rel`** (SFENCE.VMA): its loop over the 64 entries empties the ones
`flush_TLB_Entry` selects, as `RV64_Arch_Model`'s `flush_TLB` does; no failure. -/
theorem Rel.flush_TLB (h : Rel a s) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) :
    LeanRV64IMAC.Functions.flush_TLB asid addr s =
      .ok () (s.setReg .tlb (tlbToSail (RV64_Arch_Model.flush_TLB a asid addr).tlb)) := by
  have hs0 : flushSt s asid addr a.tlb 0 = s := by
    simp only [flushSt, flushUpTo]; exact St.setReg_self s .tlb _ h.tlb_get
  have hfin : flushSt s asid addr a.tlb 64 = s.setReg .tlb (tlbToSail (RV64_Arch_Model.flush_TLB a asid addr).tlb) := by
    rw [flushSt, flushUpTo_64]
  unfold LeanRV64IMAC.Functions.flush_TLB
  simp only [bind, EStateM.bind, Sail.readReg, readReg_of_get h.tlb_get, pure, EStateM.pure]
  conv => lhs; rw [← hs0]
  rw [forIn_flush s asid addr a.tlb _ ?h0 ?h1 ?h2 _ ?hg, hfin]
  case h0 => rfl
  case h1 => rfl
  case h2 => rfl
  case hg =>
    intro k hk
    exact flush_body s asid addr a.tlb k hk

/-- `Rel` after SFENCE.VMA's flush. -/
theorem Rel.flushRel (h : Rel a s) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) :
    Rel (RV64_Arch_Model.flush_TLB a asid addr) (s.setReg .tlb (tlbToSail (RV64_Arch_Model.flush_TLB a asid addr).tlb)) :=
  h.setReg .tlb _ rfl (by expect_ne) rfl rfl (h.inv.csr rfl rfl h.inv.pc0)

/-! ## SFENCE.VMA's operands in one value (`sfenceEnc`) -/

theorem sfenceAsid_enc (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) :
    LIFTRV64Sail.ISem.sfenceAsid (LIFTRV64Sail.ISem.sfenceEnc asid addr) = asid := by
  cases asid with
  | none =>
    have hb : (LIFTRV64Sail.ISem.sfenceEnc none addr).getLsbD 62 = false := by
      cases addr <;> simp only [LIFTRV64Sail.ISem.sfenceEnc, BitVec.getLsbD_setWidth, BitVec.getLsbD_append] <;> simp
    simp only [LIFTRV64Sail.ISem.sfenceAsid, hb, Bool.false_eq_true, ite_false]
  | some x =>
    have hb : (LIFTRV64Sail.ISem.sfenceEnc (some x) addr).getLsbD 62 = true := by
      cases addr <;> simp only [LIFTRV64Sail.ISem.sfenceEnc, BitVec.getLsbD_setWidth, BitVec.getLsbD_append] <;> simp
    simp only [LIFTRV64Sail.ISem.sfenceAsid, hb, ite_true, Option.some.injEq]
    apply BitVec.eq_of_getLsbD_eq
    intro i hi
    cases addr <;>
      simp only [LIFTRV64Sail.ISem.sfenceEnc, BitVec.getLsbD_extractLsb, BitVec.getLsbD_setWidth,
        BitVec.getLsbD_append] <;>
      simp [hi, show 45 + i < 64 by omega, show ¬ (45 + i < 45) by omega, show 45 + i - 45 = i by omega,
        show 45 + i < 61 by omega]

theorem sfenceAddr_enc_none (asid : Option (BitVec 16)) :
    LIFTRV64Sail.ISem.sfenceAddr (LIFTRV64Sail.ISem.sfenceEnc asid none) = none := by
  have hb : (LIFTRV64Sail.ISem.sfenceEnc asid none).getLsbD 61 = false := by
    cases asid <;> simp only [LIFTRV64Sail.ISem.sfenceEnc, BitVec.getLsbD_setWidth, BitVec.getLsbD_append] <;> simp
  simp only [LIFTRV64Sail.ISem.sfenceAddr, hb, Bool.false_eq_true, ite_false]

theorem sfenceAddr_enc_some (asid : Option (BitVec 16)) (v : BitVec 64) :
    ∃ v', LIFTRV64Sail.ISem.sfenceAddr (LIFTRV64Sail.ISem.sfenceEnc asid (some v)) = some v' ∧
      v'.extractLsb 56 12 = v.extractLsb 56 12 := by
  have hb : (LIFTRV64Sail.ISem.sfenceEnc asid (some v)).getLsbD 61 = true := by
    cases asid <;> simp only [LIFTRV64Sail.ISem.sfenceEnc, BitVec.getLsbD_setWidth, BitVec.getLsbD_append] <;> simp
  refine ⟨(((LIFTRV64Sail.ISem.sfenceEnc asid (some v)).extractLsb 44 0) ++ 0#12).zeroExtend 64, ?_, ?_⟩
  · simp only [LIFTRV64Sail.ISem.sfenceAddr, hb, ite_true]
  · apply BitVec.eq_of_getLsbD_eq
    intro i hi
    cases asid <;>
      simp only [LIFTRV64Sail.ISem.sfenceEnc, BitVec.getLsbD_extractLsb, BitVec.getLsbD_setWidth,
        BitVec.getLsbD_append] <;>
      simp [hi, show 12 + i < 64 by omega, show ¬ (12 + i < 12) by omega, show 12 + i - 12 = i by omega,
        show i < 45 by omega, show i ≤ 44 by omega, show 12 + i ≤ 56 by omega, show i < 64 by omega,
        show i < 61 by omega]

/-- `RV64_Arch_Model`'s flush selects by an address's bits 56..12 only. -/
theorem flush_TLB_Entry_addr (e : RV64_Arch_Model.TLB_Entry) (asid : Option (BitVec 16)) {v v' : BitVec 64}
    (hv : v'.extractLsb 56 12 = v.extractLsb 56 12) :
    RV64_Arch_Model.flush_TLB_Entry e asid (some v') = RV64_Arch_Model.flush_TLB_Entry e asid (some v) := by
  simp only [RV64_Arch_Model.flush_TLB_Entry, hv]

/-- `RV64_Arch_Model`'s flush with the operands read back from `sfenceEnc`. -/
theorem flush_TLB_sfence (a : RV64_Arch_Model.Machine) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) :
    RV64_Arch_Model.flush_TLB a (LIFTRV64Sail.ISem.sfenceAsid (LIFTRV64Sail.ISem.sfenceEnc asid addr))
        (LIFTRV64Sail.ISem.sfenceAddr (LIFTRV64Sail.ISem.sfenceEnc asid addr)) = RV64_Arch_Model.flush_TLB a asid addr := by
  rw [sfenceAsid_enc]
  cases addr with
  | none => rw [sfenceAddr_enc_none]
  | some v =>
    obtain ⟨v', h1, h2⟩ := sfenceAddr_enc_some asid v
    rw [h1]
    simp only [RV64_Arch_Model.flush_TLB, flush_TLB_Entry_addr _ _ h2]

/-- `SailPrim.flush` under `Rel`: SFENCE.VMA's `flush_TLB` is the state of `sfenceCsr`'s write of its operands. -/
theorem Rel.prim_flush (h : Rel a s) (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) :
    LeanRV64IMAC.Functions.flush_TLB asid addr s =
      .ok () (sailIface64.wrCsr s LIFTRV64Sail.ISem.sfenceCsr (LIFTRV64Sail.ISem.sfenceEnc asid addr)) := by
  show _ = EStateM.Result.ok () (sailWrCsr s LIFTRV64Sail.ISem.sfenceCsr (LIFTRV64Sail.ISem.sfenceEnc asid addr))
  simp only [sailWrCsr, LIFTRV64Sail.ISem.sfenceCsr, LIFTRV64Sail.ISem.resValidCsr, LIFTRV64Sail.ISem.resAddrCsr,
    LIFTRV64Sail.ISem.xlatRCsr, LIFTRV64Sail.ISem.xlatRWCsr, LIFTRV64Sail.ISem.resChkCsr, LIFTRV64Sail.ISem.sretCsr,
    BitVec.reduceBEq, Bool.false_eq_true, ite_false, ite_true, stateOf, h.flush_TLB, flush_TLB_sfence]

end LIFTRV64Sail.Sail_Bridge
