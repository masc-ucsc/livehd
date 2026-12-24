/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: Sail's helpers in `RV32_Arch_Model`'s form

Where Sail and `RV32_Arch_Model` write the same value two ways, a lemma here rewrites Sail's form into
`RV32_Arch_Model`'s, so that the instruction lemmas close by `rfl`:
- Sail's `bool_to_bits` matches on the Boolean, `RV32_Arch_Model`'s is an `if`;
- Sail compares unsigned values as integers (`toNatInt`), `RV32_Arch_Model` as natural numbers;
- `currentlyEnabled` (well-founded recursion in Sail) under `Rel`, extension by extension;
- Sail's `to_bits_truncate` (a slice of a wider `ofInt`) is `RV32_Arch_Model`'s `BitVec.ofInt` (M's
  arithmetic uses it; not on the ClassI path).
-/
import LIFTRV32Sail.Sail_Bridge.Instr

set_option linter.unusedVariables false
set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

theorem bool_to_bits_eq (b : Bool) : LeanRV32IMC.Functions.bool_to_bits b = RV32_Arch_Model.bool_to_bits b := by
  cases b <;> rfl

theorem zopz0zI_u_eq {n : Nat} (x y : BitVec n) : zopz0zI_u x y = decide (x.toNat < y.toNat) := by
  simp [zopz0zI_u, Sail.BitVec.toNatInt]

theorem zopz0zKzJ_u_eq {n : Nat} (x y : BitVec n) : zopz0zKzJ_u x y = decide (x.toNat ≥ y.toNat) := by
  simp [zopz0zKzJ_u, Sail.BitVec.toNatInt]

theorem bool_bit_backwards_eq (b : BitVec 1) : bool_bit_backwards b = (b == 1#1) := by
  revert b; decide

/-- `pure` then `bind`, for actions not yet applied to a state. -/
theorem estate_pure_bind {ε σ α β : Type} (x : α) (f : α → EStateM ε σ β) : (EStateM.pure x).bind f = f x := rfl

/-- An `if` between two actions, applied to a state. -/
theorem ite_app {ε σ α : Type} (c : Prop) [Decidable c] (f g : EStateM ε σ α) (x : σ) :
    (if c then f else g) x = if c then f x else g x := by
  split <;> rfl

/-- Sail's privileges as numbers, for its derived `==`. -/
def privNat : Privilege → Nat
  | .User => 0 | .VirtualUser => 1 | .Supervisor => 2 | .VirtualSupervisor => 3 | .Machine => 4

theorem priv_beq (p q : Privilege) : (p == q) = (privNat p == privNat q) := by
  cases p <;> cases q <;> rfl

/-- `simp` with the unfoldings every bridge lemma needs: the state monad, the exception
transformer Sail's early returns use (`SailME`), lifts, `assert`, `writeReg`, Sail's `not`, and
the helpers above. Extra lemmas go in the brackets. -/
syntax "sail_simp" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| sail_simp [$args,*]) => `(tactic| simp [bind, EStateM.bind, pure, EStateM.pure,
      Sail.SailME.run, PreSail.PreSailME.run, ExceptT.run, ExceptT.bind, ExceptT.mk, ExceptT.pure,
      ExceptT.bindCont, ExceptT.lift, liftM, monadLift, MonadLift.monadLift, MonadLiftT.monadLift,
      Functor.map, EStateM.map, PreSail.assert, Sail.readReg, Sail.writeReg, writeReg_eq, LeanRV32IMC.Functions.not,
      RETIRE_SUCCESS, RV32_Arch_Model.RETIRE_SUCCESS, bool_to_bits_eq, bool_bit_backwards_eq, bit_to_bool,
      Sail.BitVec.access, RV32_Arch_Model.access, estate_pure_bind, ite_app, priv_beq, privNat, $args,*])

theorem hartSupports_Zca : hartSupports .Ext_Zca = true := by simp [hartSupports]
theorem hartSupports_C : hartSupports .Ext_C = true := by
  simp [hartSupports, LeanRV32IMC.Functions.xlen, LeanRV32IMC.Functions.not]

/-- The unfolding `simp` uses for one `currentlyEnabled` call under `Rel`. -/
macro "ce_simp" h:term : tactic => `(tactic|
  simp [currentlyEnabled, hartSupports, LeanRV32IMC.Functions.xlen, LeanRV32IMC.Functions.not,
    ($h).readReg .misa _ rfl, ($h).readReg .mstatus _ rfl, ($h).readReg .cur_privilege _ rfl,
    ($h).readReg .mseccfg _ rfl, ($h).readReg .menvcfg _ rfl, ($h).readReg .senvcfg _ rfl,
    RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, bind, EStateM.bind, pure, EStateM.pure,
    _get_Misa_C, RV32_Arch_Model._get_Misa_C, _get_Misa_M, RV32_Arch_Model._get_Misa_M, Sail.BitVec.extractLsb])

variable {a : RV32_Arch_Model.Machine} {s : St}

theorem Rel.cE_Zicsr (h : Rel a s) : currentlyEnabled .Ext_Zicsr s = EStateM.Result.ok true s := by
  ce_simp h

