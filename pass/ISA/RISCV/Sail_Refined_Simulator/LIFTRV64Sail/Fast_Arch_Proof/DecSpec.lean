/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: the decoder's facts

Two parts, both for every word:
- `decode_spec`: the `DI` that `fastDecode` gives satisfies `DSpec`, the opcode and funct fields of its path and its
  operands as fields of the word. `fastDecode` is restated as one small function per opcode group (equal by `rfl`),
  so that each case split stays small.
- **`RV64_Arch_Model`'s decoder on the same word**, one lemma per family of instructions (`dec_utype`, `dec_jal`,
  `dec_jalr`, `dec_btype`, `dec_load`, `dec_store`, `dec_itype`, `dec_shift`, `dec_rtype`, `dec_mul`, `dec_addiw`,
  `dec_shiftw`, `dec_rtypew`, `dec_mulw`, `dec_fence`): from the path's facts, `RV64_Arch_Model.ext_decode a w` is the
  instruction with the word's fields (the decoder's own bit ranges: `iF`, `sF`, `bF`, `jF`, `uF`, `sh6F`, `sh5F`,
  `rdF`, `rs1F`, `rs2F`), and its `ISem` term and fields (`semOf i = some ⟨_, sem_NAME, env⟩`, by `rfl`). Each lemma
  takes the member of its family as a row of its table (the funct values, the instruction, the term), so that both
  the hand-written arms (`Fast_Arch_Proof/FastPath.lean`) and generated code can use it. M and its word forms need
  `RV64_Arch_Model`'s M (`currentlyEnabled a .Ext_M`), what `fastDecode`'s `mOn` is on the view.
-/
import LIFTRV64Sail.Fast_Arch_Proof.Bits

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFT.ISem LIFTRV64Sail.ISem

/-- What `fastDecode` knows about the word when it gives a `DI`: the opcode and funct fields, and the operands as the
word's fields. -/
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
  | .ld rd a imm => opOf w = 0x03 ∧ f3Of w = 3 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .lbu rd a imm => opOf w = 0x03 ∧ f3Of w = 4 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .lhu rd a imm => opOf w = 0x03 ∧ f3Of w = 5 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .lwu rd a imm => opOf w = 0x03 ∧ f3Of w = 6 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .sb a b imm => opOf w = 0x23 ∧ f3Of w = 0 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immS w
  | .sh a b imm => opOf w = 0x23 ∧ f3Of w = 1 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immS w
  | .sw a b imm => opOf w = 0x23 ∧ f3Of w = 2 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immS w
  | .sd a b imm => opOf w = 0x23 ∧ f3Of w = 3 ∧ a = rs1R w ∧ b = rs2R w ∧ imm = immS w
  | .addi rd a imm => opOf w = 0x13 ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .slti rd a imm => opOf w = 0x13 ∧ f3Of w = 2 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .sltiu rd a imm => opOf w = 0x13 ∧ f3Of w = 3 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .xori rd a imm => opOf w = 0x13 ∧ f3Of w = 4 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .ori rd a imm => opOf w = 0x13 ∧ f3Of w = 6 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .andi rd a imm => opOf w = 0x13 ∧ f3Of w = 7 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .slli rd a sh => opOf w = 0x13 ∧ f3Of w = 1 ∧ f6Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ sh = sh6Of w
  | .srli rd a sh => opOf w = 0x13 ∧ f3Of w = 5 ∧ f6Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ sh = sh6Of w
  | .srai rd a sh => opOf w = 0x13 ∧ f3Of w = 5 ∧ f6Of w = 0x10 ∧ rd = rdR w ∧ a = rs1R w ∧ sh = sh6Of w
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
  | .addiw rd a imm => opOf w = 0x1b ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ imm = immI w
  | .slliw rd a sh => opOf w = 0x1b ∧ f3Of w = 1 ∧ f7Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ sh = rs2Of w
  | .srliw rd a sh => opOf w = 0x1b ∧ f3Of w = 5 ∧ f7Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ sh = rs2Of w
  | .sraiw rd a sh => opOf w = 0x1b ∧ f3Of w = 5 ∧ f7Of w = 0x20 ∧ rd = rdR w ∧ a = rs1R w ∧ sh = rs2Of w
  | .addw rd a b => opOf w = 0x3b ∧ f7Of w = 0 ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .sllw rd a b => opOf w = 0x3b ∧ f7Of w = 0 ∧ f3Of w = 1 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .srlw rd a b => opOf w = 0x3b ∧ f7Of w = 0 ∧ f3Of w = 5 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .subw rd a b => opOf w = 0x3b ∧ f7Of w = 0x20 ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .sraw rd a b => opOf w = 0x3b ∧ f7Of w = 0x20 ∧ f3Of w = 5 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .mulw rd a b => opOf w = 0x3b ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 0 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .divw rd a b => opOf w = 0x3b ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 4 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .divuw rd a b => opOf w = 0x3b ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 5 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .remw rd a b => opOf w = 0x3b ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 6 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .remuw rd a b => opOf w = 0x3b ∧ f7Of w = 1 ∧ mOn ∧ f3Of w = 7 ∧ rd = rdR w ∧ a = rs1R w ∧ b = rs2R w
  | .fence => w &&& 0xF00FFFFF = 0x0000000F
  | .slow => True

