/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: the decoder's path facts

`decode_spec`: the `DI` that `fastDecode` gives satisfies `DSpec`, the opcode and funct fields of
its path and its operands as fields of the word. `fastDecode` is restated as one small function per
opcode group (equal by `rfl`), so that each case split stays small.
-/
import LIFTRV32Sail.Fast_Arch_Proof.Map
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine

/-- What `fastDecode` knows about the word when it gives a `DI`: the opcode and funct fields, and
the operands as the word's fields. -/
def DSpec (w : UInt32) (mOn : Bool) : DI → Prop
  | .lui rd imm => opOf w = 0x37 ∧ rd = rdR w ∧ imm = w &&& 0xFFFFF000
  | .auipc rd imm => opOf w = 0x17 ∧ rd = rdR w ∧ imm = w &&& 0xFFFFF000
  | .jal rd imm => opOf w = 0x6f ∧ rd = rdR w ∧ imm = immJ w
  | .jalr rd rs1 imm => opOf w = 0x67 ∧ f3Of w = 0 ∧ rd = rdR w ∧ rs1 = rs1R w ∧ imm = immI w
  | .beq a b imm => opOf w = 0x63 ∧ f3Of w = 0 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immB w
  | .bne a b imm => opOf w = 0x63 ∧ f3Of w = 1 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immB w
  | .blt a b imm => opOf w = 0x63 ∧ f3Of w = 4 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immB w
  | .bge a b imm => opOf w = 0x63 ∧ f3Of w = 5 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immB w
  | .bltu a b imm => opOf w = 0x63 ∧ f3Of w = 6 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immB w
  | .bgeu a b imm => opOf w = 0x63 ∧ f3Of w = 7 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immB w
  | .lb rd a imm => opOf w = 0x03 ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .lh rd a imm => opOf w = 0x03 ∧ f3Of w = 1 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .lw rd a imm => opOf w = 0x03 ∧ f3Of w = 2 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .lbu rd a imm => opOf w = 0x03 ∧ f3Of w = 4 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .lhu rd a imm => opOf w = 0x03 ∧ f3Of w = 5 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .sb a b imm => opOf w = 0x23 ∧ f3Of w = 0 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immS w
  | .sh a b imm => opOf w = 0x23 ∧ f3Of w = 1 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immS w
  | .sw a b imm => opOf w = 0x23 ∧ f3Of w = 2 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immS w
  | .addi rd a imm => opOf w = 0x13 ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .slti rd a imm => opOf w = 0x13 ∧ f3Of w = 2 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .sltiu rd a imm => opOf w = 0x13 ∧ f3Of w = 3 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .xori rd a imm => opOf w = 0x13 ∧ f3Of w = 4 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .ori rd a imm => opOf w = 0x13 ∧ f3Of w = 6 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .andi rd a imm => opOf w = 0x13 ∧ f3Of w = 7 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .slli rd a sh => opOf w = 0x13 ∧ f3Of w = 1 ∧ f7Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ sh = rs2Of w
  | .srli rd a sh => opOf w = 0x13 ∧ f3Of w = 5 ∧ f7Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ sh = rs2Of w
  | .srai rd a sh => opOf w = 0x13 ∧ f3Of w = 5 ∧ f7Of w = 0x20 ∧ rd = rdR w ∧ a = rs1R w ∧ sh = rs2Of w
  | .add rd a b => opOf w = 0x33 ∧ f7Of w = 0 ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .sll rd a b => opOf w = 0x33 ∧ f7Of w = 0 ∧ f3Of w = 1 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .slt rd a b => opOf w = 0x33 ∧ f7Of w = 0 ∧ f3Of w = 2 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .sltu rd a b => opOf w = 0x33 ∧ f7Of w = 0 ∧ f3Of w = 3 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .xor rd a b => opOf w = 0x33 ∧ f7Of w = 0 ∧ f3Of w = 4 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .srl rd a b => opOf w = 0x33 ∧ f7Of w = 0 ∧ f3Of w = 5 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .or rd a b => opOf w = 0x33 ∧ f7Of w = 0 ∧ f3Of w = 6 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .and rd a b => opOf w = 0x33 ∧ f7Of w = 0 ∧ f3Of w = 7 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .sub rd a b => opOf w = 0x33 ∧ f7Of w = 0x20 ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .sra rd a b => opOf w = 0x33 ∧ f7Of w = 0x20 ∧ f3Of w = 5 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .mul rd a b => opOf w = 0x33 ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .mulh rd a b => opOf w = 0x33 ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 1 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .mulhsu rd a b => opOf w = 0x33 ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 2 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .mulhu rd a b => opOf w = 0x33 ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 3 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .div rd a b => opOf w = 0x33 ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 4 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .divu rd a b => opOf w = 0x33 ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 5 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .rem rd a b => opOf w = 0x33 ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 6 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .remu rd a b => opOf w = 0x33 ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 7 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .fence => w &&& 0xF00FFFFF = 0x0000000F
  | .slow => True

