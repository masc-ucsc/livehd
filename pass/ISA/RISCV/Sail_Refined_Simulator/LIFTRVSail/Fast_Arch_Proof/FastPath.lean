/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: every arm of the step

`stepF_spec`: one step of `Fast_Engine`, on the state's fields, satisfies `RSpec` for every state with the
invariant. It splits on the guard of the fast path, then on the decoded instruction, and uses the
lemma of each class; every other step is the slow path (`slowF_spec`).
-/
import LIFTRVSail.Fast_Arch_Proof.Store
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV Arch_Model

/-- One step of `Fast_Engine`, on the state's fields, is `Arch_Model`'s driver step on the view. -/
theorem stepF_spec (m : M) (h : Inv m) :
    RSpec m (stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  unfold stepF
  split
  next hg =>
    simp only [Bool.and_eq_true] at hg
    obtain ⟨hirq, hpc⟩ := hg
    have hspec := decode_spec (rd32 m.pages m.pc) (m.k.misa &&& 0x1000 != 0) _ rfl
    generalize fastDecode (rd32 m.pages m.pc) (m.k.misa &&& 0x1000 != 0) = d at hspec ⊢
    cases d with
    | slow => exact slowF_spec m h
    | add rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .ADD (· + ·) rtype_add h1 (by dec_rtype_tac h1 h2 h3)
    | sub rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .SUB (· - ·) rtype_sub h1 (by dec_rtype_tac h1 h2 h3)
    | sll rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .SLL (· <<< ·) rtype_sll h1 (by dec_rtype_tac h1 h2 h3)
    | slt rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .SLT (fun a b => if slt32 a b then 1 else 0) rtype_slt h1 (by dec_rtype_tac h1 h2 h3)
    | sltu rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .SLTU (fun a b => if a < b then 1 else 0) rtype_sltu h1 (by dec_rtype_tac h1 h2 h3)
    | xor rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .XOR (· ^^^ ·) rtype_xor h1 (by dec_rtype_tac h1 h2 h3)
    | srl rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .SRL (· >>> ·) rtype_srl h1 (by dec_rtype_tac h1 h2 h3)
    | sra rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .SRA sra32 rtype_sra h1 (by dec_rtype_tac h1 h2 h3)
    | or rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .OR (· ||| ·) rtype_or h1 (by dec_rtype_tac h1 h2 h3)
    | and rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_spec m h hirq hpc .AND (· &&& ·) rtype_and h1 (by dec_rtype_tac h1 h2 h3)
    | addi rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_spec m h hirq hpc .ADDI (· + ·) itype_addi h1 (by dec_itype_tac h1 h2)
    | slti rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_spec m h hirq hpc .SLTI (fun a b => if slt32 a b then 1 else 0) itype_slti h1 (by dec_itype_tac h1 h2)
    | sltiu rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_spec m h hirq hpc .SLTIU (fun a b => if a < b then 1 else 0) itype_sltiu h1 (by dec_itype_tac h1 h2)
    | xori rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_spec m h hirq hpc .XORI (· ^^^ ·) itype_xori h1 (by dec_itype_tac h1 h2)
    | ori rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_spec m h hirq hpc .ORI (· ||| ·) itype_ori h1 (by dec_itype_tac h1 h2)
    | andi rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_spec m h hirq hpc .ANDI (· &&& ·) itype_andi h1 (by dec_itype_tac h1 h2)
    | slli rd a sh =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact shift_spec m h hirq hpc .SLLI (· <<< ·) (fun a => shift_slli a _ _ rfl) h1 (by
        rw [← rs1_eq, ← rd_eq]; unfold ext_decode
        simp only [op_lit _ _ h1, f3_lit _ _ h2, hi6_zero _ h3, b25_zero _ h3]; rfl)
    | srli rd a sh =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact shift_spec m h hirq hpc .SRLI (· >>> ·) (fun a => shift_srli a _ _ rfl) h1 (by
        rw [← rs1_eq, ← rd_eq]; unfold ext_decode
        simp only [op_lit _ _ h1, f3_lit _ _ h2, hi6_zero _ h3, b25_zero _ h3]; rfl)
    | srai rd a sh =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact shift_spec m h hirq hpc .SRAI sra32 (fun a => shift_srai a _ _ rfl) h1 (by
        rw [← rs1_eq, ← rd_eq]; unfold ext_decode
        simp only [op_lit _ _ h1, f3_lit _ _ h2, hi6_srai _ h3, b25_srai _ h3]; rfl)
    | lui rd imm =>
      obtain ⟨h1, rfl, rfl⟩ := hspec
      exact utype_spec m h hirq hpc .LUI _ h1 (by decide) _ (immU_eq _) (by
        rw [← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1]; rfl)
    | auipc rd imm =>
      obtain ⟨h1, rfl, rfl⟩ := hspec
      exact utype_spec m h hirq hpc .AUIPC _ h1 (by decide) _ (by simp only [immU_eq, UInt32.toBitVec_add]) (by
        rw [← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1]; rfl)
    | beq a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .BTYPE
          ((rd32 m.pages m.pc).toBitVec.extractLsb 31 31 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 7 7 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 30 25 ++
            (rd32 m.pages m.pc).toBitVec.extractLsb 11 8 ++ 0#1)
          ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) .BEQ := by
        rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      have hc := taken_beq (rget m.x (rs1Of (rd32 m.pages m.pc))) (rget m.x (rs2Of (rd32 m.pages m.pc)))
      rw [← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs1Of_lt _),
        ← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs2Of_lt _)] at hc
      exact branch_case m h hirq hpc .BEQ _ _ _ h1 hdec _ (by rw [hc, Bool.decide_eq_true]) _ (by rw [← immB_eq, UInt32.toBitVec_add])
    | bne a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .BTYPE
          ((rd32 m.pages m.pc).toBitVec.extractLsb 31 31 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 7 7 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 30 25 ++
            (rd32 m.pages m.pc).toBitVec.extractLsb 11 8 ++ 0#1)
          ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) .BNE := by
        rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      have hc := taken_bne (rget m.x (rs1Of (rd32 m.pages m.pc))) (rget m.x (rs2Of (rd32 m.pages m.pc)))
      rw [← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs1Of_lt _),
        ← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs2Of_lt _)] at hc
      exact branch_case m h hirq hpc .BNE _ _ _ h1 hdec _ (by rw [hc, Bool.decide_eq_true]) _ (by rw [← immB_eq, UInt32.toBitVec_add])
    | blt a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .BTYPE
          ((rd32 m.pages m.pc).toBitVec.extractLsb 31 31 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 7 7 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 30 25 ++
            (rd32 m.pages m.pc).toBitVec.extractLsb 11 8 ++ 0#1)
          ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) .BLT := by
        rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      have hc := taken_blt (rget m.x (rs1Of (rd32 m.pages m.pc))) (rget m.x (rs2Of (rd32 m.pages m.pc)))
      rw [← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs1Of_lt _),
        ← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs2Of_lt _)] at hc
      exact branch_case m h hirq hpc .BLT _ _ _ h1 hdec _ (by rw [hc, Bool.decide_eq_true]) _ (by rw [← immB_eq, UInt32.toBitVec_add])
    | bge a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .BTYPE
          ((rd32 m.pages m.pc).toBitVec.extractLsb 31 31 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 7 7 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 30 25 ++
            (rd32 m.pages m.pc).toBitVec.extractLsb 11 8 ++ 0#1)
          ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) .BGE := by
        rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      have hc := taken_bge (rget m.x (rs1Of (rd32 m.pages m.pc))) (rget m.x (rs2Of (rd32 m.pages m.pc)))
      rw [← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs1Of_lt _),
        ← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs2Of_lt _)] at hc
      exact branch_case' m h hirq hpc .BGE _ _ _ h1 hdec _ (by rw [hc, Bool.decide_eq_true]) _ (by rw [← immB_eq, UInt32.toBitVec_add])
    | bltu a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .BTYPE
          ((rd32 m.pages m.pc).toBitVec.extractLsb 31 31 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 7 7 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 30 25 ++
            (rd32 m.pages m.pc).toBitVec.extractLsb 11 8 ++ 0#1)
          ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) .BLTU := by
        rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      have hc := taken_bltu (rget m.x (rs1Of (rd32 m.pages m.pc))) (rget m.x (rs2Of (rd32 m.pages m.pc)))
      rw [← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs1Of_lt _),
        ← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs2Of_lt _)] at hc
      exact branch_case m h hirq hpc .BLTU _ _ _ h1 hdec _ hc _ (by rw [← immB_eq, UInt32.toBitVec_add])
    | bgeu a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .BTYPE
          ((rd32 m.pages m.pc).toBitVec.extractLsb 31 31 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 7 7 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 30 25 ++
            (rd32 m.pages m.pc).toBitVec.extractLsb 11 8 ++ 0#1)
          ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) .BGEU := by
        rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      have hc := taken_bgeu (rget m.x (rs1Of (rd32 m.pages m.pc))) (rget m.x (rs2Of (rd32 m.pages m.pc)))
      rw [← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs1Of_lt _),
        ← rX_bits_view (preExec m) m.x h.xsize h.x0 rfl _ (rs2Of_lt _)] at hc
      exact branch_case' m h hirq hpc .BGEU _ _ _ h1 hdec _ hc _ (by rw [← immB_eq, UInt32.toBitVec_add])
    | jal rd imm =>
      obtain ⟨h1, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .JAL
          ((rd32 m.pages m.pc).toBitVec.extractLsb 31 31 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 19 12 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 20 20 ++
            (rd32 m.pages m.pc).toBitVec.extractLsb 30 25 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 24 21 ++ 0#1)
          ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) := by
        rw [← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1]; rfl
      dsimp only
      split
      · exact jal_spec m h hirq hpc _ _ (rdOf_lt _) h1 hdec _ (by rw [← immJ_eq, UInt32.toBitVec_add]) ‹_›
      · exact slowF_spec m h
    | jalr rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .JALR ((rd32 m.pages m.pc).toBitVec.extractLsb 31 20)
          ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) := by
        rw [← rs1_eq, ← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      dsimp only
      split
      · exact jalr_spec m h hirq hpc _ _ (rdOf_lt _) (rs1Of_lt _) h1 hdec ‹_›
      · exact slowF_spec m h
    | lb rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .LOAD ((rd32 m.pages m.pc).toBitVec.extractLsb 31 20)
          ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) false 1 := by
        rw [← rs1_eq, ← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      dsimp only
      split
      · rename_i hr
        obtain ⟨hm, hge, hok⟩ := ramOK_parts _ _ _ hr
        exact load_spec m h hirq hpc false 1 (by decide) h1 hdec (Nat.mod_one _) hge hok _ (by
          rw [readBytes_one, sext8_eq, rd8_view _ h.pages]; rfl)
      · exact slowF_spec m h
    | lbu rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .LOAD ((rd32 m.pages m.pc).toBitVec.extractLsb 31 20)
          ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) true 1 := by
        rw [← rs1_eq, ← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      dsimp only
      split
      · rename_i hr
        obtain ⟨hm, hge, hok⟩ := ramOK_parts _ _ _ hr
        exact load_spec m h hirq hpc true 1 (by decide) h1 hdec (Nat.mod_one _) hge hok _ (by
          rw [readBytes_one, UInt8.toBitVec_toUInt32, rd8_view _ h.pages]; rfl)
      · exact slowF_spec m h
    | lh rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .LOAD ((rd32 m.pages m.pc).toBitVec.extractLsb 31 20)
          ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) false 2 := by
        rw [← rs1_eq, ← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      dsimp only
      split
      · rename_i hr
        obtain ⟨hm, hge, hok⟩ := ramOK_parts _ _ _ hr
        exact load_spec m h hirq hpc false 2 (by decide) h1 hdec (mask1_mod2 _ hm) hge hok _ (by
          rw [readBytes_two, sext16_eq, rd16_view _ h.pages _ (mask1_mod2 _ hm)]; rfl)
      · exact slowF_spec m h
    | lhu rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .LOAD ((rd32 m.pages m.pc).toBitVec.extractLsb 31 20)
          ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) true 2 := by
        rw [← rs1_eq, ← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      dsimp only
      split
      · rename_i hr
        obtain ⟨hm, hge, hok⟩ := ramOK_parts _ _ _ hr
        exact load_spec m h hirq hpc true 2 (by decide) h1 hdec (mask1_mod2 _ hm) hge hok _ (by
          rw [readBytes_two, UInt16.toBitVec_toUInt32, rd16_view _ h.pages _ (mask1_mod2 _ hm)]; rfl)
      · exact slowF_spec m h
    | lw rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = .LOAD ((rd32 m.pages m.pc).toBitVec.extractLsb 31 20)
          ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5) false 4 := by
        rw [← rs1_eq, ← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      dsimp only
      split
      · rename_i hr
        obtain ⟨hm, hge, hok⟩ := ramOK_parts _ _ _ hr
        exact load_spec m h hirq hpc false 4 (by decide) h1 hdec (and3_mod4 _ hm) hge hok _ (by
          rw [readBytes_four, rd32_view _ h.pages _ (and3_mod4 _ hm)]; exact BitVec.signExtend_eq _)
      · exact slowF_spec m h
    | mul rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rr_spec m h hirq hpc _ (mulVal { high := false, signed_rs1 := true, signed_rs2 := true }) (· * ·) mul_mul h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        (execute_MUL_eq _ _ _ _ _)
    | mulh rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rr_spec m h hirq hpc _ (mulVal { high := true, signed_rs1 := true, signed_rs2 := true }) mulh32 mul_mulh h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        (execute_MUL_eq _ _ _ _ _)
    | mulhsu rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rr_spec m h hirq hpc _ (mulVal { high := true, signed_rs1 := true, signed_rs2 := false }) mulhsu32 mul_mulhsu h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        (execute_MUL_eq _ _ _ _ _)
    | mulhu rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rr_spec m h hirq hpc _ (mulVal { high := true, signed_rs1 := false, signed_rs2 := false }) mulhu32 mul_mulhu h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        (execute_MUL_eq _ _ _ _ _)
    | div rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rr_spec m h hirq hpc _ (divVal false) div32 div_div h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        (execute_DIV_eq _ _ _ _ _)
    | divu rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rr_spec m h hirq hpc _ (divVal true) divu32 div_divu h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        (execute_DIV_eq _ _ _ _ _)
    | rem rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rr_spec m h hirq hpc _ (remVal false) rem32 rem_rem h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        (execute_REM_eq _ _ _ _ _)
    | remu rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rr_spec m h hirq hpc _ (remVal true) remu32 rem_remu h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        (execute_REM_eq _ _ _ _ _)
    | fence => exact fence_spec m h hirq hpc hspec
    | sw a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
          .STORE ((rd32 m.pages m.pc).toBitVec.extractLsb 31 25 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 11 7)
            ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) 4 := by
        rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      dsimp only
      split
      · rename_i hr
        obtain ⟨hm, hge, hok⟩ := ramOK_parts _ _ _ hr
        exact store_spec m h hirq hpc 4 (by decide) h1 hdec (and3_mod4 _ hm) hge hok _ (pagesOK_wr32 _ h.pages _ (and3_mod4 _ hm) _) (by
          rw [viewMem_wr32 _ h.pages _ (and3_mod4 _ hm)]
          congr 1
          apply BitVec.eq_of_toNat_eq; simp [BitVec.extractLsb_toNat])
      · exact slowF_spec m h
    | sh a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
          .STORE ((rd32 m.pages m.pc).toBitVec.extractLsb 31 25 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 11 7)
            ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) 2 := by
        rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      dsimp only
      split
      · rename_i hr
        obtain ⟨hm, hge, hok⟩ := ramOK_parts _ _ _ hr
        exact store_spec m h hirq hpc 2 (by decide) h1 hdec (mask1_mod2 _ hm) hge hok _ (pagesOK_wr16 _ h.pages _ (mask1_mod2 _ hm) _) (by
          rw [viewMem_wr16 _ h.pages _ (mask1_mod2 _ hm)]
          congr 1)
      · exact slowF_spec m h
    | sb a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      have hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec =
          .STORE ((rd32 m.pages m.pc).toBitVec.extractLsb 31 25 ++ (rd32 m.pages m.pc).toBitVec.extractLsb 11 7)
            ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5) 1 := by
        rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl
      dsimp only
      split
      · rename_i hr
        obtain ⟨hm, hge, hok⟩ := ramOK_parts _ _ _ hr
        exact store_spec m h hirq hpc 1 (by decide) h1 hdec (Nat.mod_one _) hge hok _ (pagesOK_wr8 _ h.pages _ _) (by
          rw [viewMem_wr8 _ h.pages, writeBytes_one, byte0]
          congr 1
          apply BitVec.eq_of_toNat_eq; simp [BitVec.extractLsb_toNat, BitVec.extractLsb'_toNat])
      · exact slowF_spec m h
  next => exact slowF_spec m h

end LIFTRVSail.Fast_Arch_Proof
