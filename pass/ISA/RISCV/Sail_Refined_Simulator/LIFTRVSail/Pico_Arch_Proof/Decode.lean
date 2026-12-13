/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the pico profile is `Arch_Model`, the two decoders (milestone M3b, R1-L6)

For each opcode, the profile's `decode` and `Arch_Model`'s `ext_decode` (with `misa` = `misaPico`:
M off) give corresponding instructions, and the lemma of `Step.lean` for that kind proves
`StepGoal`. The cases follow funct3 and funct7. `step_goal` dispatches on the opcode.

Where the class `wordOK` matters:
- SYSTEM (`step_system`): the CSR instructions, MRET and WFI are left out; ECALL, EBREAK, SRET and
  every other SYSTEM word trap in both;
- MISC-MEM (`step_miscmem`): FENCE.I and its reserved forms (funct3 001) are left out; with funct3 000,
  `Arch_Model` gives FENCE, FENCE.TSO or a reserved fence, all no-ops like PicoRV32's FENCE, and the
  one illegal form (fm 1000, rs1 = rd = 0, not FENCE.TSO) is left out.
The M words (funct7 0000001) are illegal in both, as `misa.M` is 0.
-/
import LIFTRVSail.Pico_Arch_Proof.Step

namespace LIFTRVSail.Pico.ArchProof

open LIFT LIFTRV Arch_Model