theorem f3Of_lt (w : UInt32) : (f3Of w).toNat < 8 := by
  unfold f3Of; rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)

theorem u32_ne (a b : UInt32) (h : (a == b) = false) : a.toNat ≠ b.toNat := by
  intro e; have := UInt32.toNat_inj.mp e; subst this; simp at h

theorem u32_eq (a b : UInt32) (h : (a == b) = true) : a = b := by simpa using h

/-! The decoder in pieces, one per opcode group (`fastDecode` is their composition, by `rfl`). -/

def decOpImm (w : UInt32) : DI :=
  if f3Of w == 0 then .addi (rdR w) (rs1R w) (immI w)
  else if f3Of w == 2 then .slti (rdR w) (rs1R w) (immI w)
  else if f3Of w == 3 then .sltiu (rdR w) (rs1R w) (immI w)
  else if f3Of w == 4 then .xori (rdR w) (rs1R w) (immI w)
  else if f3Of w == 6 then .ori (rdR w) (rs1R w) (immI w)
  else if f3Of w == 7 then .andi (rdR w) (rs1R w) (immI w)
  else if f3Of w == 1 then (if f7Of w == 0 then .slli (rdR w) (rs1R w) (rs2Of w) else .slow)
  else if f7Of w == 0 then .srli (rdR w) (rs1R w) (rs2Of w)
  else if f7Of w == 0x20 then .srai (rdR w) (rs1R w) (rs2Of w)
  else .slow

