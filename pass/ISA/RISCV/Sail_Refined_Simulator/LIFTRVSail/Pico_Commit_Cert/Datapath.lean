/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# C_pico's datapath wires (LIFT milestone M3c)

The wires that compute values, each as the `pico` profile's function (`Pico_Profile.lean`) of the
wires it reads (the register reads `v295`/`v357`, the operand `v358`, the address `v418`, the funct3
field `v146`, the load data): the ALU's ten operations (`alu`; SRL as C_pico computes it, an
arithmetic shift of the value zero-extended to 33 bits, `srl33`), the branch condition (`brT`, by
funct3), the jump targets' alignment (`misTarget`), the word address (`wordAddr`), the misalignment
(`misaligned`), the store's strobes and lanes (`strobes`, `lanes`: the data replicated, masked by
`strobeMask`) and the load's value (`loadVal`), each at the width funct3 gives (`wdOf`). They hold
for every state; `Agree.lean` uses them per class. Kernel-only.
-/
import LIFTRVSail.Pico_Commit_Cert.Imm
import Mathlib.Tactic.IntervalCases

set_option maxRecDepth 100000
set_option linter.unusedSimpArgs false

namespace LIFTRVSail.PicoCP

open LIFT LIFT.Commit LIFT.CertBV OpSpec LIFTRVSail.Pico LIFTRVSail.PicoCommit

variable (s : St ArchSt 32 32) (rv : BitVec 32)

theorem orAll_one32 {k : Nat} (x : BitVec k) : orAll 32 [⟨k, x⟩] = x.setWidth 32 := by simp [orAll, resizeAll]

theorem sh_eq : v359 s rv = (v358 s rv).extractLsb 4 0 := by simp [v359, BitVec.extractLsb]

theorem aADD_eq : v360 s rv = alu .add (v295 s rv) (v358 s rv) := by simp [v360, alu]
theorem aSUB_eq : v361 s rv = alu .sub (v295 s rv) (v358 s rv) := by simp [v361, alu]
theorem aSLL_eq : v362 s rv = alu .sll (v295 s rv) (v358 s rv) := by
  simp only [v362, alu, sh_eq, BitVec.setWidth_eq]; rfl
theorem aSLT_eq : v364 s rv = alu .slt (v295 s rv) (v358 s rv) := by
  simp only [v364, v363, alu, orAll_one32, BitVec.setWidth_eq, BitVec.signExtend_eq]
  cases (v295 s rv).slt (v358 s rv) <;> rfl
theorem aSLTU_eq : v366 s rv = alu .sltu (v295 s rv) (v358 s rv) := by
  simp only [v366, v365, alu, orAll_one32, BitVec.setWidth_eq]
  cases (v295 s rv).ult (v358 s rv) <;> rfl
theorem aXOR_eq : v367 s rv = alu .xor (v295 s rv) (v358 s rv) := by simp [v367, alu]
theorem aOR_eq : v371 s rv = alu .or (v295 s rv) (v358 s rv) := by simp [v371, alu, orAll, resizeAll]
theorem aAND_eq : v372 s rv = alu .and (v295 s rv) (v358 s rv) := by simp [v372, alu, andAll, resizeAll]
theorem aSRA_eq : v370 s rv = alu .sra (v295 s rv) (v358 s rv) := by
  simp only [v370, alu, sh_eq, BitVec.signExtend_eq]

theorem srl33 (a : BitVec 32) (k : Nat) (hk : k < 32) :
    ((a.setWidth 33).sshiftRight k).signExtend 32 = a >>> k := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_signExtend, BitVec.getLsbD_sshiftRight, BitVec.getLsbD_setWidth,
    BitVec.getLsbD_ushiftRight, BitVec.msb_eq_getLsbD_last]
  have h33 : ¬ 33 ≤ i := by omega
  by_cases h : k + i < 32
  · simp [hi, h, h33, show k + i < 33 by omega, Nat.add_comm i k, show i < 33 by omega]
  · have : a.getLsbD (k + i) = false := BitVec.getLsbD_of_ge a _ (by omega)
    simp [hi, h33, this, Nat.add_comm i k]

theorem aSRL_eq : v369 s rv = alu .srl (v295 s rv) (v358 s rv) := by
  simp only [v369, v368, alu, sh_eq, orAll_cons, resizeAll_nil, List.foldl_nil]
  rw [srl33 _ _ (by have := ((v358 s rv).extractLsb 4 0).isLt; simp at this ⊢; omega)]
  rfl

