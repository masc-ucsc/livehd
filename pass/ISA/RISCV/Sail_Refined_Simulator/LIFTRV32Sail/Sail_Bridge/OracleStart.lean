/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the oracle's own start state

`Reset.lean` proves the start for any Sail state whose registers are at their reset values
(`RegsAtReset`) and whose RAM holds a given memory at every byte. This module shows which state of
`lift_oracle` that is, and states the start for it:
- `initRegs_atReset`: the oracle's registers before the start sequence (`initRegs`: every register
  at its default) are at their reset values;
- `initMem_ram`: with the whole RAM filled (`fill` = `ramKiB` = 2,097,152 KiB, 2 GiB), every RAM
  byte of the oracle's start memory (`initMem`) is present and holds the image's byte (`imageMem`,
  the memory `RV32_Arch_Model` starts from, `Fast_Arch_Proof/Loader.lean`);
- `oracle_start_rel`: so the start sequence, run on `startState img ramKiB`, ends in a state related
  by `Rel` to `archStart img tohost`, the start of every engine (for an image whose entry is even).

The oracle as it runs by default fills only 64 KiB of RAM (`fill:64`): its start state lacks the
other RAM bytes, and `Rel` does not hold there. It is the same state on every byte it has. A run that
reads only bytes it has behaves as the run from the filled state; a run that reads another byte stops
with an error in Sail's map. That last step is tested, not proved.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.Reset
import LIFTRV32Sail.EngineSound

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFTRV32Sail.Fast_Arch_Proof (segStep segByte covers imageByte? imageMem foldl_segStep ite_t ite_f)

/-! ## The memory -/

/-- Inserting `v i` at `a + i` for `i < n`, read back at `k`. -/
theorem foldl_insert_range (a : Nat) (v : Nat → BitVec 8) (m : Std.ExtHashMap Nat (BitVec 8)) (k : Nat) :
    ∀ n, ((List.range n).foldl (fun m i => m.insert (a + i) (v i)) m).get? k =
      if a ≤ k ∧ k < a + n then some (v (k - a)) else m.get? k
  | 0 => by simp only [List.range_zero, List.foldl_nil]; rw [ite_f (by omega)]
  | n + 1 => by
    rw [List.range_succ, List.foldl_append]
    simp only [List.foldl_cons, List.foldl_nil, Std.ExtHashMap.get?_eq_getElem?, Std.ExtHashMap.getElem?_insert]
    have ih := foldl_insert_range a v m k n
    simp only [Std.ExtHashMap.get?_eq_getElem?] at ih
    by_cases hk : a + n = k
    · subst hk
      simp only [beq_self_eq_true, ite_true]
      rw [ite_t (by omega), Nat.add_sub_cancel_left]
    · have : (a + n == k) = false := by simp [hk]
      simp only [this, Bool.false_eq_true, ite_false, ih]
      by_cases hc : a ≤ k ∧ k < a + n
      · rw [ite_t hc, ite_t (by omega)]
      · rw [ite_f hc, ite_f (by omega)]

theorem segByte_ofNat (seg : HDLProof.Run.Segment) (i : Nat) :
    BitVec.ofNat 8 (if i < seg.bytes.size then seg.bytes.get! i else 0).toNat = (segByte seg i).toBitVec := by
  unfold segByte
  by_cases h : i < seg.bytes.size
  · simp only [h, ite_true, dite_true]
    rw [show seg.bytes.get! i = seg.bytes[i] from by simp [ByteArray.get!, h]; rfl]
    apply BitVec.eq_of_toNat_eq
    simp
  · simp [h]

/-- The segments' inserts, one after the other. -/
def segsInsert (l : List HDLProof.Run.Segment) (m : Std.ExtHashMap Nat (BitVec 8)) : Std.ExtHashMap Nat (BitVec 8) :=
  l.foldl (fun m seg => (List.range seg.memsz).foldl (fun m i => m.insert (seg.addr + i) (segByte seg i).toBitVec) m) m

theorem segsInsert_get (k : Nat) : ∀ (l : List HDLProof.Run.Segment) (m : Std.ExtHashMap Nat (BitVec 8)),
    (segsInsert l m).get? k = match l.foldl (segStep k) none with
      | some b => some b.toBitVec
      | none => m.get? k
  | [], m => rfl
  | seg :: l, m => by
    simp only [segsInsert, List.foldl_cons] at *
    have ih := segsInsert_get k l
      ((List.range seg.memsz).foldl (fun m i => m.insert (seg.addr + i) (segByte seg i).toBitVec) m)
    simp only [segsInsert] at ih
    rw [ih, foldl_segStep k l (segStep k none seg)]
    cases l.foldl (segStep k) none with
    | some b => rfl
    | none =>
      simp only [foldl_insert_range, segStep, covers]
      by_cases hc : seg.addr ≤ k ∧ k < seg.addr + seg.memsz <;> simp [hc]

