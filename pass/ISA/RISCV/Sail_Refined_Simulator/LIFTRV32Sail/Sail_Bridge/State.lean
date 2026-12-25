/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: Sail's state and its two primitive effects

The bridge (milestone M2.4) proves that `RV32_Arch_Model` (`LIFTRV32Sail/RV32_Arch_Model`) and Sail's own Lean model
(`LeanRV32IMC`) compute the same thing on the base integer instructions. This module holds what
every other bridge module uses:
- `St`, Sail's state: a dependent hash map of registers, a hash map of bytes, and four fields
  that no step of this configuration reads;
- `St.setReg`, the state after Sail's `writeReg`;
- the two primitive lemmas: `readReg` returns the register's value when the map holds it, and
  `writeReg` always succeeds with `setReg`;
- `Std.ExtDHashMap` facts in the form the other modules use.

Built by lake only: it imports the Sail model.
-/
import LeanRV32IMC
import LIFTRV32Sail.RV32_Arch_Model.Step

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

/-- Sail's state in this configuration. -/
abbrev St := PreSail.SequentialState RegisterType Sail.trivialChoiceSource

/-- The state after Sail's `writeReg r v`. -/
def St.setReg (s : St) (r : Register) (v : RegisterType r) : St := { s with regs := s.regs.insert r v }

/-- The state after one byte write (lean-sail's `writeByte`). -/
def St.setByte (s : St) (a : Nat) (b : BitVec 8) : St := { s with mem := s.mem.insert a b }

/-- `readReg r` returns the value the map holds, and keeps the state. -/
theorem readReg_of_get {r : Register} {v : RegisterType r} {s : St} (h : s.regs.get? r = some v) :
    (PreSail.readReg r : SailM (RegisterType r)) s = EStateM.Result.ok v s := by
  simp [PreSail.readReg, h, bind, EStateM.bind, get, getThe, MonadStateOf.get, EStateM.get, pure,
    EStateM.pure]

/-- `writeReg r v` always succeeds, with `setReg`. -/
theorem writeReg_eq (r : Register) (v : RegisterType r) (s : St) :
    (PreSail.writeReg r v : SailM PUnit) s = EStateM.Result.ok () (s.setReg r v) := by
  simp [PreSail.writeReg, St.setReg, modify, modifyGet, MonadStateOf.modifyGet, EStateM.modifyGet]

/-- `if` on a true condition (any decision procedure). -/
theorem ite_pos' {α : Sort _} {c : Prop} [Decidable c] {a b : α} (h : c) : (if c then a else b) = a :=
  by simp [h]

/-- `if` on a false condition (any decision procedure). -/
theorem ite_neg' {α : Sort _} {c : Prop} [Decidable c] {a b : α} (h : ¬c) : (if c then a else b) = b :=
  by simp [h]

theorem setReg_get_same (s : St) (r : Register) (v : RegisterType r) :
    (s.setReg r v).regs.get? r = some v := by
  simp [St.setReg, Std.ExtDHashMap.get?_insert_self]

theorem setReg_get_ne (s : St) {r k : Register} (v : RegisterType k) (h : k ≠ r) :
    (s.setReg k v).regs.get? r = s.regs.get? r := by
  simp [St.setReg, Std.ExtDHashMap.get?_insert, h]

@[simp] theorem setReg_mem (s : St) (r : Register) (v : RegisterType r) : (s.setReg r v).mem = s.mem := rfl

@[simp] theorem setByte_regs (s : St) (a : Nat) (b : BitVec 8) : (s.setByte a b).regs = s.regs := rfl

theorem setByte_get (s : St) (a k : Nat) (b : BitVec 8) :
    (s.setByte a b).mem.get? k = if a = k then some b else s.mem.get? k := by
  simp [St.setByte, Std.ExtHashMap.getElem?_insert]

end LIFTRV32Sail.Sail_Bridge