/-! ## Branches -/

/-- The branch condition C_pico computes, by funct3 (`taken`: beq, bne, blt, bge, bltu, bgeu). -/
def brT (f3 : BitVec 3) (a b : BitVec 32) : Bool :=
  if f3 = 0#3 then a == b else if f3 = 1#3 then a != b else if f3 = 4#3 then a.slt b
  else if f3 = 5#3 then !(a.slt b) else if f3 = 6#3 then a.ult b else !(a.ult b)

theorem taken_eq : v405 s rv = BitVec.ofBool (brT (v146 s rv) (v295 s rv) (v357 s rv)) := by
  simp only [v405, v404, v403, v402, v401, v400, v399, v398, v397, v396, v395, v394, v393, v392, v391, v390,
    BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero, decide_eq_true_eq, BitVec.not_ofBool, BitVec.signExtend_eq,
    brT]
  split_ifs <;> first | rfl | simp_all [bne]

/-! ## Loads and stores -/

/-- The access width C_pico reads off funct3's low two bits (`wsz`): 2 a word, 1 a halfword, else a
byte. -/
def wdOf (b : BitVec 2) : Width := if b = 2#2 then .w else if b = 1#2 then .h else .b

theorem bit1 (x : BitVec 1) : (x ≠ 0#1) = (x.getLsbD 0 = true) := by
  have : x = 0#1 ∨ x = 1#1 := by
    rcases x with ⟨⟨n, hn⟩⟩
    have : n = 0 ∨ n = 1 := by omega
    rcases this with rfl | rfl
    · left; rfl
    · right; rfl
  rcases this with rfl | rfl <;> decide

theorem gm1 (a : BitVec 32) (i : Nat) (h : i < 32) : ((a.extractLsb' i 1).setWidth 1 ≠ 0#1) = (a.getLsbD i = true) := by
  rw [bit1]; simp [BitVec.getLsbD_extractLsb']

theorem bv2_cases (b : BitVec 2) : b = 0#2 ∨ b = 1#2 ∨ b = 2#2 ∨ b = 3#2 := by
  have h := b.isLt
  have : b.toNat = 0 ∨ b.toNat = 1 ∨ b.toNat = 2 ∨ b.toNat = 3 := by omega
  rcases this with h0 | h0 | h0 | h0
  · exact Or.inl (BitVec.eq_of_toNat_eq h0)
  · exact Or.inr (Or.inl (BitVec.eq_of_toNat_eq h0))
  · exact Or.inr (Or.inr (Or.inl (BitVec.eq_of_toNat_eq h0)))
  · exact Or.inr (Or.inr (Or.inr (BitVec.eq_of_toNat_eq h0)))

theorem a10_cases (a : BitVec 32) : a.extractLsb' 0 2 = 0#2 ∧ a.getLsbD 0 = false ∧ a.getLsbD 1 = false ∨
    a.extractLsb' 0 2 = 1#2 ∧ a.getLsbD 0 = true ∧ a.getLsbD 1 = false ∨
    a.extractLsb' 0 2 = 2#2 ∧ a.getLsbD 0 = false ∧ a.getLsbD 1 = true ∨
    a.extractLsb' 0 2 = 3#2 ∧ a.getLsbD 0 = true ∧ a.getLsbD 1 = true := by
  have e0 : (a.extractLsb' 0 2).getLsbD 0 = a.getLsbD 0 := by simp [BitVec.getLsbD_extractLsb']
  have e1 : (a.extractLsb' 0 2).getLsbD 1 = a.getLsbD 1 := by simp [BitVec.getLsbD_extractLsb']
  generalize a.extractLsb' 0 2 = b at e0 e1
  rw [← e0, ← e1]
  rcases bv2_cases b with rfl | rfl | rfl | rfl <;> decide

theorem waddr_eq : v429 s rv = wordAddr (v418 s rv) := by
  simp only [v429, andAll_def, resizeAll_cons, resizeAll_nil, List.foldl_cons, List.foldl_nil, BitVec.setWidth_eq,
    wordAddr]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_and, BitVec.getLsbD_append, BitVec.getLsbD_extractLsb]
  interval_cases i <;> simp

theorem mis_eq : v428 s rv = BitVec.ofBool (misaligned (wdOf (v422 s rv)) (v418 s rv)) := by
  simp only [v428, v427, v426, v425, v424, v423, v420, v419, orAll_cons, andAll_def, resizeAll_cons, resizeAll_nil,
    List.foldl_cons, List.foldl_nil, BitVec.setWidth_eq, ofBool_setWidth1, wdOf, misaligned]
  rcases a10_cases (v418 s rv) with ⟨ha, h0, h1⟩ | ⟨ha, h0, h1⟩ | ⟨ha, h0, h1⟩ | ⟨ha, h0, h1⟩ <;>
  by_cases w2 : v422 s rv = 2#2 <;> by_cases w1 : v422 s rv = 1#2 <;>
  simp_all [BitVec.extractLsb] <;>
  apply BitVec.eq_of_getLsbD_eq <;> intro i hi <;> (have : i = 0 := by omega) <;> subst this <;>
  simp_all [BitVec.getLsbD_extractLsb']

theorem bit1' (x : BitVec 1) : (x ≠ 0#1) = (x = 1#1) := by
  have h := x.isLt
  have : x.toNat = 0 ∨ x.toNat = 1 := by omega
  rcases this with h0 | h0
  · have : x = 0#1 := BitVec.eq_of_toNat_eq h0
    subst this; decide
  · have : x = 1#1 := BitVec.eq_of_toNat_eq h0
    subst this; decide

theorem a1_eq : v421 s rv = BitVec.ofBool ((v418 s rv).getLsbD 1) := by
  simp only [v421]; apply BitVec.eq_of_getLsbD_eq; intro i hi; have : i = 0 := by omega
  subst this; simp

theorem uns_eq : v430 s rv = BitVec.ofBool ((v146 s rv).getLsbD 2) := by
  simp only [v430]; apply BitVec.eq_of_getLsbD_eq; intro i hi; have : i = 0 := by omega
  subst this; simp

theorem strb_eq : v455 s rv = strobes (wdOf (v422 s rv)) (v418 s rv) := by
  simp only [v455, v454, v453, v452, v424, v423, v419, a1_eq, BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero,
    decide_eq_true_eq, wdOf, strobes]
  by_cases w2 : v422 s rv = 2#2 <;> by_cases w1 : v422 s rv = 1#2 <;> simp_all [BitVec.extractLsb]

theorem lmask_eq : v480 s rv = strobeMask (strobes (wdOf (v422 s rv)) (v418 s rv)) := by
  simp only [v480, v479, v478, v477, v476, v475, v474, v473, v472, v424, v423, v419, a1_eq, BitVec.setWidth_eq,
    ofBool_setWidth1, ofBool_ne_zero, decide_eq_true_eq, wdOf, strobes]
  rcases a10_cases (v418 s rv) with ⟨ha, h0, h1⟩ | ⟨ha, h0, h1⟩ | ⟨ha, h0, h1⟩ | ⟨ha, h0, h1⟩ <;>
  by_cases w2 : v422 s rv = 2#2 <;> by_cases w1 : v422 s rv = 1#2 <;> simp_all [BitVec.extractLsb] <;> decide

theorem rep8 (x : BitVec 8) :
    orAll 32 [⟨32, (orAll 32 [⟨8, x⟩]) <<< (24#6).toNat⟩, ⟨32, (orAll 32 [⟨8, x⟩]) <<< (16#6).toNat⟩,
      ⟨32, (orAll 32 [⟨8, x⟩]) <<< (8#6).toNat⟩, ⟨32, orAll 32 [⟨8, x⟩]⟩] = x ++ x ++ x ++ x := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [orAll_getLsbD, List.any_cons, List.any_nil, Bool.or_false, BitVec.getLsbD_setWidth,
    BitVec.getLsbD_shiftLeft, BitVec.getLsbD_append]
  interval_cases i <;> simp

theorem rep16 (x : BitVec 16) :
    orAll 32 [⟨32, (orAll 32 [⟨16, x⟩]) <<< (16#6).toNat⟩, ⟨32, orAll 32 [⟨16, x⟩]⟩] = x ++ x := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [orAll_getLsbD, List.any_cons, List.any_nil, Bool.or_false, BitVec.getLsbD_setWidth,
    BitVec.getLsbD_shiftLeft, BitVec.getLsbD_append]
  interval_cases i <;> simp

theorem drive_eq : v471 s rv = (match wdOf (v422 s rv) with
    | .w => v357 s rv
    | .h => (v357 s rv).extractLsb 15 0 ++ (v357 s rv).extractLsb 15 0
    | .b => (v357 s rv).extractLsb 7 0 ++ (v357 s rv).extractLsb 7 0 ++ (v357 s rv).extractLsb 7 0
        ++ (v357 s rv).extractLsb 7 0) := by
  simp only [v471, v470, v469, v468, v467, v466, v465, v464, v463, v462, v461, v460, v459, v458, v457, v456,
    v424, v423, BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero, decide_eq_true_eq, wdOf]
  rw [rep8, rep16]
  by_cases w2 : v422 s rv = 2#2 <;> by_cases w1 : v422 s rv = 1#2 <;> simp only [w2, w1, ↓reduceIte] <;> rfl

theorem lanes_eq : v481 s rv = Pico.lanes (wdOf (v422 s rv)) (v418 s rv) (v357 s rv) := by
  simp only [v481, andAll_def, resizeAll_cons, resizeAll_nil, List.foldl_cons, List.foldl_nil, BitVec.setWidth_eq,
    drive_eq, lmask_eq, Pico.lanes]
  cases wdOf (v422 s rv) <;> rfl

theorem ldv_eq : v451 s rv = loadVal (wdOf (v422 s rv)) ((v146 s rv).getLsbD 2) (v418 s rv) s.ld := by
  simp only [v451, v450, v449, v448, v447, v446, v445, v444, v443, v442, v441, v440, v439, v438, v437, v436, v435,
    v434, v433, v432, v431, v424, v423, v419, a1_eq, uns_eq, BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero,
    decide_eq_true_eq, wdOf, loadVal, orAll_one32]
  by_cases w2 : v422 s rv = 2#2 <;> by_cases w1 : v422 s rv = 1#2 <;> simp only [w2, w1, ↓reduceIte]
  all_goals first
    | rfl
    | (cases (v146 s rv).getLsbD 2 <;> simp [BitVec.extractLsb]; done)
    | (simp only [BitVec.extractLsb]
       rcases a10_cases (v418 s rv) with ⟨ha, h0, h1⟩ | ⟨ha, h0, h1⟩ | ⟨ha, h0, h1⟩ | ⟨ha, h0, h1⟩ <;>
       simp only [Nat.sub_zero, Nat.reduceAdd, ha, ↓reduceIte, BitVec.toNat_ofNat, Nat.reduceMod, Nat.reduceMul,
         BitVec.ofNat_eq_ofNat] <;>
       cases (v146 s rv).getLsbD 2 <;> simp only [Bool.false_eq_true, ↓reduceIte] <;>
       congr 1 <;> apply BitVec.eq_of_getLsbD_eq <;> intro i hi <;> interval_cases i <;>
       simp [BitVec.getLsbD_ushiftRight, BitVec.getLsbD_extractLsb'])

/-! ## Jump targets and their alignment -/

theorem not1 : ~~~(1#32) = 4294967294#32 := by decide

theorem tJALR_eq : v409 s rv = (v295 s rv + v193 s rv) &&& ~~~(1#32) := by
  simp [v409, v408, andAll_def, resizeAll_cons, resizeAll_nil, not1]

theorem misT_eq (t : BitVec 32) :
    (BitVec.ofBool (decide ((t.extractLsb' 0 2).setWidth 2 ≠ 0#2))).setWidth 1 = BitVec.ofBool (misTarget t) := by
  simp only [misTarget, BitVec.extractLsb, bne, BitVec.setWidth_eq, ofBool_setWidth1]
  cases h : (t.extractLsb' 0 2 == 0#2) <;> simp_all

theorem misJAL_eq : v412 s rv = BitVec.ofBool (misTarget (v407 s rv)) := by simp only [v412, v411]; exact misT_eq _
theorem misJALR_eq : v414 s rv = BitVec.ofBool (misTarget (v409 s rv)) := by simp only [v414, v413]; exact misT_eq _
theorem misBR_eq : v416 s rv = BitVec.ofBool (misTarget (v410 s rv)) := by simp only [v416, v415]; exact misT_eq _

theorem wsz_eq : v422 s rv = (v146 s rv).extractLsb 1 0 := by simp [v422, BitVec.extractLsb]

end LIFTRVSail.PicoCP