/-- M is off on the pico platform. -/
theorem m_off (a : Machine) (h : a.csr.misa = misaPico) : currentlyEnabled a .Ext_M = false := by
  show (hartSupports .Ext_M && _get_Misa_M a.csr.misa == 1#1) = false
  rw [h]; decide

/-- Zmmul is off on the pico platform. -/
theorem zmmul_off (a : Machine) (h : a.csr.misa = misaPico) : currentlyEnabled a .Ext_Zmmul = false := by
  show (hartSupports .Ext_Zmmul || (hartSupports .Ext_M && _get_Misa_M a.csr.misa == 1#1)) = false
  rw [h]; decide

/-- The eight values of a funct3 field. -/
theorem bv3_cases (x : BitVec 3) :
    x = 0#3 ∨ x = 1#3 ∨ x = 2#3 ∨ x = 3#3 ∨ x = 4#3 ∨ x = 5#3 ∨ x = 6#3 ∨ x = 7#3 := by
  have := x.isLt
  simp only [BitVec.toNat_eq, BitVec.toNat_ofNat]
  omega

/-- PicoRV32's decoding of a word, from the field facts in the context. -/
macro "pico_dec_tac" : tactic =>
  `(tactic| (unfold decode; simp only [*, BitVec.reduceEq, ↓reduceIte, immI, immS, immB, immU]))
/-- `Arch_Model`'s decoding of a word, from the field facts in the context. -/
macro "pico_ext_tac" : tactic =>
  `(tactic| (unfold ext_decode; simp (config := { decide := true }) only [*, beq_iff_eq, BitVec.reduceEq, ↓reduceIte, Bool.false_eq_true]))

/-- LUI. -/
theorem step_lui (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hop : w.extractLsb 6 0 = 0b0110111#7) : StepGoal a :=
  G_lui a hI w hw h11 (w.extractLsb 11 7) (w.extractLsb 31 12) (by pico_dec_tac) (by pico_ext_tac)

/-- AUIPC. -/
theorem step_auipc (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hop : w.extractLsb 6 0 = 0b0010111#7) : StepGoal a :=
  G_auipc a hI w hw h11 (w.extractLsb 11 7) (w.extractLsb 31 12) (by pico_dec_tac) (by pico_ext_tac)

/-- JAL: `Arch_Model`'s J-immediate is the profile's (`immJ_arch`). -/
theorem step_jal (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hop : w.extractLsb 6 0 = 0b1101111#7) : StepGoal a :=
  G_jal a hI w hw h11 (w.extractLsb 11 7) (w.extractLsb 31 31 ++ w.extractLsb 19 12 ++ w.extractLsb 20 20 ++
      w.extractLsb 30 25 ++ w.extractLsb 24 21 ++ 0#1)
    (by unfold decode; simp only [hop, BitVec.reduceEq, ↓reduceIte]; rw [immJ_arch])
    (by pico_ext_tac) (by rw [BitVec.getLsbD_append]; simp)

/-- JALR (funct3 000); any other funct3 is illegal in both. -/
theorem step_jalr (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hop : w.extractLsb 6 0 = 0b1100111#7) : StepGoal a := by
  by_cases h3 : w.extractLsb 14 12 = 0#3
  · exact G_jalr a hI w hw h11 (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 31 20)
      (by pico_dec_tac) (by pico_ext_tac)
  · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)

/-- Any opcode the profile does not decode (and SYSTEM is handled apart): illegal in both. -/
theorem step_other (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2)
    (o1 : ¬ w.extractLsb 6 0 = 0b0110111#7) (o2 : ¬ w.extractLsb 6 0 = 0b0010111#7)
    (o3 : ¬ w.extractLsb 6 0 = 0b1101111#7) (o4 : ¬ w.extractLsb 6 0 = 0b1100111#7)
    (o5 : ¬ w.extractLsb 6 0 = 0b1100011#7) (o6 : ¬ w.extractLsb 6 0 = 0b0000011#7)
    (o7 : ¬ w.extractLsb 6 0 = 0b0100011#7) (o8 : ¬ w.extractLsb 6 0 = 0b0010011#7)
    (o9 : ¬ w.extractLsb 6 0 = 0b0110011#7) (o10 : ¬ w.extractLsb 6 0 = 0b0001111#7)
    (o11 : ¬ w.extractLsb 6 0 = 0b1110011#7) : StepGoal a := by
  refine G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) ?_ rfl (fun _ => rfl)
  unfold ext_decode
  simp only []

/-- The branches; funct3 010 and 011 are illegal in both. -/
theorem step_branch (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hop : w.extractLsb 6 0 = 0b1100011#7) : StepGoal a := by
  have hb0 : (w.extractLsb 31 31 ++ w.extractLsb 7 7 ++ w.extractLsb 30 25 ++ w.extractLsb 11 8 ++ 0#1 :
      BitVec 13).getLsbD 0 = false := by rw [BitVec.getLsbD_append]; simp
  rcases bv3_cases (w.extractLsb 14 12) with h3 | h3 | h3 | h3 | h3 | h3 | h3 | h3
  · exact G_branch a hI w hw h11 .beq .BEQ (fun _ _ => rfl) (w.extractLsb 19 15) (w.extractLsb 24 20) _ (by pico_dec_tac) (by pico_ext_tac) hb0
  · exact G_branch a hI w hw h11 .bne .BNE (fun _ _ => rfl) (w.extractLsb 19 15) (w.extractLsb 24 20) _ (by pico_dec_tac) (by pico_ext_tac) hb0
  · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
  · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
  · exact G_branch a hI w hw h11 .blt .BLT (fun _ _ => rfl) (w.extractLsb 19 15) (w.extractLsb 24 20) _ (by pico_dec_tac) (by pico_ext_tac) hb0
  · exact G_branch a hI w hw h11 .bge .BGE (fun x y => (taken_bge x y).symm) (w.extractLsb 19 15) (w.extractLsb 24 20) _ (by pico_dec_tac) (by pico_ext_tac) hb0
  · exact G_branch a hI w hw h11 .bltu .BLTU (fun _ _ => rfl) (w.extractLsb 19 15) (w.extractLsb 24 20) _ (by pico_dec_tac) (by pico_ext_tac) hb0
  · exact G_branch a hI w hw h11 .bgeu .BGEU (fun x y => (taken_bgeu x y).symm) (w.extractLsb 19 15) (w.extractLsb 24 20) _ (by pico_dec_tac) (by pico_ext_tac) hb0

/-- The loads; funct3 011, 110 and 111 are illegal in both (LWU and LD are RV64). -/
theorem step_load (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hop : w.extractLsb 6 0 = 0b0000011#7) : StepGoal a := by
  rcases bv3_cases (w.extractLsb 14 12) with h3 | h3 | h3 | h3 | h3 | h3 | h3 | h3
  · exact G_load a hI w hw h11 .b false (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 31 20) 1
      (.inl ⟨rfl, rfl⟩) (fun _ => rfl) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_load a hI w hw h11 .h false (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 31 20) 2
      (.inr (.inl ⟨rfl, rfl⟩)) (fun _ => rfl) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_load a hI w hw h11 .w false (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 31 20) 4
      (.inr (.inr ⟨rfl, rfl⟩)) (fun _ => rfl) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
  · exact G_load a hI w hw h11 .b true (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 31 20) 1
      (.inl ⟨rfl, rfl⟩) (fun h => absurd h (by decide)) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_load a hI w hw h11 .h true (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 31 20) 2
      (.inr (.inl ⟨rfl, rfl⟩)) (fun h => absurd h (by decide)) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
  · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)

/-- The stores; funct3 above 010 is illegal in both. -/
theorem step_store (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hns : noStoreNext a = true) (hop : w.extractLsb 6 0 = 0b0100011#7) :
    StepGoal a := by
  rcases bv3_cases (w.extractLsb 14 12) with h3 | h3 | h3 | h3 | h3 | h3 | h3 | h3
  · exact G_store a hI w hw h11 hns .b (w.extractLsb 19 15) (w.extractLsb 24 20)
      (w.extractLsb 31 25 ++ w.extractLsb 11 7) 1 (.inl ⟨rfl, rfl⟩) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_store a hI w hw h11 hns .h (w.extractLsb 19 15) (w.extractLsb 24 20)
      (w.extractLsb 31 25 ++ w.extractLsb 11 7) 2 (.inr (.inl ⟨rfl, rfl⟩)) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_store a hI w hw h11 hns .w (w.extractLsb 19 15) (w.extractLsb 24 20)
      (w.extractLsb 31 25 ++ w.extractLsb 11 7) 4 (.inr (.inr ⟨rfl, rfl⟩)) (by pico_dec_tac) (by pico_ext_tac)
  all_goals exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)

/-- SLT and SLTI: the signed comparison, 1 or 0. -/
theorem slt_val (x y : BitVec 32) : alu .slt x y = itypeVal .SLTI x y := by
  simp only [alu, itypeVal, bool_bits]; rfl
/-- SLTU and SLTIU: the unsigned comparison, 1 or 0. -/
theorem sltu_val (x y : BitVec 32) : alu .sltu x y = itypeVal .SLTIU x y := by
  simp only [alu, itypeVal, bool_bits]; rfl

/-- OP-IMM: the I-type ALU instructions and the immediate shifts (funct7 0000000, or 0100000 for SRAI). -/
theorem step_opimm (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hop : w.extractLsb 6 0 = 0b0010011#7) : StepGoal a := by
  have hf0 := shift_f7_0 w
  have hf20 := shift_f7_20 w
  have hsh := shamt_arch w
  unfold immI at hsh
  rcases bv3_cases (w.extractLsb 14 12) with h3 | h3 | h3 | h3 | h3 | h3 | h3 | h3
  · exact G_itype a hI w hw h11 .add .ADDI (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15)
      (w.extractLsb 31 20) (by pico_dec_tac) (by pico_ext_tac)
  · by_cases h7 : w.extractLsb 31 25 = 0#7
    · exact G_shift a hI w hw h11 .sll .SLLI (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15)
        (w.extractLsb 31 20) (w.extractLsb 25 20) hsh (by pico_dec_tac) (by pico_ext_tac)
    · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
  · exact G_itype a hI w hw h11 .slt .SLTI slt_val (w.extractLsb 11 7) (w.extractLsb 19 15)
      (w.extractLsb 31 20) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_itype a hI w hw h11 .sltu .SLTIU sltu_val (w.extractLsb 11 7) (w.extractLsb 19 15)
      (w.extractLsb 31 20) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_itype a hI w hw h11 .xor .XORI (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15)
      (w.extractLsb 31 20) (by pico_dec_tac) (by pico_ext_tac)
  · by_cases h7 : w.extractLsb 31 25 = 0#7
    · exact G_shift a hI w hw h11 .srl .SRLI (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15)
        (w.extractLsb 31 20) (w.extractLsb 25 20) hsh (by pico_dec_tac) (by pico_ext_tac)
    · by_cases h7' : w.extractLsb 31 25 = 0b0100000#7
      · exact G_shift a hI w hw h11 .sra .SRAI (fun x y => (sra_arch x _).symm) (w.extractLsb 11 7)
          (w.extractLsb 19 15) (w.extractLsb 31 20) (w.extractLsb 25 20) hsh (by pico_dec_tac) (by pico_ext_tac)
      · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
  · exact G_itype a hI w hw h11 .or .ORI (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15)
      (w.extractLsb 31 20) (by pico_dec_tac) (by pico_ext_tac)
  · exact G_itype a hI w hw h11 .and .ANDI (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15)
      (w.extractLsb 31 20) (by pico_dec_tac) (by pico_ext_tac)

/-- OP: funct7 0000000 and 0100000; the M words (0000001) and the others are illegal in both. -/
theorem step_op (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hop : w.extractLsb 6 0 = 0b0110011#7) : StepGoal a := by
  have hm := m_off a hI.misa
  have hz := zmmul_off a hI.misa
  by_cases h7 : w.extractLsb 31 25 = 0#7
  · rcases bv3_cases (w.extractLsb 14 12) with h3 | h3 | h3 | h3 | h3 | h3 | h3 | h3
    · exact G_rtype a hI w hw h11 .add .ADD (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
    · exact G_rtype a hI w hw h11 .sll .SLL (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
    · exact G_rtype a hI w hw h11 .slt .SLT (fun x y => slt_val x y) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
    · exact G_rtype a hI w hw h11 .sltu .SLTU (fun x y => sltu_val x y) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
    · exact G_rtype a hI w hw h11 .xor .XOR (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
    · exact G_rtype a hI w hw h11 .srl .SRL (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
    · exact G_rtype a hI w hw h11 .or .OR (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
    · exact G_rtype a hI w hw h11 .and .AND (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
  · by_cases h7' : w.extractLsb 31 25 = 0b0100000#7
    · rcases bv3_cases (w.extractLsb 14 12) with h3 | h3 | h3 | h3 | h3 | h3 | h3 | h3
      · exact G_rtype a hI w hw h11 .sub .SUB (fun _ _ => rfl) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
      · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
      · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
      · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
      · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
      · exact G_rtype a hI w hw h11 .sra .SRA (fun x y => (sra_arch x _).symm) (w.extractLsb 11 7) (w.extractLsb 19 15) (w.extractLsb 24 20) (by pico_dec_tac) (by pico_ext_tac)
      · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
      · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)
    · exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac; simp only [ite_self]) rfl (fun _ => rfl)

/-- MISC-MEM, in the class `wordOK`. -/
theorem step_miscmem (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hok : wordOK w = true) (hop : w.extractLsb 6 0 = 0b0001111#7) :
    StepGoal a := by
  have hwk := hok
  unfold wordOK at hwk
  simp only [hop, BitVec.reduceEq, ↓reduceIte] at hwk
  rcases bv3_cases (w.extractLsb 14 12) with h3 | h3 | h3 | h3 | h3 | h3 | h3 | h3
  · simp only [h3, BitVec.reduceEq, ↓reduceIte] at hwk
    have hx : isSpecial (ext_decode a w) = false ∧ ∀ m, execute m (ext_decode a w) = (RETIRE_SUCCESS, m) := by
      unfold ext_decode
      simp only [hop, h3, beq_self_eq_true, ↓reduceIte]
      split
      · exact ⟨rfl, fun _ => rfl⟩
      split
      · exact ⟨rfl, fun _ => rfl⟩
      split
      · exact ⟨rfl, fun _ => rfl⟩
      exfalso
      rename_i c1 c2 c3
      have hlt := w.isLt
      simp only [beq_eq_false_iff_ne, ne_eq,
        bne_eq_false_iff_eq, Bool.not_eq_eq_eq_not, Bool.not_true, Bool.and_eq_true, beq_iff_eq, bne_iff_ne,
        Bool.not_and, Bool.or_eq_true] at c1 c2 c3 hwk
      simp only [BitVec.toNat_eq, BitVec.extractLsb_toNat, Nat.shiftRight_eq_div_pow, BitVec.toNat_ofNat] at c1 c2 c3 hwk h3 hop
      omega
    exact G_fence a hI w hw h11 _ (by pico_dec_tac) rfl hx.1 hx.2
  · simp only [h3, ↓reduceIte, Bool.false_eq_true] at hwk
  all_goals exact G_trap a hI w hw h11 (.ILLEGAL w) (by pico_dec_tac) (by pico_ext_tac) rfl (fun _ => rfl)

/-- SYSTEM, in the class `wordOK`: every word left traps in both. -/
theorem step_system (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hok : wordOK w = true) (hop : w.extractLsb 6 0 = 0b1110011#7) :
    StepGoal a := by
  have hwk := hok
  unfold wordOK at hwk
  simp only [hop, ↓reduceIte, Bool.and_eq_true, beq_iff_eq, bne_iff_ne, ne_eq] at hwk
  have hx : isSpecial (ext_decode a w) = false ∧ ∀ b, isRetire (execute (m0 a b) (ext_decode a w)).1 = false := by
    simp only [execute_eq_hand]
    unfold ext_decode
    simp only [hop]
    split
    · exact ⟨rfl, fun _ => rfl⟩
    split
    · rename_i c; simp only [beq_iff_eq] at c; exact absurd c hwk.1.2
    split
    · refine ⟨rfl, fun b => ?_⟩
      show isRetire (execute_SRET (m0 a b)).1 = false
      unfold execute_SRET; cases (m0 a b).priv <;> rfl
    split
    · exact ⟨rfl, fun _ => rfl⟩
    split
    · rename_i c; simp only [beq_iff_eq] at c; exact absurd c hwk.2
    split
    · exact ⟨rfl, fun _ => rfl⟩
    rename_i c; exact absurd hwk.1.1 (by simpa using c)
  exact G_trap a hI w hw h11 _ (by pico_dec_tac) rfl hx.1 hx.2

/-- **The step from a machine with the invariant, in the pico class**: the three facts of `step_eq`.
The word's opcode selects the lemma. -/
theorem step_goal (a : Machine) (hI : ArchInv a) (hok : stepOK a = true) : StepGoal a := by
  simp only [stepOK, Bool.and_eq_true] at hok
  obtain ⟨hwo, hns⟩ := hok
  by_cases h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2
  · generalize hw : rd32 a.mem a.pc = w at h11 hwo
    by_cases o1 : w.extractLsb 6 0 = 0b0110111#7
    · exact step_lui a hI w hw h11 o1
    by_cases o2 : w.extractLsb 6 0 = 0b0010111#7
    · exact step_auipc a hI w hw h11 o2
    by_cases o3 : w.extractLsb 6 0 = 0b1101111#7
    · exact step_jal a hI w hw h11 o3
    by_cases o4 : w.extractLsb 6 0 = 0b1100111#7
    · exact step_jalr a hI w hw h11 o4
    by_cases o5 : w.extractLsb 6 0 = 0b1100011#7
    · exact step_branch a hI w hw h11 o5
    by_cases o6 : w.extractLsb 6 0 = 0b0000011#7
    · exact step_load a hI w hw h11 o6
    by_cases o7 : w.extractLsb 6 0 = 0b0100011#7
    · exact step_store a hI w hw h11 hns o7
    by_cases o8 : w.extractLsb 6 0 = 0b0010011#7
    · exact step_opimm a hI w hw h11 o8
    by_cases o9 : w.extractLsb 6 0 = 0b0110011#7
    · exact step_op a hI w hw h11 o9
    by_cases o10 : w.extractLsb 6 0 = 0b0001111#7
    · exact step_miscmem a hI w hw h11 hwo o10
    by_cases o11 : w.extractLsb 6 0 = 0b1110011#7
    · exact step_system a hI w hw h11 hwo o11
    exact step_other a hI w hw h11 o1 o2 o3 o4 o5 o6 o7 o8 o9 o10 o11
  · exact G_rvc a hI h11

end LIFTRVSail.Pico.ArchProof