theorem u32_eq (a b : UInt32) (h : (a == b) = true) : a = b := by simpa using h

/-! ## The decoder in pieces, one per opcode group (`fastDecode` is their composition, by `rfl`) -/

def decOpImm (w : UInt32) : DI :=
  if f3Of w == 0 then .addi (rdR w) (rs1R w) (immI w)
  else if f3Of w == 2 then .slti (rdR w) (rs1R w) (immI w)
  else if f3Of w == 3 then .sltiu (rdR w) (rs1R w) (immI w)
  else if f3Of w == 4 then .xori (rdR w) (rs1R w) (immI w)
  else if f3Of w == 6 then .ori (rdR w) (rs1R w) (immI w)
  else if f3Of w == 7 then .andi (rdR w) (rs1R w) (immI w)
  else if f3Of w == 1 then (if f6Of w == 0 then .slli (rdR w) (rs1R w) (sh6Of w) else .slow)
  else if f6Of w == 0 then .srli (rdR w) (rs1R w) (sh6Of w)
  else if f6Of w == 0x10 then .srai (rdR w) (rs1R w) (sh6Of w)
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
  else if f3Of w == 3 then .ld (rdR w) (rs1R w) (immI w)
  else if f3Of w == 4 then .lbu (rdR w) (rs1R w) (immI w)
  else if f3Of w == 5 then .lhu (rdR w) (rs1R w) (immI w)
  else if f3Of w == 6 then .lwu (rdR w) (rs1R w) (immI w)
  else .slow

def decStore (w : UInt32) : DI :=
  if f3Of w == 0 then .sb (rs1R w) (rs2R w) (immS w)
  else if f3Of w == 1 then .sh (rs1R w) (rs2R w) (immS w)
  else if f3Of w == 2 then .sw (rs1R w) (rs2R w) (immS w)
  else if f3Of w == 3 then .sd (rs1R w) (rs2R w) (immS w)
  else .slow

