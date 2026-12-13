/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the pico profile is `Arch_Model`, word-level facts (milestone M3b, R1-L6)

The facts of words and bytes the step proof uses, each proved one bit or one byte at a time (no
SAT solver):
- jump targets: bit 0 of every target is 0, so PicoRV32's misaligned target (`misTarget`, bits 1..0
  not 0) is `Arch_Model`'s (`jump_to`: bit 1 set, with C off); JALR's cleared bit 0;
- the immediates `Arch_Model`'s decoder assembles are the profile's (`immJ`, `immU`, shift amounts);
- branch conditions and the ALU values;
- loads: `check_misaligned` is `misaligned`, and the bytes `readBytes` reads are the lane `loadVal`
  takes from the word;
- stores: the strobes and lanes `wr32` writes are the bytes `writeBytes` writes;
- the memory map on the pico platform for `vmem_read` and `vmem_write`.
-/
import LIFTRVSail.Pico_Arch_Proof.Base

namespace LIFTRVSail.Pico.ArchProof

open LIFT LIFTRV Arch_Model

/-! ## Jump targets -/

/-- With bit 0 clear, a target is misaligned for PicoRV32 exactly when bit 1 is set. -/
theorem misTarget_iff (t : BitVec 32) (h0 : t.getLsbD 0 = false) : misTarget t = t.getLsbD 1 := by
  rw [getLsbD_div] at h0 ⊢
  simp only [Nat.pow_zero, Nat.div_one, decide_eq_false_iff_not] at h0
  have e := lo2_toNat t
  unfold misTarget
  cases h : (t.extractLsb 1 0 != 0#2) <;> simp only [bne_iff_ne, ne_eq, bne_eq_false_iff_eq, BitVec.toNat_eq, e,
    BitVec.toNat_ofNat, Nat.zero_mod] at h <;> (symm; simp only [decide_eq_true_eq, decide_eq_false_iff_not, Nat.pow_one]) <;>
    omega

/-- A 4-aligned base plus an even offset is even. -/
theorem add_bit0 (x y : BitVec 32) (hx : x.toNat % 4 = 0) (hy : y.getLsbD 0 = false) :
    (x + y).getLsbD 0 = false := by
  rw [getLsbD_div] at hy ⊢
  simp only [Nat.pow_zero, Nat.div_one, decide_eq_false_iff_not] at hy ⊢
  rw [BitVec.toNat_add]; omega

/-- Bits 0 and 1 clear: 4-aligned. -/
theorem align4_of_bits (t : BitVec 32) (h0 : t.getLsbD 0 = false) (h1 : t.getLsbD 1 = false) :
    t.toNat % 4 = 0 := by
  rw [getLsbD_div] at h0 h1
  simp only [Nat.pow_zero, Nat.div_one, Nat.pow_one, decide_eq_false_iff_not] at h0 h1
  omega

/-- Sign extension keeps bit 0. -/
theorem signExtend_bit0 {n : Nat} (x : BitVec n) (hn : 0 < n) : (x.signExtend 32).getLsbD 0 = x.getLsbD 0 := by
  rw [BitVec.getLsbD_signExtend]; simp [hn]

/-- JALR's target: `updateSubrange` clears bit 0. -/
theorem clear0 (y : BitVec 32) : updateSubrange y 0 0 0#1 = y &&& ~~~1#32 := by
  unfold updateSubrange
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  bits32 i hi <;> bitsimp