theorem Rel.cE_Zifencei (h : Rel a s) : currentlyEnabled .Ext_Zifencei s = EStateM.Result.ok true s := by
  ce_simp h

theorem Rel.cE_S (h : Rel a s) : currentlyEnabled .Ext_S s = EStateM.Result.ok false s := by
  ce_simp h

theorem Rel.cE_U (h : Rel a s) : currentlyEnabled .Ext_U s = EStateM.Result.ok false s := by
  ce_simp h

theorem Rel.cE_Sstc (h : Rel a s) : currentlyEnabled .Ext_Sstc s = EStateM.Result.ok false s := by
  ce_simp h

theorem Rel.cE_C (h : Rel a s) :
    currentlyEnabled .Ext_C s = EStateM.Result.ok (RV32_Arch_Model.currentlyEnabled a .Ext_C) s := by
  ce_simp h

theorem Rel.cE_Zca (h : Rel a s) :
    currentlyEnabled .Ext_Zca s = EStateM.Result.ok (RV32_Arch_Model.currentlyEnabled a .Ext_Zca) s := by
  ce_simp h

theorem Rel.cE_M (h : Rel a s) :
    currentlyEnabled .Ext_M s = EStateM.Result.ok (RV32_Arch_Model.currentlyEnabled a .Ext_M) s := by
  ce_simp h

theorem Rel.cE_Zmmul (h : Rel a s) :
    currentlyEnabled .Ext_Zmmul s = EStateM.Result.ok (RV32_Arch_Model.currentlyEnabled a .Ext_Zmmul) s := by
  ce_simp h

theorem Rel.cE_Sv32 (h : Rel a s) : currentlyEnabled .Ext_Sv32 s = EStateM.Result.ok false s := by
  ce_simp h

theorem Rel.cE_Sv39 (h : Rel a s) : currentlyEnabled .Ext_Sv39 s = EStateM.Result.ok false s := by
  ce_simp h

theorem Rel.cE_Sv48 (h : Rel a s) : currentlyEnabled .Ext_Sv48 s = EStateM.Result.ok false s := by
  ce_simp h

theorem Rel.cE_Sv57 (h : Rel a s) : currentlyEnabled .Ext_Sv57 s = EStateM.Result.ok false s := by
  ce_simp h

/-- Zicfilp is off: `currentlyEnabled` reads the privilege and `get_xLPE`'s registers, and says
false. The privilege is never a virtual one (`privToSail`). -/
theorem Rel.cE_Zicfilp (h : Rel a s) : currentlyEnabled .Ext_Zicfilp s = EStateM.Result.ok false s := by
  have hp := h.readReg .cur_privilege _ rfl
  cases hpa : a.priv <;> simp only [hpa, privToSail] at hp <;>
    simp [currentlyEnabled, get_xLPE, hartSupports, hp, h.readReg .mseccfg _ rfl, h.readReg .menvcfg _ rfl,
      h.readReg .misa _ rfl, bind, EStateM.bind, pure, EStateM.pure, LeanRV32IMC.Functions.not]

theorem Rel.virtual_memory_supported (h : Rel a s) :
    LeanRV32IMC.Functions.virtual_memory_supported () s = EStateM.Result.ok false s := by
  simp [LeanRV32IMC.Functions.virtual_memory_supported, h.cE_Sv32, h.cE_Sv39, h.cE_Sv48, h.cE_Sv57,
    bind, EStateM.bind, pure, EStateM.pure]

/-- Sail's `to_bits_truncate` (the low `l` bits of an integer, through a slice of a wider
`ofInt`) is `RV32_Arch_Model`'s `to_bits_truncate`, `BitVec.ofInt`. -/
theorem to_bits_truncate_eq (l : Nat) (n : Int) :
    (LeanRV32IMC.Functions.to_bits_truncate (l := l) n : BitVec l) = RV32_Arch_Model.to_bits_truncate l n := by
  apply BitVec.eq_of_toNat_eq
  simp only [LeanRV32IMC.Functions.to_bits_truncate, Sail.get_slice_int, RV32_Arch_Model.to_bits_truncate,
    BitVec.extractLsb'_toNat, BitVec.toNat_ofInt, Nat.shiftRight_zero]
  have hpos : ∀ k : Nat, (0 : Int) < ((2 ^ k : Nat) : Int) := fun k => by
    have := Nat.two_pow_pos k; omega
  rw [show 0 + l + 1 = l + 1 by omega]
  have hm : 0 ≤ n % ((2 ^ (l + 1) : Nat) : Int) := Int.emod_nonneg _ (by have := hpos (l + 1); omega)
  have h2 := Int.toNat_emod hm (by have := hpos l; omega : (0 : Int) ≤ ((2 ^ l : Nat) : Int))
  rw [Int.toNat_natCast] at h2
  rw [← h2, Int.emod_emod_of_dvd]
  exact ⟨2, by rw [Nat.pow_succ, Int.natCast_mul]; rfl⟩

end LIFTRV32Sail.Sail_Bridge