def decBranch (w : UInt32) : DI :=
  if f3Of w == 0 then .beq (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 1 then .bne (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 4 then .blt (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 5 then .bge (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 6 then .bltu (rs1R w) (rs2R w) (immB w)
  else if f3Of w == 7 then .bgeu (rs1R w) (rs2R w) (immB w)
  else .slow

def decOpImm32 (w : UInt32) : DI :=
  if f3Of w == 0 then .addiw (rdR w) (rs1R w) (immI w)
  else if f3Of w == 1 then (if f7Of w == 0 then .slliw (rdR w) (rs1R w) (rs2Of w) else .slow)
  else if f3Of w == 5 then
    if f7Of w == 0 then .srliw (rdR w) (rs1R w) (rs2Of w)
    else if f7Of w == 0x20 then .sraiw (rdR w) (rs1R w) (rs2Of w)
    else .slow
  else .slow

def decOp32 (w : UInt32) (mOn : Bool) : DI :=
  if f7Of w == 0 then
    if f3Of w == 0 then .addw (rdR w) (rs1R w) (rs2R w)
    else if f3Of w == 1 then .sllw (rdR w) (rs1R w) (rs2R w)
    else if f3Of w == 5 then .srlw (rdR w) (rs1R w) (rs2R w)
    else .slow
  else if f7Of w == 0x20 then
    if f3Of w == 0 then .subw (rdR w) (rs1R w) (rs2R w)
    else if f3Of w == 5 then .sraw (rdR w) (rs1R w) (rs2R w)
    else .slow
  else if f7Of w == 1 && mOn then
    if f3Of w == 0 then .mulw (rdR w) (rs1R w) (rs2R w)
    else if f3Of w == 4 then .divw (rdR w) (rs1R w) (rs2R w)
    else if f3Of w == 5 then .divuw (rdR w) (rs1R w) (rs2R w)
    else if f3Of w == 6 then .remw (rdR w) (rs1R w) (rs2R w)
    else if f3Of w == 7 then .remuw (rdR w) (rs1R w) (rs2R w)
    else .slow
  else .slow

def fastDecode' (w : UInt32) (mOn : Bool) : DI :=
  if opOf w == 0x13 then decOpImm w
  else if opOf w == 0x33 then decOp w mOn
  else if opOf w == 0x03 then decLoad w
  else if opOf w == 0x23 then decStore w
  else if opOf w == 0x63 then decBranch w
  else if opOf w == 0x1b then decOpImm32 w
  else if opOf w == 0x3b then decOp32 w mOn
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
  have h8 := f3Of_lt w; unfold decOpImm at hd
  repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decOp_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x33) (d : DI) (hd : decOp w mOn = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w; unfold decOp decOp0 decOpM at hd
  repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decLoad_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x03) (d : DI) (hd : decLoad w = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w; unfold decLoad at hd
  repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decStore_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x23) (d : DI) (hd : decStore w = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w; unfold decStore at hd
  repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decBranch_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x63) (d : DI) (hd : decBranch w = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w; unfold decBranch at hd
  repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decOpImm32_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x1b) (d : DI) (hd : decOpImm32 w = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w; unfold decOpImm32 at hd
  repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

theorem decOp32_spec (w : UInt32) (mOn : Bool) (hop : opOf w = 0x3b) (d : DI) (hd : decOp32 w mOn = d) :
    DSpec w mOn d := by
  have h8 := f3Of_lt w; unfold decOp32 at hd
  repeat' split at hd
  all_goals subst hd
  all_goals dspec_leaf

/-- **What `fastDecode` gives satisfies its path conditions.** -/
theorem decode_spec (w : UInt32) (mOn : Bool) (d : DI) (hd : fastDecode w mOn = d) : DSpec w mOn d := by
  have h8 := f3Of_lt w
  rw [fastDecode_eq] at hd
  unfold fastDecode' at hd
  by_cases c1 : (opOf w == 0x13) = true
  · rw [ite_eq_left c1] at hd; exact decOpImm_spec w mOn (u32_eq _ _ c1) d hd
  rw [ite_eq_right c1] at hd
  by_cases c2 : (opOf w == 0x33) = true
  · rw [ite_eq_left c2] at hd; exact decOp_spec w mOn (u32_eq _ _ c2) d hd
  rw [ite_eq_right c2] at hd
  by_cases c3 : (opOf w == 0x03) = true
  · rw [ite_eq_left c3] at hd; exact decLoad_spec w mOn (u32_eq _ _ c3) d hd
  rw [ite_eq_right c3] at hd
  by_cases c4 : (opOf w == 0x23) = true
  · rw [ite_eq_left c4] at hd; exact decStore_spec w mOn (u32_eq _ _ c4) d hd
  rw [ite_eq_right c4] at hd
  by_cases c5 : (opOf w == 0x63) = true
  · rw [ite_eq_left c5] at hd; exact decBranch_spec w mOn (u32_eq _ _ c5) d hd
  rw [ite_eq_right c5] at hd
  by_cases c6 : (opOf w == 0x1b) = true
  · rw [ite_eq_left c6] at hd; exact decOpImm32_spec w mOn (u32_eq _ _ c6) d hd
  rw [ite_eq_right c6] at hd
  by_cases c7 : (opOf w == 0x3b) = true
  · rw [ite_eq_left c7] at hd; exact decOp32_spec w mOn (u32_eq _ _ c7) d hd
  rw [ite_eq_right c7] at hd
  by_cases c8 : (opOf w == 0x37) = true
  · rw [ite_eq_left c8] at hd; subst hd; exact ⟨u32_eq _ _ c8, rfl, rfl⟩
  rw [ite_eq_right c8] at hd
  by_cases c9 : (opOf w == 0x17) = true
  · rw [ite_eq_left c9] at hd; subst hd; exact ⟨u32_eq _ _ c9, rfl, rfl⟩
  rw [ite_eq_right c9] at hd
  by_cases c10 : (opOf w == 0x6f) = true
  · rw [ite_eq_left c10] at hd; subst hd; exact ⟨u32_eq _ _ c10, rfl, rfl⟩
  rw [ite_eq_right c10] at hd
  by_cases c11 : (opOf w == 0x67) = true
  · rw [ite_eq_left c11] at hd
    by_cases c12 : (f3Of w == 0) = true
    · rw [ite_eq_left c12] at hd; subst hd; exact ⟨u32_eq _ _ c11, u32_eq _ _ c12, rfl, rfl, rfl⟩
    · rw [ite_eq_right c12] at hd; subst hd; trivial
  rw [ite_eq_right c11] at hd
  by_cases c13 : (opOf w == 0x0f) = true
  · rw [ite_eq_left c13] at hd
    by_cases c14 : (w &&& 0xF00FFFFF == 0x0000000F) = true
    · rw [ite_eq_left c14] at hd; subst hd; exact u32_eq _ _ c14
    · rw [ite_eq_right c14] at hd; subst hd; trivial
  rw [ite_eq_right c13] at hd
  subst hd; trivial

/-! ## The word's fields, as `RV64_Arch_Model`'s decoder reads them -/

/-- The destination register field (bits 11..7). -/
abbrev rdF (w : UInt32) : BitVec 5 := w.toBitVec.extractLsb 11 7
/-- The first source register field (bits 19..15). -/
abbrev rs1F (w : UInt32) : BitVec 5 := w.toBitVec.extractLsb 19 15
/-- The second source register field (bits 24..20); also the 5-bit shift amount of the word shifts. -/
abbrev rs2F (w : UInt32) : BitVec 5 := w.toBitVec.extractLsb 24 20
/-- The I-format immediate (bits 31..20). -/
abbrev iF (w : UInt32) : BitVec 12 := w.toBitVec.extractLsb 31 20
/-- The S-format immediate. -/
abbrev sF (w : UInt32) : BitVec 12 := w.toBitVec.extractLsb 31 25 ++ w.toBitVec.extractLsb 11 7
/-- The B-format offset. -/
abbrev bF (w : UInt32) : BitVec 13 := w.toBitVec.extractLsb 31 31 ++ w.toBitVec.extractLsb 7 7 ++
  w.toBitVec.extractLsb 30 25 ++ w.toBitVec.extractLsb 11 8 ++ 0#1
/-- The J-format offset. -/
abbrev jF (w : UInt32) : BitVec 21 := w.toBitVec.extractLsb 31 31 ++ w.toBitVec.extractLsb 19 12 ++
  w.toBitVec.extractLsb 20 20 ++ w.toBitVec.extractLsb 30 25 ++ w.toBitVec.extractLsb 24 21 ++ 0#1
/-- The U-format field (bits 31..12). -/
abbrev uF (w : UInt32) : BitVec 20 := w.toBitVec.extractLsb 31 12
/-- The 6-bit shift amount of the immediate shifts (bits 25..20). -/
abbrev sh6F (w : UInt32) : BitVec 6 := w.toBitVec.extractLsb 25 20

/-- The register numbers `fastDecode` gives, as the decoder's fields. -/
theorem rdR_f (w : UInt32) : (rdR w).val.toBitVec.setWidth 5 = rdF w := (rd_eq w).symm
theorem rs1R_f (w : UInt32) : (rs1R w).val.toBitVec.setWidth 5 = rs1F w := (rs1_eq w).symm
theorem rs2R_f (w : UInt32) : (rs2R w).val.toBitVec.setWidth 5 = rs2F w := (rs2_eq w).symm

/-! ## `RV64_Arch_Model`'s decoder, one lemma per family -/

/-- The term's type of a family's kinds. -/
abbrev T64 (Γ : List LIFT.ISem.Ty) := LIFT.ISem.Stmt isemSig64 RV64_Arch_Model.ExceptionType Γ

/-- **LUI, AUIPC.** -/
theorem dec_utype (a : RV64_Arch_Model.Machine) (w : UInt32) (c : UInt32) (hop : opOf w = c) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 20, .bv 5])
    (hrow : (c = 0x37 ∧ i = .UTYPE (uF w) (rdF w) .LUI ∧ t = sem_LUI) ∨
      (c = 0x17 ∧ i = .UTYPE (uF w) (rdF w) .AUIPC ∧ t = sem_AUIPC)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = i ∧ semOf i = some ⟨_, t, .cons (uF w) (.cons (rdF w) .nil)⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop]; rfl, rfl⟩

/-- **JAL.** -/
theorem dec_jal (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x6f) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .JAL (jF w) (rdF w) ∧
      semOf (.JAL (jF w) (rdF w)) = some ⟨_, sem_JAL, .cons (jF w) (.cons (rdF w) .nil)⟩ :=
  ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop]; rfl, rfl⟩

/-- **JALR.** -/
theorem dec_jalr (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x67) (h3 : f3Of w = 0) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .JALR (iF w) (rs1F w) (rdF w) ∧
      semOf (.JALR (iF w) (rs1F w) (rdF w)) = some ⟨_, sem_JALR, .cons (iF w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ :=
  ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f3_lit _ _ h3]; rfl, rfl⟩

/-- **The branches.** -/
theorem dec_btype (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x63) (f3 : UInt32) (h3 : f3Of w = f3)
    (op : RV64_Arch_Model.bop) (t : T64 [.bv 13, .bv 5, .bv 5])
    (hrow : (f3 = 0 ∧ op = .BEQ ∧ t = sem_BEQ) ∨ (f3 = 1 ∧ op = .BNE ∧ t = sem_BNE) ∨
      (f3 = 4 ∧ op = .BLT ∧ t = sem_BLT) ∨ (f3 = 5 ∧ op = .BGE ∧ t = sem_BGE) ∨
      (f3 = 6 ∧ op = .BLTU ∧ t = sem_BLTU) ∨ (f3 = 7 ∧ op = .BGEU ∧ t = sem_BGEU)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .BTYPE (bF w) (rs2F w) (rs1F w) op ∧
      semOf (.BTYPE (bF w) (rs2F w) (rs1F w) op) = some ⟨_, t, .cons (bF w) (.cons (rs2F w) (.cons (rs1F w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ |
    ⟨rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f3_lit _ _ h3]; rfl, rfl⟩

/-- **The loads.** -/
theorem dec_load (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x03) (f3 : UInt32) (h3 : f3Of w = f3)
    (u : Bool) (n : Nat) (t : T64 [.bv 12, .bv 5, .bv 5])
    (hrow : (f3 = 0 ∧ u = false ∧ n = 1 ∧ t = sem_LB) ∨ (f3 = 1 ∧ u = false ∧ n = 2 ∧ t = sem_LH) ∨
      (f3 = 2 ∧ u = false ∧ n = 4 ∧ t = sem_LW) ∨ (f3 = 3 ∧ u = false ∧ n = 8 ∧ t = sem_LD) ∨
      (f3 = 4 ∧ u = true ∧ n = 1 ∧ t = sem_LBU) ∨ (f3 = 5 ∧ u = true ∧ n = 2 ∧ t = sem_LHU) ∨
      (f3 = 6 ∧ u = true ∧ n = 4 ∧ t = sem_LWU)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .LOAD (iF w) (rs1F w) (rdF w) u n ∧
      semOf (.LOAD (iF w) (rs1F w) (rdF w) u n) = some ⟨_, t, .cons (iF w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ |
    ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f3_lit _ _ h3]; rfl, rfl⟩

/-- **The stores.** -/
theorem dec_store (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x23) (f3 : UInt32) (h3 : f3Of w = f3)
    (n : Nat) (t : T64 [.bv 12, .bv 5, .bv 5])
    (hrow : (f3 = 0 ∧ n = 1 ∧ t = sem_SB) ∨ (f3 = 1 ∧ n = 2 ∧ t = sem_SH) ∨ (f3 = 2 ∧ n = 4 ∧ t = sem_SW) ∨
      (f3 = 3 ∧ n = 8 ∧ t = sem_SD)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .STORE (sF w) (rs2F w) (rs1F w) n ∧
      semOf (.STORE (sF w) (rs2F w) (rs1F w) n) = some ⟨_, t, .cons (sF w) (.cons (rs2F w) (.cons (rs1F w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f3_lit _ _ h3]; rfl, rfl⟩

/-- **The I-type ALU instructions.** -/
theorem dec_itype (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x13) (f3 : UInt32) (h3 : f3Of w = f3)
    (op : RV64_Arch_Model.iop) (t : T64 [.bv 12, .bv 5, .bv 5])
    (hrow : (f3 = 0 ∧ op = .ADDI ∧ t = sem_ADDI) ∨ (f3 = 2 ∧ op = .SLTI ∧ t = sem_SLTI) ∨
      (f3 = 3 ∧ op = .SLTIU ∧ t = sem_SLTIU) ∨ (f3 = 4 ∧ op = .XORI ∧ t = sem_XORI) ∨
      (f3 = 6 ∧ op = .ORI ∧ t = sem_ORI) ∨ (f3 = 7 ∧ op = .ANDI ∧ t = sem_ANDI)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .ITYPE (iF w) (rs1F w) (rdF w) op ∧
      semOf (.ITYPE (iF w) (rs1F w) (rdF w) op) = some ⟨_, t, .cons (iF w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ |
    ⟨rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f3_lit _ _ h3]; rfl, rfl⟩

/-- **The shifts by an immediate** (6-bit amounts). -/
theorem dec_shift (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x13) (f3 f6 : UInt32) (h3 : f3Of w = f3)
    (h6 : f6Of w = f6) (op : RV64_Arch_Model.sop) (t : T64 [.bv 6, .bv 5, .bv 5])
    (hrow : (f3 = 1 ∧ f6 = 0 ∧ op = .SLLI ∧ t = sem_SLLI) ∨ (f3 = 5 ∧ f6 = 0 ∧ op = .SRLI ∧ t = sem_SRLI) ∨
      (f3 = 5 ∧ f6 = 0x10 ∧ op = .SRAI ∧ t = sem_SRAI)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .SHIFTIOP (sh6F w) (rs1F w) (rdF w) op ∧
      semOf (.SHIFTIOP (sh6F w) (rs1F w) (rdF w) op) =
        some ⟨_, t, .cons (sh6F w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f3_lit _ _ h3, f6_lit _ _ h6]; rfl, rfl⟩

/-- **The R-type ALU instructions.** -/
theorem dec_rtype (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x33) (f7 f3 : UInt32) (h7 : f7Of w = f7)
    (h3 : f3Of w = f3) (op : RV64_Arch_Model.rop) (t : T64 [.bv 5, .bv 5, .bv 5])
    (hrow : (f7 = 0 ∧ f3 = 0 ∧ op = .ADD ∧ t = sem_ADD) ∨ (f7 = 0 ∧ f3 = 1 ∧ op = .SLL ∧ t = sem_SLL) ∨
      (f7 = 0 ∧ f3 = 2 ∧ op = .SLT ∧ t = sem_SLT) ∨ (f7 = 0 ∧ f3 = 3 ∧ op = .SLTU ∧ t = sem_SLTU) ∨
      (f7 = 0 ∧ f3 = 4 ∧ op = .XOR ∧ t = sem_XOR) ∨ (f7 = 0 ∧ f3 = 5 ∧ op = .SRL ∧ t = sem_SRL) ∨
      (f7 = 0 ∧ f3 = 6 ∧ op = .OR ∧ t = sem_OR) ∨ (f7 = 0 ∧ f3 = 7 ∧ op = .AND ∧ t = sem_AND) ∨
      (f7 = 0x20 ∧ f3 = 0 ∧ op = .SUB ∧ t = sem_SUB) ∨ (f7 = 0x20 ∧ f3 = 5 ∧ op = .SRA ∧ t = sem_SRA)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .RTYPE (rs2F w) (rs1F w) (rdF w) op ∧
      semOf (.RTYPE (rs2F w) (rs1F w) (rdF w) op) = some ⟨_, t, .cons (rs2F w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ |
    ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ |
    ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f7_lit _ _ h7, f3_lit _ _ h3]; rfl, rfl⟩

/-- **M** (with `RV64_Arch_Model`'s M on). -/
theorem dec_mul (a : RV64_Arch_Model.Machine) (w : UInt32) (hm : RV64_Arch_Model.currentlyEnabled a .Ext_M = true)
    (hop : opOf w = 0x33) (h7 : f7Of w = 1) (f3 : UInt32) (h3 : f3Of w = f3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 5, .bv 5, .bv 5])
    (hrow : (f3 = 0 ∧ i = .MUL (rs2F w) (rs1F w) (rdF w) ⟨false, true, true⟩ ∧ t = sem_MUL) ∨
      (f3 = 1 ∧ i = .MUL (rs2F w) (rs1F w) (rdF w) ⟨true, true, true⟩ ∧ t = sem_MULH) ∨
      (f3 = 2 ∧ i = .MUL (rs2F w) (rs1F w) (rdF w) ⟨true, true, false⟩ ∧ t = sem_MULHSU) ∨
      (f3 = 3 ∧ i = .MUL (rs2F w) (rs1F w) (rdF w) ⟨true, false, false⟩ ∧ t = sem_MULHU) ∨
      (f3 = 4 ∧ i = .DIV (rs2F w) (rs1F w) (rdF w) false ∧ t = sem_DIV) ∨
      (f3 = 5 ∧ i = .DIV (rs2F w) (rs1F w) (rdF w) true ∧ t = sem_DIVU) ∨
      (f3 = 6 ∧ i = .REM (rs2F w) (rs1F w) (rdF w) false ∧ t = sem_REM) ∨
      (f3 = 7 ∧ i = .REM (rs2F w) (rs1F w) (rdF w) true ∧ t = sem_REMU)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = i ∧ semOf i = some ⟨_, t, .cons (rs2F w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ |
    ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f7_lit _ _ h7, f3_lit _ _ h3, hm]; rfl, rfl⟩

/-- **ADDIW.** -/
theorem dec_addiw (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x1b) (h3 : f3Of w = 0) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .ADDIW (iF w) (rs1F w) (rdF w) ∧
      semOf (.ADDIW (iF w) (rs1F w) (rdF w)) = some ⟨_, sem_ADDIW, .cons (iF w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ :=
  ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f3_lit _ _ h3]; rfl, rfl⟩

/-- **The word shifts by an immediate** (5-bit amounts). -/
theorem dec_shiftw (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x1b) (f3 f7 : UInt32) (h3 : f3Of w = f3)
    (h7 : f7Of w = f7) (op : RV64_Arch_Model.sopw) (t : T64 [.bv 5, .bv 5, .bv 5])
    (hrow : (f3 = 1 ∧ f7 = 0 ∧ op = .SLLIW ∧ t = sem_SLLIW) ∨ (f3 = 5 ∧ f7 = 0 ∧ op = .SRLIW ∧ t = sem_SRLIW) ∨
      (f3 = 5 ∧ f7 = 0x20 ∧ op = .SRAIW ∧ t = sem_SRAIW)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .SHIFTIWOP (rs2F w) (rs1F w) (rdF w) op ∧
      semOf (.SHIFTIWOP (rs2F w) (rs1F w) (rdF w) op) =
        some ⟨_, t, .cons (rs2F w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f3_lit _ _ h3, f7_lit _ _ h7]; rfl, rfl⟩

/-- **The word operations.** -/
theorem dec_rtypew (a : RV64_Arch_Model.Machine) (w : UInt32) (hop : opOf w = 0x3b) (f7 f3 : UInt32) (h7 : f7Of w = f7)
    (h3 : f3Of w = f3) (op : RV64_Arch_Model.ropw) (t : T64 [.bv 5, .bv 5, .bv 5])
    (hrow : (f7 = 0 ∧ f3 = 0 ∧ op = .ADDW ∧ t = sem_ADDW) ∨ (f7 = 0 ∧ f3 = 1 ∧ op = .SLLW ∧ t = sem_SLLW) ∨
      (f7 = 0 ∧ f3 = 5 ∧ op = .SRLW ∧ t = sem_SRLW) ∨ (f7 = 0x20 ∧ f3 = 0 ∧ op = .SUBW ∧ t = sem_SUBW) ∨
      (f7 = 0x20 ∧ f3 = 5 ∧ op = .SRAW ∧ t = sem_SRAW)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .RTYPEW (rs2F w) (rs1F w) (rdF w) op ∧
      semOf (.RTYPEW (rs2F w) (rs1F w) (rdF w) op) = some ⟨_, t, .cons (rs2F w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl, rfl⟩ |
    ⟨rfl, rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f7_lit _ _ h7, f3_lit _ _ h3]; rfl, rfl⟩

/-- **M's word forms** (with `RV64_Arch_Model`'s M on). -/
theorem dec_mulw (a : RV64_Arch_Model.Machine) (w : UInt32) (hm : RV64_Arch_Model.currentlyEnabled a .Ext_M = true)
    (hop : opOf w = 0x3b) (h7 : f7Of w = 1) (f3 : UInt32) (h3 : f3Of w = f3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 5, .bv 5, .bv 5])
    (hrow : (f3 = 0 ∧ i = .MULW (rs2F w) (rs1F w) (rdF w) ∧ t = sem_MULW) ∨
      (f3 = 4 ∧ i = .DIVW (rs2F w) (rs1F w) (rdF w) false ∧ t = sem_DIVW) ∨
      (f3 = 5 ∧ i = .DIVW (rs2F w) (rs1F w) (rdF w) true ∧ t = sem_DIVUW) ∨
      (f3 = 6 ∧ i = .REMW (rs2F w) (rs1F w) (rdF w) false ∧ t = sem_REMW) ∨
      (f3 = 7 ∧ i = .REMW (rs2F w) (rs1F w) (rdF w) true ∧ t = sem_REMUW)) :
    RV64_Arch_Model.ext_decode a w.toBitVec = i ∧ semOf i = some ⟨_, t, .cons (rs2F w) (.cons (rs1F w) (.cons (rdF w) .nil))⟩ := by
  rcases hrow with ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ <;>
    exact ⟨by unfold RV64_Arch_Model.ext_decode; simp only [op_lit _ _ hop, f7_lit _ _ h7, f3_lit _ _ h3, hm]; rfl, rfl⟩

theorem fence_bit (w : UInt32) (h : w &&& 0xF00FFFFF = 0x0000000F) (i : Nat) (_hi : i < 32)
    (hm : (0xF00FFFFF#32 : BitVec 32).getLsbD i = true) : w.toBitVec.getLsbD i = (15#32 : BitVec 32).getLsbD i := by
  have := congrArg (fun y : UInt32 => y.toBitVec.getLsbD i) h
  simp only [UInt32.toBitVec_and, BitVec.getLsbD_and] at this
  rw [show (0xF00FFFFF : UInt32).toBitVec = 0xF00FFFFF#32 from rfl, hm, Bool.and_true] at this
  rw [this]; rfl

/-- **FENCE.** -/
theorem dec_fence (a : RV64_Arch_Model.Machine) (w : UInt32) (h : w &&& 0xF00FFFFF = 0x0000000F) :
    RV64_Arch_Model.ext_decode a w.toBitVec = .FENCE (w.toBitVec.extractLsb 27 24) (w.toBitVec.extractLsb 23 20) ∧
      semOf (.FENCE (w.toBitVec.extractLsb 27 24) (w.toBitVec.extractLsb 23 20)) =
        some ⟨_, sem_FENCE, .cons (w.toBitVec.extractLsb 27 24) (.cons (w.toBitVec.extractLsb 23 20) .nil)⟩ := by
  refine ⟨?_, rfl⟩
  have hb := fence_bit w h
  have e1 : w.toBitVec.extractLsb 6 0 = 0b0001111#7 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_extractLsb, hb (0 + i) (by omega) (by revert i; decide)]
    revert i; decide
  have e2 : w.toBitVec.extractLsb 14 12 = 0#3 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_extractLsb, hb (12 + i) (by omega) (by revert i; decide)]
    revert i; decide
  have e3 : w.toBitVec.extractLsb 31 28 = 0#4 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_extractLsb, hb (28 + i) (by omega) (by revert i; decide)]
    revert i; decide
  have e4 : w.toBitVec.extractLsb 19 0 = 0x0000F#20 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_extractLsb, hb (0 + i) (by omega) (by revert i; decide)]
    revert i; decide
  unfold RV64_Arch_Model.ext_decode
  simp only [e1, e2, e3, e4]
  rfl

/-- A FENCE word is not compressed. -/
theorem fence_low (w : UInt32) (hw : w &&& 0xF00FFFFF = 0x0000000F) : w &&& 3 = 3 := by
  have e : (w &&& 0xF00FFFFF) &&& 3 = 0x0000000F &&& 3 := by rw [hw]
  refine Eq.trans ?_ e
  apply UInt32.toBitVec_inj.mp
  simp only [UInt32.toBitVec_and, BitVec.and_assoc]
  congr 1

end LIFTRV64Sail.Fast_Arch_Proof