/-- The oracle's start memory with the fill from `base`, as folds: the RAM fill, then each segment's
bytes. -/
theorem initMemAt_eq (base : Nat) (img : HDLProof.Run.Image) (F : Nat) :
    LIFTRV32Sail.Sail_Oracle.initMemAt base img F =
      segsInsert img.segments.toList ((List.range (F * 1024)).foldl (fun m i => m.insert (base + i) 0) ∅) := by
  simp only [LIFTRV32Sail.Sail_Oracle.initMemAt, Id.run, Std.Legacy.Range.forIn_eq_forIn_range', Std.Legacy.Range.size,
    Nat.sub_zero, Nat.add_sub_cancel, Nat.div_one, List.range'_eq_map_range, List.forIn_map, Nat.zero_add,
    List.forIn_pure_yield_eq_foldl, bind_pure, pure_bind, segByte_ofNat, Array.forIn_pure_yield_eq_foldl,
    List.map_id', segsInsert, ← Array.foldl_toList]
  rfl

/-- The oracle's start memory as folds: the RAM fill, then each segment's bytes. -/
theorem initMem_eq (img : HDLProof.Run.Image) (F : Nat) :
    LIFTRV32Sail.Sail_Oracle.initMem img F =
      segsInsert img.segments.toList ((List.range (F * 1024)).foldl (fun m i => m.insert (0x80000000 + i) 0) ∅) :=
  initMemAt_eq 0x80000000 img F

/-- The number of KiB of RAM in this configuration (2 GiB): `lift_oracle fill:2097152` makes every
RAM byte present. -/
def ramKiB : Nat := 2097152

/-- With the whole RAM filled, every RAM byte of the oracle's start memory is present and holds the
image's byte (`imageMem`). -/
theorem initMem_ram (img : HDLProof.Run.Image) (k : Nat) (hk : inRAM RV32_Arch_Model.Platform.lift k) :
    (LIFTRV32Sail.Sail_Oracle.initMem img ramKiB).get? k = some (imageMem img k) := by
  rw [initMem_eq, segsInsert_get, foldl_insert_range 0x80000000 (fun _ => 0)]
  have hk' := hk
  simp only [inRAM, RV32_Arch_Model.Platform.lift_ram_base, RV32_Arch_Model.Platform.lift_ram_size, RV32_Arch_Model.plat_ram_base,
    RV32_Arch_Model.plat_ram_size] at hk'
  have hk2 : k < 2 ^ 32 := by omega
  have hk3 : 0x80000000 ≤ k ∧ k < 0x80000000 + ramKiB * 1024 := by unfold ramKiB; omega
  unfold imageMem imageByte?
  rw [ite_t hk2, ← Array.foldl_toList]
  cases img.segments.toList.foldl (segStep k) none with
  | some b => rfl
  | none => rw [ite_t hk3]; rfl

/-! ## The registers -/

set_option maxRecDepth 100000 in
set_option maxHeartbeats 10000000 in
/-- **The oracle's registers** before the start sequence, with the fill from any `base`
(`initRegs`, every register at its default), are at their reset values. One lookup through
`initRegs`'s 166 inserts per register `resetVal` names. -/
theorem initRegs_atReset_at (base : Nat) (img : HDLProof.Run.Image) (F : Nat) :
    RegsAtReset (LIFTRV32Sail.Sail_Oracle.startStateAt base img F) := by
  intro r hr
  cases r <;> simp only [resetVal, ne_eq, not_true_eq_false] at hr ⊢ <;>
    simp only [LIFTRV32Sail.Sail_Oracle.startStateAt, LIFTRV32Sail.Sail_Oracle.initRegs, Std.ExtDHashMap.get?_insert, reduceCtorEq,
      beq_iff_eq, dite_false, dite_true, Std.ExtDHashMap.get?_insert_self] <;> rfl

/-- **The oracle's registers** before the start sequence (`initRegs`, every register at its
default) are at their reset values. -/
theorem initRegs_atReset (img : HDLProof.Run.Image) (F : Nat) : RegsAtReset (LIFTRV32Sail.Sail_Oracle.startState img F) :=
  initRegs_atReset_at 0x80000000 img F

/-! ## The start -/

/-- **The oracle's start, related to every engine's.** Sail's start sequence, run on the oracle's
start state with the whole RAM filled (`startState img ramKiB`), succeeds and ends in a state related
by `Rel` to `archStart img tohost`, the state every engine loads (`RV32_Arch_Model.init` on the image's
memory), when the image's entry is even. -/
theorem oracle_start_rel (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) :
    ∃ s1, LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok () s1 ∧
      Rel (archStart img tohost).1 s1 := by
  rw [archStart_image]
  obtain ⟨s1, h1, h2, -⟩ := startSeq_rel img.entry tohost (imageMem img) _ (initRegs_atReset img ramKiB)
    (fun k hk => initMem_ram img k hk) heven
  exact ⟨s1, h1, h2⟩

end LIFTRV32Sail.Sail_Bridge