/-- JALR's target has bit 0 clear. -/
theorem clear0_bit0 (y : BitVec 32) : (y &&& ~~~1#32).getLsbD 0 = false := by
  simp

/-- `jump_to` with C off: a target with bit 1 set faults, any other is taken. -/
theorem jump_to_pico (m : Machine) (hm : m.csr.misa = misaPico) (t : BitVec 32) :
    jump_to m t = if t.getLsbD 1 then (.Memory_Exception t .E_Fetch_Addr_Align, m)
      else (.Retire_Success, set_next_pc m t) := by
  unfold jump_to
  rw [zca_off m hm, Fast_Arch_Proof.access_of _ _ (by decide)]
  cases t.getLsbD 1 <;> rfl

/-! ## Immediates -/

/-- The J-immediate `Arch_Model` assembles, sign-extended, is the profile's. -/
theorem immJ_arch (w : BitVec 32) :
    immJ w = (w.extractLsb 31 31 ++ w.extractLsb 19 12 ++ w.extractLsb 20 20 ++ w.extractLsb 30 25 ++
      w.extractLsb 24 21 ++ 0#1 : BitVec 21).signExtend 32 := by
  unfold immJ
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  bits32 i hi <;> bitsimp

/-- The U-immediate `Arch_Model` assembles is the profile's. -/
theorem immU_arch (w : BitVec 32) : immU w = (w.extractLsb 31 12 ++ 0x000#12 : BitVec 32).signExtend 32 :=
  (BitVec.signExtend_eq _).symm

/-- The shift amount of an immediate shift. -/
theorem shamt_arch (w : BitVec 32) :
    ((w.extractLsb 25 20 : BitVec 6).extractLsb 4 0 : BitVec 5) = (immI w).extractLsb 4 0 := by
  unfold immI
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  have : i < 5 := hi
  rcases (by omega : i = 0 ∨ i = 1 ∨ i = 2 ∨ i = 3 ∨ i = 4) with h | h | h | h | h <;> subst h <;> bitsimp

/-- The funct7 test of an immediate shift: bits 31..26 and bit 25. -/
theorem shift_f7_0 (w : BitVec 32) :
    (w.extractLsb 31 26 == 0b000000#6 && access (w.extractLsb 25 20 : BitVec 6) 5 == 0#1) =
      decide (w.extractLsb 31 25 = 0#7) := by
  rw [Fast_Arch_Proof.access_of _ _ (by decide), BitVec.getLsbD_extractLsb, getLsbD_div]
  have := w.isLt
  rw [Bool.eq_iff_iff]
  simp only [Bool.and_eq_true, beq_iff_eq, BitVec.toNat_eq, BitVec.extractLsb_toNat, BitVec.toNat_ofNat,
    Nat.shiftRight_eq_div_pow, decide_eq_true_eq]
  cases h : decide (w.toNat / 2 ^ (20 + 5) % 2 = 1) <;> simp only [decide_eq_true_eq, decide_eq_false_iff_not] at h <;>
    simp (config := { decide := true }) <;> omega

/-- The funct7 test of SRAI. -/
theorem shift_f7_20 (w : BitVec 32) :
    (w.extractLsb 31 26 == 0b010000#6 && access (w.extractLsb 25 20 : BitVec 6) 5 == 0#1) =
      decide (w.extractLsb 31 25 = 0b0100000#7) := by
  rw [Fast_Arch_Proof.access_of _ _ (by decide), BitVec.getLsbD_extractLsb, getLsbD_div]
  have := w.isLt
  rw [Bool.eq_iff_iff]
  simp only [Bool.and_eq_true, beq_iff_eq, BitVec.toNat_eq, BitVec.extractLsb_toNat, BitVec.toNat_ofNat,
    Nat.shiftRight_eq_div_pow, decide_eq_true_eq]
  cases h : decide (w.toNat / 2 ^ (20 + 5) % 2 = 1) <;> simp only [decide_eq_true_eq, decide_eq_false_iff_not] at h <;>
    simp (config := { decide := true }) <;> omega

/-! ## Branch conditions and ALU values -/

/-- `execute_BTYPE` with its condition named `archTaken`. -/
theorem execute_BTYPE_eq (m : Machine) (imm : BitVec 13) (rs2 rs1 : regidx) (op : bop) :
    execute m (.BTYPE imm rs2 rs1 op) =
      if archTaken op (rX_bits m rs1) (rX_bits m rs2) then jump_to m (m.pc + imm.signExtend 32)
      else (RETIRE_SUCCESS, m) := by
  simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_BTYPE archTaken; cases op <;> rfl

/-- BGE: not less than, signed. -/
theorem taken_bge (a b : BitVec 32) : archTaken .BGE a b = brTaken .bge a b := by
  unfold archTaken brTaken BitVec.slt
  cases h : decide (a.toInt < b.toInt) <;> simp only [decide_eq_true_eq, decide_eq_false_iff_not] at h <;>
    simp <;> omega

/-- BGEU: not less than, unsigned. -/
theorem taken_bgeu (a b : BitVec 32) : archTaken .BGEU a b = brTaken .bgeu a b := by
  unfold archTaken brTaken BitVec.ult
  cases h : decide (a.toNat < b.toNat) <;> simp only [decide_eq_true_eq, decide_eq_false_iff_not] at h <;>
    simp <;> omega

/-- Sail's comparison result, widened to a word. -/
theorem bool_bits (c : Bool) : (bool_to_bits c).zeroExtend 32 = if c then 1#32 else 0#32 := by
  cases c <;> rfl

/-- Sail's arithmetic shift by a 5-bit amount is `sshiftRight`. -/
theorem sra_arch (a : BitVec 32) (s : BitVec 5) : shift_bits_right_arith a s = a.sshiftRight s.toNat :=
  Fast_Arch_Proof.shift_right_arith_eq a s.toNat (by have := s.isLt; omega)

/-! ## Bytes of a word

The tactics `pico_bits8` and `pico_bits16` split a goal on a bit index into its positions.
`pico_byte_tac` proves an equality of bytes one bit at a time, with the strobe masks evaluated. -/

theorem lt8_cases (i : Nat) (h : i < 8) : i = 0 ∨ i = 1 ∨ i = 2 ∨ i = 3 ∨ i = 4 ∨ i = 5 ∨ i = 6 ∨ i = 7 := by omega
macro "pico_bits8" i:ident hi:ident : tactic => `(tactic| (rcases lt8_cases $i $hi with h|h|h|h|h|h|h|h <;> subst h))
/-- The masks of the strobe values PicoRV32 uses. -/
theorem strobeMask_15 : strobeMask 0b1111#4 = 0xFFFFFFFF#32 := by decide
theorem strobeMask_3 : strobeMask 0b0011#4 = 0x0000FFFF#32 := by decide
theorem strobeMask_12 : strobeMask 0b1100#4 = 0xFFFF0000#32 := by decide
theorem strobeMask_1 : strobeMask 0b0001#4 = 0x000000FF#32 := by decide
theorem strobeMask_2 : strobeMask 0b0010#4 = 0x0000FF00#32 := by decide
theorem strobeMask_4 : strobeMask 0b0100#4 = 0x00FF0000#32 := by decide
theorem strobeMask_8 : strobeMask 0b1000#4 = 0xFF000000#32 := by decide
theorem lt16_cases (i : Nat) (h : i < 16) : i = 0 ∨ i = 1 ∨ i = 2 ∨ i = 3 ∨ i = 4 ∨ i = 5 ∨ i = 6 ∨ i = 7 ∨
    i = 8 ∨ i = 9 ∨ i = 10 ∨ i = 11 ∨ i = 12 ∨ i = 13 ∨ i = 14 ∨ i = 15 := by omega
macro "pico_bits16" i:ident hi:ident : tactic =>
  `(tactic| (rcases lt16_cases $i $hi with h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h <;> subst h))
/-- One byte, bit by bit, with the strobe masks evaluated. -/
macro "pico_byte_tac" : tactic => `(tactic| (
    apply BitVec.eq_of_getLsbD_eq
    intro i hi
    try simp only [strobeMask_15, strobeMask_3, strobeMask_12, strobeMask_1, strobeMask_2, strobeMask_4, strobeMask_8]
    pico_bits8 i hi <;> bitsimp))


/-- One byte read by `Arch_Model`. -/
theorem readBytes_one (m : Mem) (k : Nat) : readBytes m 1 k = m k := by
  apply BitVec.eq_of_toNat_eq; simp [readBytes, BitVec.toNat_append]

/-- Two bytes read by `Arch_Model`, little-endian. -/
theorem readBytes_two (m : Mem) (k : Nat) : readBytes m 2 k = m (k + 1) ++ m k := by
  apply BitVec.eq_of_toNat_eq; simp [readBytes, BitVec.toNat_append]

/-- The high half of a word. -/
theorem word_hi16 (b3 b2 b1 b0 : BitVec 8) : (b3 ++ b2 ++ b1 ++ b0).extractLsb 31 16 = b3 ++ b2 := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  pico_bits16 i hi <;> bitsimp

/-- The low half of a word. -/
theorem word_lo16 (b3 b2 b1 b0 : BitVec 8) : (b3 ++ b2 ++ b1 ++ b0).extractLsb 15 0 = b1 ++ b0 := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  pico_bits16 i hi <;> bitsimp


/-- The byte `k` of a word, as `loadVal` selects it. -/
theorem word_byte (b3 b2 b1 b0 : BitVec 8) (k : Nat) (hk : k < 4) :
    ((b3 ++ b2 ++ b1 ++ b0) >>> (k * 8)).extractLsb 7 0 =
      if k = 0 then b0 else if k = 1 then b1 else if k = 2 then b2 else b3 := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  rcases (by omega : k = 0 ∨ k = 1 ∨ k = 2 ∨ k = 3) with h | h | h | h <;> subst h <;>
    pico_bits8 i hi <;> bitsimp

/-! ## Loads -/

theorem misaligned_b (ea : BitVec 32) : check_misaligned ea 1 = misaligned .b ea := by
  simp [check_misaligned, plat_enable_misaligned_access, is_aligned_vaddr, misaligned, Nat.mod_one]

/-- A halfword access is misaligned at an odd address. -/
theorem misaligned_h (ea : BitVec 32) : check_misaligned ea 2 = misaligned .h ea := by
  simp only [check_misaligned, plat_enable_misaligned_access, is_aligned_vaddr, misaligned, getLsbD_div]
  cases h : decide (ea.toNat / 2 ^ 0 % 2 = 1) <;> simp only [decide_eq_true_eq, decide_eq_false_iff_not] at h <;>
    simp <;> omega

/-- A word access is misaligned unless its low two bits are 0. -/
theorem misaligned_w (ea : BitVec 32) : check_misaligned ea 4 = misaligned .w ea := by
  simp only [check_misaligned, plat_enable_misaligned_access, is_aligned_vaddr, misaligned]
  have e := lo2_toNat ea
  cases h : (ea.extractLsb 1 0 != 0#2) <;> simp only [bne_iff_ne, ne_eq, bne_eq_false_iff_eq, BitVec.toNat_eq, e,
    BitVec.toNat_ofNat, Nat.zero_mod] at h <;> simp <;> omega

/-- The access widths of the two models: `Arch_Model`'s byte count and PicoRV32's width. A word load is
signed in `Arch_Model`'s decoding (LW), and its sign does not matter. -/
def WidthRel (width : Nat) (wd : Width) : Prop := (width = 1 ∧ wd = .b) ∨ (width = 2 ∧ wd = .h) ∨ (width = 4 ∧ wd = .w)

/-- `check_misaligned` is PicoRV32's `misaligned`. -/
theorem misaligned_of (ea : BitVec 32) (width : Nat) (wd : Width) (hw : WidthRel width wd) :
    check_misaligned ea width = misaligned wd ea := by
  rcases hw with ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩
  · exact misaligned_b ea
  · exact misaligned_h ea
  · exact misaligned_w ea

/-- A word load reads the word. -/
theorem load_w (m : Mem) (ea : BitVec 32) (h : ea.toNat % 4 = 0) :
    extend_value false (readBytes m 4 ea.toNat) = loadVal .w false ea (rd32 m (wordAddr ea)) := by
  rw [wordAddr_of ea h, rd32_readBytes]
  exact BitVec.signExtend_eq _

/-- A halfword load reads the half of the word its address selects. -/
theorem load_h (m : Mem) (ea : BitVec 32) (u : Bool) (h : ea.toNat % 2 = 0) :
    extend_value u (readBytes m 2 ea.toNat) = loadVal .h u ea (rd32 m (wordAddr ea)) := by
  have hw := wordAddr_toNat ea
  have hb := getLsbD_div ea 1
  simp only [Nat.pow_one] at hb
  dsimp only [loadVal, extend_value, rd32]
  rw [readBytes_two]
  cases e : ea.getLsbD 1
  · rw [e] at hb
    have : (wordAddr ea).toNat = ea.toNat := by simp only [Bool.false_eq, decide_eq_false_iff_not] at hb; omega
    simp only [Bool.false_eq_true, ↓reduceIte, word_lo16, this]
  · rw [e] at hb
    have : (wordAddr ea).toNat = ea.toNat - 2 := by simp only [Bool.true_eq, decide_eq_true_eq] at hb; omega
    have e3 : ea.toNat - 2 + 3 = ea.toNat + 1 := by simp only [Bool.true_eq, decide_eq_true_eq] at hb; omega
    have e2 : ea.toNat - 2 + 2 = ea.toNat := by simp only [Bool.true_eq, decide_eq_true_eq] at hb; omega
    simp only [↓reduceIte, word_hi16, this, e3, e2]

/-- A byte load reads the byte of the word its address selects. -/
theorem load_b (m : Mem) (ea : BitVec 32) (u : Bool) :
    extend_value u (readBytes m 1 ea.toNat) = loadVal .b u ea (rd32 m (wordAddr ea)) := by
  have hw := wordAddr_toNat ea
  have hk := lo2_toNat ea
  dsimp only [loadVal, extend_value, rd32]
  rw [readBytes_one, hk, word_byte _ _ _ _ _ (by omega)]
  have e : (wordAddr ea).toNat + ea.toNat % 4 = ea.toNat := by omega
  rcases (by omega : ea.toNat % 4 = 0 ∨ ea.toNat % 4 = 1 ∨ ea.toNat % 4 = 2 ∨ ea.toNat % 4 = 3) with h | h | h | h <;>
    rw [h] at e <;> simp only [h, ↓reduceIte, Nat.reduceEqDiff, e] <;> simp only [Nat.add_zero] at e <;> rw [e]

/-- **A load reads what PicoRV32's lane selection gives** (an aligned access). -/
theorem load_val (m : Mem) (ea : BitVec 32) (width : Nat) (wd : Width) (u : Bool) (hw : WidthRel width wd)
    (hu : width = 4 → u = false) (hal : ea.toNat % width = 0) :
    extend_value u (readBytes m width ea.toNat) = loadVal wd u ea (rd32 m (wordAddr ea)) := by
  rcases hw with ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩
  · exact load_b m ea u
  · exact load_h m ea u hal
  · rw [hu rfl]; exact load_w m ea hal

/-! ## Stores -/

theorem extract_extract {n : Nat} (v : BitVec n) (s m t k : Nat) (h : t + k ≤ m) :
    (v.extractLsb' s m).extractLsb' t k = v.extractLsb' (s + t) k := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_extractLsb', hi, decide_true, Bool.true_and, show t + i < m by omega, Nat.add_assoc]

/-- `writeBytes` of a word, byte by byte. -/
theorem writeBytes_four (mem : LIFT.Mem) (a : Nat) (v : BitVec 32) :
    writeBytes mem a 4 v = (((mem.write a (v.extractLsb' 0 8)).write (a + 1) (v.extractLsb' 8 8)).write (a + 2)
      (v.extractLsb' 16 8)).write (a + 3) (v.extractLsb' 24 8) := by
  simp only [writeBytes]
  rw [extract_extract _ _ _ _ _ (by decide), extract_extract _ _ _ _ _ (by decide),
    extract_extract _ _ _ _ _ (by decide), extract_extract _ _ _ _ _ (by decide),
    extract_extract _ _ _ _ _ (by decide), extract_extract _ _ _ _ _ (by decide)]

/-- `writeBytes` of a halfword, byte by byte. -/
theorem writeBytes_two (mem : LIFT.Mem) (a : Nat) (v : BitVec 16) :
    writeBytes mem a 2 v = (mem.write a (v.extractLsb' 0 8)).write (a + 1) (v.extractLsb' 8 8) := by
  simp only [writeBytes]
  rw [extract_extract _ _ _ _ _ (by decide)]

/-- `writeBytes` of a byte. -/
theorem writeBytes_one (mem : LIFT.Mem) (a : Nat) (v : BitVec 8) :
    writeBytes mem a 1 v = mem.write a (v.extractLsb' 0 8) := rfl

/-- A request with strobes writes with `wr32`. -/
theorem applyReq_store (m : Mem) (q : Req) (h : q.wstrb ≠ 0#4) : applyReq m q = wr32 m q.addr q.wstrb q.wdata := by
  unfold applyReq; split
  · exact absurd ‹_› h
  · rfl

/-- `wr32` on a word address `W`, byte by byte. -/
macro "pico_wr32_tac" W:term : tactic => `(tactic| (
    funext k
    unfold wr32 LIFT.Mem.write
    by_cases h0 : k = $W <;> by_cases h1 : k = $W + 1 <;> by_cases h2 : k = $W + 2 <;> by_cases h3 : k = $W + 3 <;>
      simp (config := { decide := true }) only [h0, h1, h2, h3, true_and, false_and, and_true, and_false, ↓reduceIte] <;>
      first | rfl | (exfalso; omega) | simp))

/-- `wr32` with each strobe value PicoRV32 uses, byte by byte. -/
theorem wr32_15 (m : Mem) (wa : BitVec 32) (d : BitVec 32) (W : Nat) (hW : wa.toNat = W) :
    wr32 m wa 0b1111#4 d = (((m.write W (d.extractLsb 7 0)).write (W + 1) (d.extractLsb 15 8)).write (W + 2)
      (d.extractLsb 23 16)).write (W + 3) (d.extractLsb 31 24) := by subst hW; pico_wr32_tac wa.toNat
theorem wr32_3 (m : Mem) (wa : BitVec 32) (d : BitVec 32) (W : Nat) (hW : wa.toNat = W) :
    wr32 m wa 0b0011#4 d = (m.write W (d.extractLsb 7 0)).write (W + 1) (d.extractLsb 15 8) := by subst hW; pico_wr32_tac wa.toNat
theorem wr32_12 (m : Mem) (wa : BitVec 32) (d : BitVec 32) (W : Nat) (hW : wa.toNat = W) :
    wr32 m wa 0b1100#4 d = (m.write (W + 2) (d.extractLsb 23 16)).write (W + 3) (d.extractLsb 31 24) := by
  subst hW; pico_wr32_tac wa.toNat
theorem wr32_1 (m : Mem) (wa : BitVec 32) (d : BitVec 32) (W : Nat) (hW : wa.toNat = W) :
    wr32 m wa 0b0001#4 d = m.write W (d.extractLsb 7 0) := by subst hW; pico_wr32_tac wa.toNat
theorem wr32_2 (m : Mem) (wa : BitVec 32) (d : BitVec 32) (W : Nat) (hW : wa.toNat = W) :
    wr32 m wa 0b0010#4 d = m.write (W + 1) (d.extractLsb 15 8) := by subst hW; pico_wr32_tac wa.toNat
theorem wr32_4 (m : Mem) (wa : BitVec 32) (d : BitVec 32) (W : Nat) (hW : wa.toNat = W) :
    wr32 m wa 0b0100#4 d = m.write (W + 2) (d.extractLsb 23 16) := by subst hW; pico_wr32_tac wa.toNat
theorem wr32_8 (m : Mem) (wa : BitVec 32) (d : BitVec 32) (W : Nat) (hW : wa.toNat = W) :
    wr32 m wa 0b1000#4 d = m.write (W + 3) (d.extractLsb 31 24) := by subst hW; pico_wr32_tac wa.toNat

/-- A word store writes the word. -/
theorem store_w (m : Mem) (ea : BitVec 32) (h : ea.toNat % 4 = 0) (v : BitVec 32) :
    applyReq m ⟨false, wordAddr ea, strobes .w ea, lanes .w ea v⟩ =
      writeBytes m ea.toNat 4 ((v.extractLsb (4 * 8 - 1) 0).setWidth (8 * 4)) := by
  rw [applyReq_store _ _ (by show (0b1111#4 : BitVec 4) ≠ 0#4; decide)]
  show wr32 m (wordAddr ea) 0b1111#4 (v &&& strobeMask 0b1111#4) = _
  rw [wr32_15 _ _ _ ea.toNat (by rw [wordAddr_of ea h]), writeBytes_four]
  have b0 : (v &&& strobeMask 0b1111#4).extractLsb 7 0 = ((v.extractLsb (4 * 8 - 1) 0).setWidth (8 * 4) : BitVec 32).extractLsb' 0 8 := by pico_byte_tac
  have b1 : (v &&& strobeMask 0b1111#4).extractLsb 15 8 = ((v.extractLsb (4 * 8 - 1) 0).setWidth (8 * 4) : BitVec 32).extractLsb' 8 8 := by pico_byte_tac
  have b2 : (v &&& strobeMask 0b1111#4).extractLsb 23 16 = ((v.extractLsb (4 * 8 - 1) 0).setWidth (8 * 4) : BitVec 32).extractLsb' 16 8 := by pico_byte_tac
  have b3 : (v &&& strobeMask 0b1111#4).extractLsb 31 24 = ((v.extractLsb (4 * 8 - 1) 0).setWidth (8 * 4) : BitVec 32).extractLsb' 24 8 := by pico_byte_tac
  rw [b0, b1, b2, b3]

/-- A halfword store writes the two bytes its address selects. -/
theorem store_h (m : Mem) (ea : BitVec 32) (h : ea.toNat % 2 = 0) (v : BitVec 32) :
    applyReq m ⟨false, wordAddr ea, strobes .h ea, lanes .h ea v⟩ =
      writeBytes m ea.toNat 2 ((v.extractLsb (2 * 8 - 1) 0).setWidth (8 * 2)) := by
  have hw := wordAddr_toNat ea
  have hb := getLsbD_div ea 1
  simp only [Nat.pow_one] at hb
  rw [writeBytes_two]
  simp only [strobes, lanes]
  cases e : ea.getLsbD 1
  · rw [e] at hb
    have hW : (wordAddr ea).toNat = ea.toNat := by simp only [Bool.false_eq, decide_eq_false_iff_not] at hb; omega
    simp only [Bool.false_eq_true, ↓reduceIte]
    rw [applyReq_store _ _ (by show (0b0011#4 : BitVec 4) ≠ 0#4; decide)]
    dsimp only
    rw [wr32_3 _ _ _ ea.toNat hW]
    have b0 : ((v.extractLsb 15 0 ++ v.extractLsb 15 0) &&& strobeMask 0b0011#4).extractLsb 7 0 = ((v.extractLsb (2 * 8 - 1) 0).setWidth (8 * 2) : BitVec 16).extractLsb' 0 8 := by pico_byte_tac
    have b1 : ((v.extractLsb 15 0 ++ v.extractLsb 15 0) &&& strobeMask 0b0011#4).extractLsb 15 8 = ((v.extractLsb (2 * 8 - 1) 0).setWidth (8 * 2) : BitVec 16).extractLsb' 8 8 := by pico_byte_tac
    rw [b0, b1]
  · rw [e] at hb
    have hW : (wordAddr ea).toNat + 2 = ea.toNat := by simp only [Bool.true_eq, decide_eq_true_eq] at hb; omega
    simp only [↓reduceIte]
    rw [applyReq_store _ _ (by show (0b1100#4 : BitVec 4) ≠ 0#4; decide)]
    dsimp only
    rw [wr32_12 _ _ _ (ea.toNat - 2) (by omega), show ea.toNat - 2 + 2 = ea.toNat by omega,
      show ea.toNat - 2 + 3 = ea.toNat + 1 by omega]
    have b0 : ((v.extractLsb 15 0 ++ v.extractLsb 15 0) &&& strobeMask 0b1100#4).extractLsb 23 16 = ((v.extractLsb (2 * 8 - 1) 0).setWidth (8 * 2) : BitVec 16).extractLsb' 0 8 := by pico_byte_tac
    have b1 : ((v.extractLsb 15 0 ++ v.extractLsb 15 0) &&& strobeMask 0b1100#4).extractLsb 31 24 = ((v.extractLsb (2 * 8 - 1) 0).setWidth (8 * 2) : BitVec 16).extractLsb' 8 8 := by pico_byte_tac
    rw [b0, b1]

/-- A byte store writes the byte its address selects. -/
theorem store_b (m : Mem) (ea : BitVec 32) (v : BitVec 32) :
    applyReq m ⟨false, wordAddr ea, strobes .b ea, lanes .b ea v⟩ =
      writeBytes m ea.toNat 1 ((v.extractLsb (1 * 8 - 1) 0).setWidth (8 * 1)) := by
  have hw := wordAddr_toNat ea
  have hk := lo2_toNat ea
  rw [writeBytes_one]
  simp only [strobes, lanes]
  rcases (by omega : ea.toNat % 4 = 0 ∨ ea.toNat % 4 = 1 ∨ ea.toNat % 4 = 2 ∨ ea.toNat % 4 = 3) with j | j | j | j
  · have ej : ea.extractLsb 1 0 = 0#2 := by apply BitVec.eq_of_toNat_eq; rw [hk, j]; rfl
    rw [ej, show (0b0001#4 <<< (0#2 : BitVec 2) : BitVec 4) = 0b0001#4 by decide,
      applyReq_store _ _ (by show (0b0001#4 : BitVec 4) ≠ 0#4; decide)]
    dsimp only
    rw [wr32_1 _ _ _ ea.toNat (by omega)]
    congr 1; pico_byte_tac
  · have ej : ea.extractLsb 1 0 = 1#2 := by apply BitVec.eq_of_toNat_eq; rw [hk, j]; rfl
    rw [ej, show (0b0001#4 <<< (1#2 : BitVec 2) : BitVec 4) = 0b0010#4 by decide,
      applyReq_store _ _ (by show (0b0010#4 : BitVec 4) ≠ 0#4; decide)]
    dsimp only
    rw [wr32_2 _ _ _ (ea.toNat - 1) (by omega), show ea.toNat - 1 + 1 = ea.toNat by omega]
    congr 1; pico_byte_tac
  · have ej : ea.extractLsb 1 0 = 2#2 := by apply BitVec.eq_of_toNat_eq; rw [hk, j]; rfl
    rw [ej, show (0b0001#4 <<< (2#2 : BitVec 2) : BitVec 4) = 0b0100#4 by decide,
      applyReq_store _ _ (by show (0b0100#4 : BitVec 4) ≠ 0#4; decide)]
    dsimp only
    rw [wr32_4 _ _ _ (ea.toNat - 2) (by omega), show ea.toNat - 2 + 2 = ea.toNat by omega]
    congr 1; pico_byte_tac
  · have ej : ea.extractLsb 1 0 = 3#2 := by apply BitVec.eq_of_toNat_eq; rw [hk, j]; rfl
    rw [ej, show (0b0001#4 <<< (3#2 : BitVec 2) : BitVec 4) = 0b1000#4 by decide,
      applyReq_store _ _ (by show (0b1000#4 : BitVec 4) ≠ 0#4; decide)]
    dsimp only
    rw [wr32_8 _ _ _ (ea.toNat - 3) (by omega), show ea.toNat - 3 + 3 = ea.toNat by omega]
    congr 1; pico_byte_tac

/-- **A store writes what PicoRV32's strobes and lanes give** (an aligned access). -/
theorem store_mem (m : Mem) (ea : BitVec 32) (width : Nat) (wd : Width) (v : BitVec 32) (hw : WidthRel width wd)
    (hal : ea.toNat % width = 0) :
    applyReq m ⟨false, wordAddr ea, strobes wd ea, lanes wd ea v⟩ =
      writeBytes m ea.toNat width ((v.extractLsb (width * 8 - 1) 0).setWidth (8 * width)) := by
  rcases hw with ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩
  · exact store_b m ea v
  · exact store_h m ea hal v
  · exact store_w m ea hal v

/-- The bytes of a store leave the word at `t` alone when they are elsewhere. -/
theorem rd32_writeBytes_other (m : Mem) (ea n : Nat) (d : BitVec (8 * n)) (t : BitVec 32)
    (h : ea + n ≤ t.toNat ∨ t.toNat + 4 ≤ ea) : rd32 (writeBytes m ea n d) t = rd32 m t := by
  unfold rd32
  rw [Fast_Arch_Proof.writeBytes_other _ _ _ _ _ (by omega), Fast_Arch_Proof.writeBytes_other _ _ _ _ _ (by omega),
    Fast_Arch_Proof.writeBytes_other _ _ _ _ _ (by omega), Fast_Arch_Proof.writeBytes_other _ _ _ _ _ (by omega)]

/-- An aligned access of 1, 2 or 4 bytes stays inside its word. -/
theorem in_word (ea : BitVec 32) (width : Nat) (hw : width = 1 ∨ width = 2 ∨ width = 4) (hal : ea.toNat % width = 0) :
    (wordAddr ea).toNat ≤ ea.toNat ∧ ea.toNat + width ≤ (wordAddr ea).toNat + 4 := by
  rw [wordAddr_toNat]; rcases hw with rfl | rfl | rfl <;> omega

/-- A store whose word is not the word at `t` (4-aligned) leaves the word at `t` alone. -/
theorem rd32_store_other (m : Mem) (ea : BitVec 32) (width : Nat) (hw : width = 1 ∨ width = 2 ∨ width = 4)
    (hal : ea.toNat % width = 0) (d : BitVec (8 * width)) (t : BitVec 32) (ht : t.toNat % 4 = 0)
    (hne : wordAddr ea ≠ wordAddr t) : rd32 (writeBytes m ea.toNat width d) t = rd32 m t := by
  apply rd32_writeBytes_other
  have h1 := in_word ea width hw hal
  have h2 := wordAddr_toNat ea
  have h3 : (wordAddr ea).toNat ≠ t.toNat := by
    intro e; apply hne; rw [wordAddr_of t ht]; exact BitVec.eq_of_toNat_eq e
  omega

/-! ## The data accesses on the pico platform -/

theorem aligned_of (ea : BitVec 32) (width : Nat) (h : check_misaligned ea width = false) : ea.toNat % width = 0 := by
  simpa [check_misaligned, plat_enable_misaligned_access, is_aligned_vaddr] using h

/-- `vmem_read` of an access of 1, 2 or 4 bytes on the pico platform, without HTIF: the misalignment
check, then RAM. -/
theorem vmem_read_pico (m : Machine) (hp : m.plat = Platform.pico) (hh : m.htif.tohost_base = none)
    (rs : regidx) (off : BitVec 32) (width : Nat) (hw : width = 1 ∨ width = 2 ∨ width = 4) :
    vmem_read m rs off width .Read =
      if check_misaligned (ext_data_get_addr m rs off) width then
        .Err (.Memory_Exception (ext_data_get_addr m rs off) .E_Load_Addr_Align)
      else .Ok (readBytes m.mem width (ext_data_get_addr m rs off).toNat) := by
  unfold vmem_read
  dsimp only
  split
  · rfl
  · rename_i hal
    have hal' := aligned_of _ _ (by simpa using hal)
    have hlt := (ext_data_get_addr m rs off).isLt
    rw [Fast_Arch_Proof.translateAddr_eq]; dsimp only
    rw [mem_read_pico m hp hh _ _ _ (by rw [toNat_ze34]; rcases hw with rfl | rfl | rfl <;> omega), toNat_ze34]

/-- `vmem_write` of an access of 1, 2 or 4 bytes on the pico platform, without HTIF: the misalignment
check, then RAM. -/
theorem vmem_write_pico (m : Machine) (hp : m.plat = Platform.pico) (hh : m.htif.tohost_base = none)
    (rs : regidx) (off : BitVec 32) (width : Nat) (hw : width = 1 ∨ width = 2 ∨ width = 4) (d : BitVec (8 * width)) :
    vmem_write m rs off width d .Write =
      if check_misaligned (ext_data_get_addr m rs off) width then
        (.Err (.Memory_Exception (ext_data_get_addr m rs off) .E_SAMO_Addr_Align), m)
      else (.Ok true, { m with mem := writeBytes m.mem (ext_data_get_addr m rs off).toNat width d }) := by
  unfold vmem_write
  dsimp only
  split
  · rfl
  · rename_i hal
    have hal' := aligned_of _ _ (by simpa using hal)
    have hlt := (ext_data_get_addr m rs off).isLt
    unfold vmem_write_addr mem_write_value
    rw [Fast_Arch_Proof.translateAddr_eq]; dsimp only
    rw [checked_mem_write_pico m hp hh _ _ (by rw [toNat_ze34]; rcases hw with rfl | rfl | rfl <;> omega)]
    simp only [write_ram, toNat_ze34, Bool.and_self]

end LIFTRVSail.Pico.ArchProof