def decOp0 (w : UInt32) : DI :=
  if f3Of w == 0 then .add (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 1 then .sll (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 2 then .slt (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 3 then .sltu (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 4 then .xor (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 5 then .srl (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 6 then .or (rdR w) (rs1R w) (rs2R w)
  else .and (rdR w) (rs1R w) (rs2R w)

def decOpM (w : UInt32) : DI :=
  if f3Of w == 0 then .mul (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 1 then .mulh (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 2 then .mulhsu (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 3 then .mulhu (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 4 then .div (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 5 then .divu (rdR w) (rs1R w) (rs2R w)
  else if f3Of w == 6 then .rem (rdR w) (rs1R w) (rs2R w)
  else .remu (rdR w) (rs1R w) (rs2R w)

def decOp (w : UInt32) (mOn : Bool) : DI :=
  if f7Of w == 0 then decOp0 w
  else if f7Of w == 0x20 then
    (if f3Of w == 0 then .sub (rdR w) (rs1R w) (rs2R w)
     else if f3Of w == 5 then .sra (rdR w) (rs1R w) (rs2R w) else .slow)
  else if f7Of w == 1 && mOn then decOpM w
  else .slow

def decLoad (w : UInt32) : DI :=
  if f3Of w == 0 then .lb (rdR w) (rs1R w) (immI w)
  else if f3Of w == 1 then .lh (rdR w) (rs1R w) (immI w)
  else if f3Of w == 2 then .lw (rdR w) (rs1R w) (immI w)
  else if f3Of w == 4 then .lbu (rdR w) (rs1R w) (immI w)
  else if f3Of w == 5 then .lhu (rdR w) (rs1R w) (immI w)
  else .slow

def decStore (w : UInt32) : DI :=
  if f3Of w == 0 then .sb (rs1R w) (rs2R w) (immS w)
  else if f3Of w == 1 then .sh (rs1R w) (rs2R w) (immS w)
  else if f3Of w == 2 then .sw (rs1R w) (rs2R w) (immS w)
  else .slow

def decBranch (w : UInt32) : DI :=
  if f3Of w == 0 then .beq (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 1 then .bne (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 4 then .blt (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 5 then .bge (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 6 then .bltu (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 7 then .bgeu (rs1R w) (rs2R w) (immB w)
  else .slow

def fastDecode' (w : UInt32) (mOn : Bool) : DI :=
  if opOf w == 0x13 then decOpImm w
  else if opOf w == 0x33 then decOp w mOn
  else if opOf w == 0x03 then decLoad w
  else if opOf w == 0x23 then decStore w
  else if opOf w == 0x63 then decBranch w
  else if opOf w == 0x37 then .lui (rdR w) (w &&& 0xFFFFF000)
  else if opOf w == 0x17 then .auipc (rdR w) (w &&& 0xFFFFF000)
  else if opOf w == 0x6f then .jal (rdR w) (immJ w)
  else if opOf w == 0x67 then (if f3Of w == 0 then .jalr (rdR w) (rs1R w) (immI w) else .slow)
  else if opOf w == 0x0f then (if w &&& 0xF00FFFFF == 0x0000000F then .fence else .slow)
  else .slow

theorem fastDecode_eq (w : UInt32) (mOn : Bool) : fastDecode w mOn = fastDecode' w mOn := rfl

/-- The leaf tactic: the facts of an `if` path give a `DSpec`. -/
macro "dspec_leaf" : tactic => `(tactic| first
    | trivial
    | (simp only [DSpec]
       simp only [beq_iff_eq, Bool.not_eq_true, beq_eq_false_iff_ne, ne_eq, Bool.and_eq_true] at *
       first | assumption | refine ⟨?_, ?_⟩ <;> (try refine ⟨?_, ?_⟩) <;> (try refine ⟨?_, ?_⟩) <;> (try refine ⟨?_, ?_⟩) <;>
         (try refine ⟨?_, ?_⟩) <;> (try refine ⟨?_, ?_⟩) <;> (try refine ⟨?_, ?_⟩) <;>
         first
         | rfl
         | assumption
         | (simp_all only; done)
         | (apply UInt32.toNat_inj.mp
            simp only [← UInt32.toNat_inj] at *
            simp only [UInt32.reduceToNat] at *
            omega)))

theorem decOpImm_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x13) (d : DI) (hd : decOpImm w = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w
  unfold decOpImm at hd; repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decOp_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x33) (d : DI) (hd : decOp w mOn = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w
  unfold decOp decOp0 decOpM at hd; repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decLoad_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x03) (d : DI) (hd : decLoad w = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w
  unfold decLoad at hd; repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decStore_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x23) (d : DI) (hd : decStore w = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w
  unfold decStore at hd; repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decBranch_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x63) (d : DI) (hd : decBranch w = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w
  unfold decBranch at hd; repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

/-- What `fastDecode` gives satisfies its path conditions. -/
theorem decode_spec (w : UInt32) (mOn : Bool) (d : DI) (hd : fastDecode w mOn = d) : DSpec w mOn d := by
  have h8 := f3Of_lt w
  rw [fastDecode_eq] at hd
  unfold fastDecode' at hd
  split at hd
  next hc => exact decOpImm_spec w mOn (u32_eq _ _ hc) d hd
  split at hd
  next hc => exact decOp_spec w mOn (u32_eq _ _ hc) d hd
  split at hd
  next hc => exact decLoad_spec w mOn (u32_eq _ _ hc) d hd
  split at hd
  next hc => exact decStore_spec w mOn (u32_eq _ _ hc) d hd
  split at hd
  next hc => exact decBranch_spec w mOn (u32_eq _ _ hc) d hd
  repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

end LIFTRV32Sail.Fast_Arch_Proof
