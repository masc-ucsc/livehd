/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, facts of `RV64_Arch_Model` alone: the results of a physical data access

What `RV64_Arch_Model`'s physical data accesses (`RV64_Arch_Model/Mem.lean`: RAM, the CLINT, HTIF's window, the access
fault elsewhere) can give, at every address and width, proved on `RV64_Arch_Model`'s side alone:
- a data read faults only with the load access fault (`arch_read_err`; the CLINT's `clint_load_err`, HTIF's
  `htif_load_err`);
- a data write succeeds (`Ok true`) or faults with the store/AMO access fault (`arch_write_res`; `clint_store_res`,
  `htif_store_res`);
- a data write leaves `nextPC` alone (`arch_write_npc`; `clint_store_npc`, `htif_store_npc`).
These are what Sail's reading asks of a physical access (`Sail_Bridge/Prim.lean`, `MemNT` and `WrNT`), so the bridge
covers every device access whose physical access it shows equal to Sail's (`Sail_Bridge/Mmio.lean`).

Sail-free: `.build-proj.sh` builds it (through `LIFTRV64Sail.Audit`, which gates its theorems). The names keep the
bridge's namespace.
-/
import LIFTRV64Sail.RV64_Arch_Model.Mem

namespace LIFTRV64Sail.Sail_Bridge

theorem clint_load_err {m : RV64_Arch_Model.Machine} {p : BitVec 64} {n : Nat} {e : RV64_Arch_Model.ExceptionType}
    (he : RV64_Arch_Model.clint_load m .Read p n = .Err e) : e = .E_Load_Access_Fault := by
  unfold RV64_Arch_Model.clint_load at he
  dsimp only at he
  repeat' (split at he)
  all_goals (cases he <;> rfl)

theorem htif_load_err {m : RV64_Arch_Model.Machine} {p : BitVec 64} {n : Nat} {e : RV64_Arch_Model.ExceptionType}
    (he : RV64_Arch_Model.htif_load m .Read p n = .Err e) : e = .E_Load_Access_Fault := by
  unfold RV64_Arch_Model.htif_load at he
  dsimp only at he
  repeat' (split at he)
  all_goals (cases he <;> rfl)

theorem arch_read_err (m : RV64_Arch_Model.Machine) (x : BitVec 64) (n : Nat) {e : RV64_Arch_Model.ExceptionType}
    (he : RV64_Arch_Model.mem_read m .Read x n = .Err e) : e = .E_Load_Access_Fault := by
  unfold RV64_Arch_Model.mem_read RV64_Arch_Model.checked_mem_read RV64_Arch_Model.mmio_read at he
  split at he
  · split at he
    · exact clint_load_err he
    · split at he
      · exact htif_load_err he
      · cases he; rfl
  · split at he
    · simp [RV64_Arch_Model.phys_mem_read] at he
    · cases he; rfl

theorem clint_store_res (m : RV64_Arch_Model.Machine) (p : BitVec 64) (n : Nat) (d : BitVec (8 * n)) :
    (RV64_Arch_Model.clint_store m p n d).1 = .Ok true ∨
      (RV64_Arch_Model.clint_store m p n d).1 = .Err .E_SAMO_Access_Fault := by
  unfold RV64_Arch_Model.clint_store
  dsimp only
  repeat' split
  all_goals first | exact Or.inl rfl | exact Or.inr rfl

theorem htif_store_res (m : RV64_Arch_Model.Machine) (p : BitVec 64) (n : Nat) (d : BitVec (8 * n)) :
    (RV64_Arch_Model.htif_store m p n d).1 = .Ok true ∨
      (RV64_Arch_Model.htif_store m p n d).1 = .Err .E_SAMO_Access_Fault := by
  unfold RV64_Arch_Model.htif_store
  dsimp only
  split
  · exact Or.inr rfl
  · exact Or.inl rfl

theorem arch_write_res (m : RV64_Arch_Model.Machine) (x : BitVec 64) (n : Nat) (d : BitVec (8 * n)) :
    (RV64_Arch_Model.mem_write_value m x n d).1 = .Ok true ∨
      (RV64_Arch_Model.mem_write_value m x n d).1 = .Err .E_SAMO_Access_Fault := by
  unfold RV64_Arch_Model.mem_write_value RV64_Arch_Model.checked_mem_write RV64_Arch_Model.mmio_write
  split
  · split
    · exact clint_store_res m x n d
    · split
      · exact htif_store_res m x n d
      · exact Or.inr rfl
  · split
    · exact Or.inl rfl
    · exact Or.inr rfl

theorem clint_store_npc (m : RV64_Arch_Model.Machine) (p : BitVec 64) (n : Nat) (d : BitVec (8 * n)) :
    (RV64_Arch_Model.clint_store m p n d).2.nextPC = m.nextPC := by
  unfold RV64_Arch_Model.clint_store
  dsimp only
  repeat' split
  all_goals rfl

theorem htif_store_npc (m : RV64_Arch_Model.Machine) (p : BitVec 64) (n : Nat) (d : BitVec (8 * n)) :
    (RV64_Arch_Model.htif_store m p n d).2.nextPC = m.nextPC := by
  unfold RV64_Arch_Model.htif_store
  dsimp only
  repeat' split
  all_goals rfl

theorem arch_write_npc (m : RV64_Arch_Model.Machine) (x : BitVec 64) (n : Nat) (d : BitVec (8 * n)) :
    (RV64_Arch_Model.mem_write_value m x n d).2.nextPC = m.nextPC := by
  unfold RV64_Arch_Model.mem_write_value RV64_Arch_Model.checked_mem_write RV64_Arch_Model.mmio_write
  split
  · split
    · exact clint_store_npc m x n d
    · split
      · exact htif_store_npc m x n d
      · rfl
  · split
    · rfl
    · rfl

end LIFTRV64Sail.Sail_Bridge
