/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: every arm of the step

`stepF_spec`: one step of `Fast_Engine`, on the state's fields, satisfies `RSpec` for every state with the invariant.
It splits on the fast path's guards, then on the decoded instruction: for each arm, the decoder's facts
(`DecSpec.lean`: the path's fields, `ext_decode`'s instruction and its term) and the lemma of its shape
(`Rtype.lean`, `Branch.lean`, `Load.lean`, `Store.lean`) with the arm's value (`Alu.lean`); every other step, and an
arm whose own guard fails (a jump target, a load's or store's address), is the slow path (`slowF_spec`).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Store

set_option linter.unusedSimpArgs false
set_option maxHeartbeats 1000000

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFT.ISem LIFTRV64Sail.ISem LIFTRV LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

theorem beq_bv (a b : UInt64) : (a == b) = (a.toBitVec == b.toBitVec) := LIFT.ISem.u64_beq a b

/-- **One step of `Fast_Engine`, on the state's fields, is `RV64_Arch_Model`'s driver step on the view**, and keeps the
invariant. -/
theorem stepF_spec (m : M) (h : Inv m) :
    RSpec m (stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  unfold stepF stepFK
  dsimp only
  split
  next hg =>
    simp only [Bool.and_eq_true, beq_iff_eq] at hg
    obtain ⟨hirq, hal⟩ := hg
    split
    next hpc =>
      have hspec := decode_spec (wordAt m) m.k.hot.misaM _ rfl
      have hm : m.k.hot.misaM = true → RV64_Arch_Model.currentlyEnabled (view m).1 .Ext_M = true := by
        intro hx; rw [h.hot] at hx; exact hx
      generalize fastDecode (rd32 m.pages (xlF m.k.hot m.pages m.pc).toUInt32) m.k.hot.misaM = d at hspec ⊢
      cases d with
      | slow => exact slowF_spec m h
      | fence => exact fence_arm m h hirq hal hpc hspec
      | lui rd imm =>
        obtain ⟨h1, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_utype (view m).1 _ _ h1 _ sem_LUI (.inl ⟨rfl, rfl, rfl⟩)
        exact u_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl _
          (fun _ imm => (imm ++ 0#12).signExtend 64) (fun _ _ _ => rfl) (sx_immU _)
      | auipc rd imm =>
        obtain ⟨h1, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_utype (view m).1 _ _ h1 _ sem_AUIPC (.inr ⟨rfl, rfl, rfl⟩)
        exact u_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl _
          (fun pc imm => pc + (imm ++ 0#12).signExtend 64) (fun _ _ _ => rfl)
          (by rw [UInt64.toBitVec_add, sx_immU])
      | jal rd imm =>
        obtain ⟨h1, rfl, rfl⟩ := hspec
        exact jal_arm m h hirq hal hpc h1
      | jalr rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        exact jalr_arm m h hirq hal hpc h1 h2
      | beq a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BEQ (.inl ⟨rfl, rfl, rfl⟩)
        have hl := low_of_op _ _ h1 (by decide)
        dsimp only
        split
        next hc => exact br_taken m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => A == B) run_BEQ
                    (by rw [← beq_bv]; exact hc)
        next hc => exact br_not m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => A == B) run_BEQ
                    (by rw [← beq_bv]; simpa using hc)
      | bne a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BNE (.inr (.inl ⟨rfl, rfl, rfl⟩))
        have hl := low_of_op _ _ h1 (by decide)
        dsimp only
        split
        next hc => exact br_taken m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => !(A == B)) run_BNE
                    (by rw [← beq_bv]; exact hc)
        next hc => exact br_not m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => !(A == B)) run_BNE
                    (by rw [← beq_bv]; simpa using hc)
      | blt a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BLT (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        have hl := low_of_op _ _ h1 (by decide)
        dsimp only
        split
        next hc => exact br_taken m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => A.slt B) run_BLT
                    (by rw [← slt64_eq]; exact hc)
        next hc => exact br_not m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => A.slt B) run_BLT
                    (by rw [← slt64_eq]; simpa using hc)
      | bge a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BGE (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))
        have hl := low_of_op _ _ h1 (by decide)
        dsimp only
        split
        next hc => exact br_not m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => !(A.slt B)) run_BGE
                    (by rw [← slt64_eq]; simpa using hc)
        next hc => exact br_taken m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => !(A.slt B)) run_BGE
                    (by rw [← slt64_eq]; simpa using hc)
      | bltu a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BLTU
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))))
        have hl := low_of_op _ _ h1 (by decide)
        dsimp only
        split
        next hc => exact br_taken m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => A.ult B) run_BLTU
                    (by rw [← ult64_eq]; simpa using hc)
        next hc => exact br_not m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => A.ult B) run_BLTU
                    (by rw [← ult64_eq]; simpa using hc)
      | bgeu a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BGEU
          (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩)))))
        have hl := low_of_op _ _ h1 (by decide)
        dsimp only
        split
        next hc => exact br_not m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => !(A.ult B)) run_BGEU
                    (by rw [← ult64_eq]; simpa using hc)
        next hc => exact br_taken m h hirq hal hpc hl _ _ hdec hsem rfl (fun A B => !(A.ult B)) run_BGEU
                    (by rw [← ult64_eq]; simpa using hc)
      | lb rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LB (.inl ⟨rfl, rfl, rfl, rfl⟩)
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 1 (.inl ⟨rfl, rfl⟩) hr
          exact load_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 1 0 (.inl ⟨rfl, rfl⟩) _
            run_LB hr _ (ld_val_lb m.pages h.pages m.k.a.mem _ ha.2.2)
        next => exact slowF_spec m h
      | lh rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LH (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 2 (.inr (.inl ⟨rfl, rfl⟩)) hr
          exact load_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 2 1
            (.inr (.inl ⟨rfl, rfl⟩)) _ run_LH hr _ (ld_val_lh m.pages h.pages m.k.a.mem _ ha.2.2 ha.1)
        next => exact slowF_spec m h
      | lw rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LW (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 4 (.inr (.inr (.inl ⟨rfl, rfl⟩))) hr
          exact load_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 4 3
            (.inr (.inr (.inl ⟨rfl, rfl⟩))) _ run_LW hr _ (ld_val_lw m.pages h.pages m.k.a.mem _ ha.2.2 ha.1)
        next => exact slowF_spec m h
      | ld rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LD
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 8 (.inr (.inr (.inr ⟨rfl, rfl⟩))) hr
          exact load_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 8 7
            (.inr (.inr (.inr ⟨rfl, rfl⟩))) _ run_LD hr _ (ld_val_ld m.pages h.pages m.k.a.mem _ ha.2.2 ha.1)
        next => exact slowF_spec m h
      | lbu rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LBU
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))))
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 1 (.inl ⟨rfl, rfl⟩) hr
          exact load_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 1 0 (.inl ⟨rfl, rfl⟩) _
            run_LBU hr _ (ld_val_lbu m.pages h.pages m.k.a.mem _ ha.2.2)
        next => exact slowF_spec m h
      | lhu rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LHU
          (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))))
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 2 (.inr (.inl ⟨rfl, rfl⟩)) hr
          exact load_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 2 1
            (.inr (.inl ⟨rfl, rfl⟩)) _ run_LHU hr _ (ld_val_lhu m.pages h.pages m.k.a.mem _ ha.2.2 ha.1)
        next => exact slowF_spec m h
      | lwu rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LWU
          (.inr (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩))))))
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 4 (.inr (.inr (.inl ⟨rfl, rfl⟩))) hr
          exact load_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 4 3
            (.inr (.inr (.inl ⟨rfl, rfl⟩))) _ run_LWU hr _ (ld_val_lwu m.pages h.pages m.k.a.mem _ ha.2.2 ha.1)
        next => exact slowF_spec m h
      | sb a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_store (view m).1 _ h1 _ h2 _ sem_SB (.inl ⟨rfl, rfl, rfl⟩)
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 1 (.inl ⟨rfl, rfl⟩) hr
          have hm := st_mem_sb m.pages h.pages m.k.a.mem _ (rget m.x (rs2R (wordAt m))) ha.2.2
          exact store_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 1 0 (.inl ⟨rfl, rfl⟩) _
            run_SB hr _ hm.1 hm.2
        next => exact slowF_spec m h
      | sh a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_store (view m).1 _ h1 _ h2 _ sem_SH (.inr (.inl ⟨rfl, rfl, rfl⟩))
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 2 (.inr (.inl ⟨rfl, rfl⟩)) hr
          have hm := st_mem_sh m.pages h.pages m.k.a.mem _ (rget m.x (rs2R (wordAt m))) ha.2.2 ha.1
          exact store_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 2 1
            (.inr (.inl ⟨rfl, rfl⟩)) _ run_SH hr _ hm.1 hm.2
        next => exact slowF_spec m h
      | sw a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_store (view m).1 _ h1 _ h2 _ sem_SW (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 4 (.inr (.inr (.inl ⟨rfl, rfl⟩))) hr
          have hm := st_mem_sw m.pages h.pages m.k.a.mem _ (rget m.x (rs2R (wordAt m))) ha.2.2 ha.1
          exact store_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 4 3
            (.inr (.inr (.inl ⟨rfl, rfl⟩))) _ run_SW hr _ hm.1 hm.2
        next => exact slowF_spec m h
      | sd a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_store (view m).1 _ h1 _ h2 _ sem_SD (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩)))
        dsimp only
        split
        next hr =>
          have ha := ramOK_al _ _ _ 8 (.inr (.inr (.inr ⟨rfl, rfl⟩))) hr
          have hm := st_mem_sd m.pages h.pages m.k.a.mem _ (rget m.x (rs2R (wordAt m))) ha.2.2 ha.1
          exact store_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl 8 7
            (.inr (.inr (.inr ⟨rfl, rfl⟩))) _ run_SD hr _ hm.1 hm.2
        next => exact slowF_spec m h
      | addi rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_ADDI (.inl ⟨rfl, rfl, rfl⟩)
        exact ri_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (fun a i => a + sx i)
          (fun A imm => A + imm.signExtend 64) (fun _ _ _ _ => rfl) (fun _ => by rw [UInt64.toBitVec_add, sx_immI])
      | slti rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_SLTI (.inr (.inl ⟨rfl, rfl, rfl⟩))
        exact ri_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a i => if slt64 a (sx i) then 1 else 0)
          (fun A imm => (BitVec.ofBool (A.slt (imm.signExtend 64))).setWidth 64) (fun _ _ _ _ => rfl)
          (fun _ => by rw [slt_eq, sx_immI])
      | sltiu rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_SLTIU (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        exact ri_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a i => if a < sx i then 1 else 0)
          (fun A imm => (BitVec.ofBool (A.ult (imm.signExtend 64))).setWidth 64) (fun _ _ _ _ => rfl)
          (fun _ => by rw [sltu_eq, sx_immI])
      | xori rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_XORI (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))
        exact ri_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (fun a i => a ^^^ sx i)
          (fun A imm => A ^^^ imm.signExtend 64) (fun _ _ _ _ => rfl) (fun _ => by rw [UInt64.toBitVec_xor, sx_immI])
      | ori rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_ORI
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))))
        exact ri_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (fun a i => a ||| sx i)
          (fun A imm => A ||| imm.signExtend 64) (fun _ _ _ _ => rfl) (fun _ => by rw [UInt64.toBitVec_or, sx_immI])
      | andi rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_ANDI
          (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩)))))
        exact ri_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (fun a i => a &&& sx i)
          (fun A imm => A &&& imm.signExtend 64) (fun _ _ _ _ => rfl) (fun _ => by rw [UInt64.toBitVec_and, sx_immI])
      | slli rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shift (view m).1 _ h1 _ _ h2 h3 _ sem_SLLI (.inl ⟨rfl, rfl, rfl, rfl⟩)
        exact sh6_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (fun a s => a <<< s.toUInt64)
          (fun A s => A <<< (s.extractLsb' 0 6)) (fun _ _ _ _ => rfl) (fun a => slli_eq a _)
      | srli rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shift (view m).1 _ h1 _ _ h2 h3 _ sem_SRLI (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        exact sh6_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (fun a s => a >>> s.toUInt64)
          (fun A s => A >>> (s.extractLsb' 0 6)) (fun _ _ _ _ => rfl) (fun a => srli_eq a _)
      | srai rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shift (view m).1 _ h1 _ _ h2 h3 _ sem_SRAI (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩))
        exact sh6_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a s => sra64 a s.toUInt64) (fun A s => A.sshiftRight (s.extractLsb' 0 6).toNat) (fun _ _ _ _ => rfl)
          (fun a => srai_eq a _)
      | add rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_ADD (.inl ⟨rfl, rfl, rfl, rfl⟩)
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (· + ·) (· + ·)
          (fun _ _ _ _ => rfl) (fun _ _ => UInt64.toBitVec_add)
      | sll rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_SLL (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (· <<< ·)
          (fun A B => A <<< (B.extractLsb' 0 6)) (fun _ _ _ _ => rfl) shl64_eq
      | slt rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_SLT (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => if slt64 a b then 1 else 0) (fun A B => (BitVec.ofBool (A.slt B)).setWidth 64)
          (fun _ _ _ _ => rfl) slt_eq
      | sltu rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_SLTU
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => if a < b then 1 else 0) (fun A B => (BitVec.ofBool (A.ult B)).setWidth 64)
          (fun _ _ _ _ => rfl) sltu_eq
      | xor rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_XOR
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (· ^^^ ·) (· ^^^ ·)
          (fun _ _ _ _ => rfl) UInt64.toBitVec_xor
      | srl rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_SRL
          (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (· >>> ·)
          (fun A B => A >>> (B.extractLsb' 0 6)) (fun _ _ _ _ => rfl) shr64_eq
      | or rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_OR
          (.inr (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (· ||| ·) (· ||| ·)
          (fun _ _ _ _ => rfl) UInt64.toBitVec_or
      | and rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_AND
          (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (· &&& ·) (· &&& ·)
          (fun _ _ _ _ => rfl) UInt64.toBitVec_and
      | sub rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_SUB
          (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))))))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (· - ·) (· - ·)
          (fun _ _ _ _ => rfl) (fun _ _ => UInt64.toBitVec_sub)
      | sra rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h2 h3 _ sem_SRA
          (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩)))))))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl sra64
          (fun A B => A.sshiftRight (B.extractLsb' 0 6).toNat) (fun _ _ _ _ => rfl) sra64_eq'
      | mul rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MUL (.inl ⟨rfl, rfl, rfl⟩)
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (· * ·) (· * ·)
          (fun _ _ _ _ => rfl) (fun _ _ => UInt64.toBitVec_mul)
      | mulh rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MULH (.inr (.inl ⟨rfl, rfl, rfl⟩))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl mulh64 LIFT.ISem.mulhss
          (fun _ _ _ _ => rfl) mulh_eq
      | mulhsu rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MULHSU (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl mulhsu64 LIFT.ISem.mulhsu
          (fun _ _ _ _ => rfl) mulhsu_eq
      | mulhu rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MULHU
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl mulhu64 LIFT.ISem.mulhuu
          (fun _ _ _ _ => rfl) mulhu_eq
      | div rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_DIV
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl div64
          (fun A B => if B == 0#64 then 18446744073709551615#64 else A.sdiv B) (fun _ _ _ _ => rfl) div64_eq
      | divu rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_DIVU
          (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl divu64
          (fun A B => if B == 0#64 then 18446744073709551615#64 else A / B) (fun _ _ _ _ => rfl) divu64_eq
      | rem rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_REM
          (.inr (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl rem64
          (fun A B => A.srem B) (fun _ _ _ _ => rfl) rem64_eq
      | remu rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_REMU
          (.inr (.inr (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩)))))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl remu64
          (fun A B => A % B) (fun _ _ _ _ => rfl) remu64_eq
      | addiw rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_addiw (view m).1 _ h1 h2
        exact ri_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl (fun a i => sx (a.toUInt32 + i))
          (fun A imm => ((A + imm.signExtend 64).extractLsb' 0 32).signExtend 64) (fun _ _ _ _ => rfl)
          (fun a => addiw_eq a _)
      | slliw rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shiftw (view m).1 _ h1 _ _ h2 h3 _ sem_SLLIW (.inl ⟨rfl, rfl, rfl, rfl⟩)
        exact sh5_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a s => sx (a.toUInt32 <<< s)) (fun A s => ((A.extractLsb' 0 32) <<< s).signExtend 64)
          (fun _ _ _ _ => rfl) (fun a => slliw_eq a _)
      | srliw rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shiftw (view m).1 _ h1 _ _ h2 h3 _ sem_SRLIW (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        exact sh5_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a s => sx (a.toUInt32 >>> s)) (fun A s => ((A.extractLsb' 0 32) >>> s).signExtend 64)
          (fun _ _ _ _ => rfl) (fun a => srliw_eq a _)
      | sraiw rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shiftw (view m).1 _ h1 _ _ h2 h3 _ sem_SRAIW (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩))
        exact sh5_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a s => sx (sra32 a.toUInt32 s)) (fun A s => ((A.extractLsb' 0 32).sshiftRight s.toNat).signExtend 64)
          (fun _ _ _ _ => rfl) (fun a => sraiw_eq a _)
      | addw rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h2 h3 _ sem_ADDW (.inl ⟨rfl, rfl, rfl, rfl⟩)
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (a.toUInt32 + b.toUInt32)) (fun A B => (A.extractLsb' 0 32 + B.extractLsb' 0 32).signExtend 64)
          (fun _ _ _ _ => rfl) addw_eq
      | sllw rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h2 h3 _ sem_SLLW (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (a.toUInt32 <<< b.toUInt32))
          (fun A B => ((A.extractLsb' 0 32) <<< ((B.extractLsb' 0 32).extractLsb' 0 5)).signExtend 64)
          (fun _ _ _ _ => rfl) sllw_eq
      | srlw rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h2 h3 _ sem_SRLW (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (a.toUInt32 >>> b.toUInt32))
          (fun A B => ((A.extractLsb' 0 32) >>> ((B.extractLsb' 0 32).extractLsb' 0 5)).signExtend 64)
          (fun _ _ _ _ => rfl) srlw_eq
      | subw rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h2 h3 _ sem_SUBW
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (a.toUInt32 - b.toUInt32)) (fun A B => (A.extractLsb' 0 32 - B.extractLsb' 0 32).signExtend 64)
          (fun _ _ _ _ => rfl) subw_eq
      | sraw rd a b =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h2 h3 _ sem_SRAW
          (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (sra32 a.toUInt32 b.toUInt32))
          (fun A B => ((A.extractLsb' 0 32).sshiftRight ((B.extractLsb' 0 32).extractLsb' 0 5).toNat).signExtend 64)
          (fun _ _ _ _ => rfl) sraw_eq
      | mulw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MULW (.inl ⟨rfl, rfl, rfl⟩)
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (a.toUInt32 * b.toUInt32)) (fun A B => (A.extractLsb' 0 32 * B.extractLsb' 0 32).signExtend 64)
          (fun _ _ _ _ => rfl) mulw_eq
      | divw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_DIVW (.inr (.inl ⟨rfl, rfl, rfl⟩))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (div32 a.toUInt32 b.toUInt32))
          (fun A B => (if B.extractLsb' 0 32 == 0#32 then 4294967295#32
            else (A.extractLsb' 0 32).sdiv (B.extractLsb' 0 32)).signExtend 64) (fun _ _ _ _ => rfl) divw_eq
      | divuw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_DIVUW (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (divu32 a.toUInt32 b.toUInt32))
          (fun A B => (if B.extractLsb' 0 32 == 0#32 then 4294967295#32
            else (A.extractLsb' 0 32) / (B.extractLsb' 0 32)).signExtend 64) (fun _ _ _ _ => rfl) divuw_eq
      | remw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_REMW
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (rem32 a.toUInt32 b.toUInt32))
          (fun A B => ((A.extractLsb' 0 32).srem (B.extractLsb' 0 32)).signExtend 64) (fun _ _ _ _ => rfl) remw_eq
      | remuw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_REMUW
          (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩))))
        exact rr_arm m h hirq hal hpc (low_of_op _ _ h1 (by decide)) _ _ hdec hsem rfl
          (fun a b => sx (remu32 a.toUInt32 b.toUInt32))
          (fun A B => ((A.extractLsb' 0 32) % (B.extractLsb' 0 32)).signExtend 64) (fun _ _ _ _ => rfl) remuw_eq
    next => exact slowF_spec m h
  next => exact slowF_spec m h

end LIFTRV64Sail.Fast_Arch_Proof
