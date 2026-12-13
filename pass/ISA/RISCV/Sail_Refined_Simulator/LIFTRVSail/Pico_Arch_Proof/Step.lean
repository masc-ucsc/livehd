/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the pico profile is `Arch_Model`, one step per instruction kind (milestone M3b, R1-L6)

One lemma per kind of instruction proves `StepGoal a` (the three facts of `step_eq`) for a machine
`a` with `ArchInv` whose word has its low two bits 11, from what the two decoders give:
- `G_next`: the instruction writes a register (or nothing) and goes on at pc + 4; its wrappers
  `G_lui`, `G_auipc`, `G_itype`, `G_shift`, `G_rtype`, `G_fence`;
- `G_illegal` and its wrapper `G_trap`: PicoRV32's word is illegal and `Arch_Model`'s does not retire;
- `G_jal`, `G_jalr` (through `G_jump`): the target, its fetch, and the misaligned-target trap;
- `G_branch`: the condition, the prefetch of pc + 4 before a taken branch's target, the trap;
- `G_load`, `G_store`: the address, the misalignment trap, the value (`load_val`) and the memory
  (`store_mem`), and for a store the prefetched word, which `noStoreNext` keeps;
- `G_rvc`: a compressed parcel, which both reject.

PicoRV32's side is `exec` on the view; `Arch_Model`'s side is `execOf` (the executed word),
`archTraps_base` and `step_post` (the driver step, `Base.lean`).
-/
import LIFTRVSail.Pico_Arch_Proof.Bits

namespace LIFTRVSail.Pico.ArchProof

open LIFT LIFTRV Arch_Model

/-- The instructions `archTxs` records in their own way (jumps, branches, loads, stores). -/
def isSpecial : Arch_Model.Instr → Bool
  | .JAL .. | .JALR .. | .BTYPE .. | .LOAD .. | .STORE .. => true
  | _ => false

/-- The record of any other instruction: a trap, or the fetch of pc + 4 and the retirement. -/
theorem archTxs_other (a : Machine) (h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2)
    (hns : isSpecial (ext_decode a (rd32 a.mem a.pc)) = false) :
    archTxs a = if archTraps a then [.commit a.pc (tw (rd32 a.mem a.pc)) true, fetchTx a.mem (a.pc + 4#32)]
      else [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) false] := by
  unfold archTxs
  simp only [h11, bne_self_eq_false, Bool.false_eq_true, ↓reduceIte]
  generalize ext_decode a (rd32 a.mem a.pc) = i at hns ⊢
  cases i <;> first | rfl | (simp [isSpecial] at hns)

/-- The literal 4 in its two spellings. -/
theorem four32 : (4 : BitVec 32) = 4#32 := rfl

/-- The view is running, so its step executes. -/
theorem next_view (a : Machine) : next (view a) = exec (view a) := rfl
@[simp] theorem view_pc (a : Machine) : (view a).pc = a.pc := rfl
@[simp] theorem view_mem (a : Machine) : (view a).mem = a.mem := rfl
@[simp] theorem view_status (a : Machine) : (view a).status = .run := rfl

/-- A register write keeps the privilege, the CSRs and the pc. -/
theorem writeX_priv (s : LIFTRV.State) (i : Fin 32) (v : BitVec 32) : (s.writeX i v).priv = s.priv := by
  unfold LIFTRV.State.writeX; split <;> rfl
theorem writeX_csr (s : LIFTRV.State) (i : Fin 32) (v : BitVec 32) : (s.writeX i v).csr = s.csr := by
  unfold LIFTRV.State.writeX; split <;> rfl
theorem writeX_pc (s : LIFTRV.State) (i : Fin 32) (v : BitVec 32) : (s.writeX i v).pc = s.pc := by
  unfold LIFTRV.State.writeX; split <;> rfl

/-- The fields of a register write, as `step_post` asks for them. -/
theorem wX_fields (a : Machine) (b : Bool) (npc : BitVec 32) (r : BitVec 5) (v : BitVec 32) :
    let m := wX_bits (set_next_pc { a with minstret_increment := b } npc) r v
    m.nextPC = npc ∧ m.x = (a.toState.writeX (regFin r) v).x ∧ m.mem = a.mem ∧ m.csr = a.csr ∧
      m.priv = a.priv ∧ m.plat = a.plat ∧ m.htif = a.htif :=
  ⟨rfl, rfl, rfl, writeX_csr _ _ _, writeX_priv _ _ _, rfl, rfl⟩

/-- **An instruction that writes `v` to `rd` (or nothing) and goes on at pc + 4.** -/
theorem G_next (a : Machine) (hI : ArchInv a) (h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2)
    (rd : BitVec 5) (v : BitVec 32)
    (he : effect (decode (view a).w) (view a).pc (view a).x = .next rd v)
    (hns : isSpecial (ext_decode a (rd32 a.mem a.pc)) = false)
    (hex : ∀ b, execOf a b = (.Retire_Success, wX_bits (m0 a b) rd v)) :
    StepGoal a := by
  have htr : archTraps a = false := by rw [archTraps_base a hI h11, hex]; rfl
  have hal := pc4_add4 a.pc hI.pc4
  have htx : archTxs a = [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) false] := by
    rw [archTxs_other a h11 hns, htr]; rfl
  have hnx : next (view a) = (⟨.run, a.pc + 4#32, tw (rd32 a.mem (a.pc + 4#32)), xv (a.toState.writeX (regFin rd) v).x, a.mem⟩,
      [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) false]) := by
    rw [next_view]; unfold exec; dsimp only; rw [he]
    simp only [issue, applyReq, fetch, fetchTx, view_pc, view_mem, view_status, ↓reduceIte, four32]
    rw [wordAddr_of _ hal, view_x, setX_xv]; rfl
  refine ⟨?_, ?_, ?_⟩
  · rw [txs, hnx, htx]
  · rw [hnx, htr]; simp
  · intro _ i a' i' hd
    have := step_post a hI h11 (by rw [hex]; rfl) (a.pc + 4#32) (a.toState.writeX (regFin rd) v).x a.mem hal
      (fun b => by rw [hex]; exact wX_fields a b _ rd v) i a' i' hd
    exact ⟨by rw [this.1, hnx], this.2⟩

/-- **A word PicoRV32 rejects and `Arch_Model` does not retire.** -/
theorem G_illegal (a : Machine) (hI : ArchInv a) (h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2)
    (he : effect (decode (view a).w) (view a).pc (view a).x = .illegal)
    (hns : isSpecial (ext_decode a (rd32 a.mem a.pc)) = false)
    (hex : ∀ b, isRetire (execOf a b).1 = false) : StepGoal a := by
  have htr : archTraps a = true := by rw [archTraps_base a hI h11, hex]; rfl
  have hal := pc4_add4 a.pc hI.pc4
  have htx : archTxs a = [.commit a.pc (tw (rd32 a.mem a.pc)) true, fetchTx a.mem (a.pc + 4#32)] := by
    rw [archTxs_other a h11 hns, htr]; rfl
  have hnx : (next (view a)).1.status = .halt ∧
      (next (view a)).2 = [.commit a.pc (tw (rd32 a.mem a.pc)) true, fetchTx a.mem (a.pc + 4#32)] := by
    rw [next_view]; unfold exec; dsimp only; rw [he]
    simp only [issue, applyReq, fetch, fetchTx, view_pc, view_mem, ↓reduceIte, four32]
    rw [wordAddr_of _ hal]; constructor <;> first | trivial | rfl
  refine ⟨?_, ?_, ?_⟩
  · rw [txs, hnx.2, htx]
  · rw [hnx.1, htr]; simp
  · intro h; rw [htr] at h; cases h

/-- **A jump** (JAL, JALR) to `t`, whose bit 0 is clear: PicoRV32 fetches the target, and traps after
the retirement when bit 1 is set; `Arch_Model`'s `jump_to` faults on bit 1 (C is off). -/
theorem G_jump (a : Machine) (hI : ArchInv a) (h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2)
    (rd : BitVec 5) (t : BitVec 32) (ht0 : t.getLsbD 0 = false)
    (he : effect (decode (view a).w) (view a).pc (view a).x = .jump rd (a.pc + 4) t)
    (htx : archTxs a = if misTarget t then [.commit a.pc (tw (rd32 a.mem a.pc)) true, fetchTx a.mem t]
      else [fetchTx a.mem t, .commit a.pc (tw (rd32 a.mem a.pc)) false])
    (hex : ∀ b, execOf a b = match jump_to (m0 a b) t with
      | (.Retire_Success, m) => (.Retire_Success, wX_bits m rd (a.pc + 4#32))
      | failure => failure) : StepGoal a := by
  have hj : ∀ b, jump_to (m0 a b) t = if t.getLsbD 1 then (.Memory_Exception t .E_Fetch_Addr_Align, m0 a b)
      else (.Retire_Success, set_next_pc (m0 a b) t) := fun b => jump_to_pico (m0 a b) hI.misa t
  have hmis := misTarget_iff t ht0
  have hnx : next (view a) = if misTarget t then
      ({ view a with status := .halt }, [.commit a.pc (tw (rd32 a.mem a.pc)) true, fetchTx a.mem t])
      else (⟨.run, t, tw (rd32 a.mem t), xv (a.toState.writeX (regFin rd) (a.pc + 4#32)).x, a.mem⟩,
        [fetchTx a.mem t, .commit a.pc (tw (rd32 a.mem a.pc)) false]) := by
    rw [next_view]; unfold exec; dsimp only; rw [he]
    simp only [issue, applyReq, fetch, fetchTx, view_pc, view_mem, ↓reduceIte]
    split
    · rfl
    · rename_i hm
      have hal : t.toNat % 4 = 0 := align4_of_bits t ht0 (by rw [← hmis]; simpa using hm)
      rw [wordAddr_of _ hal, view_x, setX_xv]; rfl
  cases hb : t.getLsbD 1
  · have hr : ∀ b, execOf a b = (.Retire_Success, wX_bits (set_next_pc (m0 a b) t) rd (a.pc + 4#32)) := by
      intro b; rw [hex, hj, hb]; rfl
    have htr : archTraps a = false := by rw [archTraps_base a hI h11, hr]; rfl
    rw [hmis, hb] at htx hnx
    simp only [Bool.false_eq_true, ↓reduceIte] at htx hnx
    refine ⟨by rw [txs, hnx, htx], by rw [hnx, htr]; simp, ?_⟩
    intro _ i a' i' hd
    have := step_post a hI h11 (by rw [hr]; rfl) t (a.toState.writeX (regFin rd) (a.pc + 4#32)).x a.mem
      (align4_of_bits t ht0 hb) (fun b => by rw [hr]; exact wX_fields a b t rd _) i a' i' hd
    exact ⟨by rw [this.1, hnx], this.2⟩
  · have hr : ∀ b, isRetire (execOf a b).1 = false := by intro b; rw [hex, hj, hb]; rfl
    have htr : archTraps a = true := by rw [archTraps_base a hI h11, hr]; rfl
    rw [hmis, hb] at htx hnx
    simp only [↓reduceIte] at htx hnx
    refine ⟨by rw [txs, hnx, htx], by rw [hnx, htr]; simp, ?_⟩
    intro h; rw [htr] at h; cases h

/-- The executing machine has `a`'s registers, `a`'s pc, and the next word as `nextPC`. -/
theorem rX_m0 (a : Machine) (b : Bool) (r : BitVec 5) : rX_bits (m0 a b) r = rX_bits a r := rfl
theorem nextPC_m0 (a : Machine) (b : Bool) : (m0 a b).nextPC = a.pc + 4#32 := rfl
theorem pc_m0 (a : Machine) (b : Bool) : (m0 a b).pc = a.pc := rfl

/-- `archTxs` of a 32-bit word, its decoding rewritten. -/
macro "pico_archtx_tac" h11:term:max hext:term:max : tactic => `(tactic| (
    unfold archTxs
    simp only [$h11:term, bne_self_eq_false, Bool.false_eq_true, ↓reduceIte, $hext:term]))

/-- **JAL.** -/
theorem G_jal (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (rd : BitVec 5) (imm : BitVec 21)
    (hdec : decode w = .jal rd (imm.signExtend 32))
    (hext : ext_decode a w = .JAL imm rd) (hb0 : imm.getLsbD 0 = false) : StepGoal a := by
  subst hw
  apply G_jump a hI h11 rd (a.pc + imm.signExtend 32)
    (add_bit0 _ _ hI.pc4 (by rw [signExtend_bit0 _ (by omega)]; exact hb0))
  · rw [view_w a h11, hdec]; rfl
  · pico_archtx_tac h11 hext
  · intro b; unfold execOf; rw [hext, execute_eq_hand]; rfl

/-- **JALR.** -/
theorem G_jalr (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (rd rs1 : BitVec 5) (imm : BitVec 12)
    (hdec : decode w = .jalr rd rs1 (imm.signExtend 32))
    (hext : ext_decode a w = .JALR imm rs1 rd) : StepGoal a := by
  subst hw
  have ht := clear0 (rX_bits a rs1 + imm.signExtend 32)
  apply G_jump a hI h11 rd ((rX_bits a rs1 + imm.signExtend 32) &&& ~~~1#32) (clear0_bit0 _)
  · rw [view_w a h11, hdec]; simp only [effect, getX_view, view_pc]
  · pico_archtx_tac h11 hext; rw [ht]
  · intro b; unfold execOf; rw [hext, execute_eq_hand]
    show execute_JALR (m0 a b) imm rs1 rd = _
    unfold execute_JALR; dsimp only; rw [rX_m0, ht]; rfl

/-- **A branch.** -/
theorem G_branch (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2)
    (op : BrOp) (bop : bop) (hop : ∀ x y, brTaken op x y = archTaken bop x y)
    (rs1 rs2 : BitVec 5) (imm : BitVec 13)
    (hdec : decode w = .branch op rs1 rs2 (imm.signExtend 32))
    (hext : ext_decode a w = .BTYPE imm rs2 rs1 bop) (hb0 : imm.getLsbD 0 = false) :
    StepGoal a := by
  subst hw
  have ht0 : (a.pc + imm.signExtend 32).getLsbD 0 = false :=
    add_bit0 _ _ hI.pc4 (by rw [signExtend_bit0 _ (by omega)]; exact hb0)
  have hmis := misTarget_iff _ ht0
  have hal := pc4_add4 a.pc hI.pc4
  have htx : archTxs a = if !archTaken bop (rX_bits a rs1) (rX_bits a rs2) then
        [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) false]
      else if misTarget (a.pc + imm.signExtend 32) then
        [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) true, fetchTx a.mem (a.pc + imm.signExtend 32)]
      else [fetchTx a.mem (a.pc + 4#32), fetchTx a.mem (a.pc + imm.signExtend 32), .commit a.pc (tw (rd32 a.mem a.pc)) false] := by
    pico_archtx_tac h11 hext
  have hex : ∀ b, execOf a b = if archTaken bop (rX_bits a rs1) (rX_bits a rs2) then
      jump_to (m0 a b) (a.pc + imm.signExtend 32) else (RETIRE_SUCCESS, m0 a b) := by
    intro b; unfold execOf; rw [hext, execute_BTYPE_eq]; rfl
  have hj : ∀ b, jump_to (m0 a b) (a.pc + imm.signExtend 32) =
      if (a.pc + imm.signExtend 32).getLsbD 1 then
        (.Memory_Exception (a.pc + imm.signExtend 32) .E_Fetch_Addr_Align, m0 a b)
      else (.Retire_Success, set_next_pc (m0 a b) (a.pc + imm.signExtend 32)) :=
    fun b => jump_to_pico (m0 a b) hI.misa _
  have hnx : next (view a) =
      if !archTaken bop (rX_bits a rs1) (rX_bits a rs2) then
        (⟨.run, a.pc + 4#32, tw (rd32 a.mem (a.pc + 4#32)), xv a.x, a.mem⟩,
          [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) false])
      else if misTarget (a.pc + imm.signExtend 32) then
        ({ view a with status := .halt },
          [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) true,
            fetchTx a.mem (a.pc + imm.signExtend 32)])
      else (⟨.run, a.pc + imm.signExtend 32, tw (rd32 a.mem (a.pc + imm.signExtend 32)), xv a.x, a.mem⟩,
          [fetchTx a.mem (a.pc + 4#32), fetchTx a.mem (a.pc + imm.signExtend 32),
            .commit a.pc (tw (rd32 a.mem a.pc)) false]) := by
    rw [next_view]; unfold exec; dsimp only
    rw [show effect (decode (view a).w) (view a).pc (view a).x =
      .branch (archTaken bop (rX_bits a rs1) (rX_bits a rs2)) (a.pc + imm.signExtend 32) by
        rw [view_w a h11, hdec]; simp only [effect, getX_view, view_pc, hop]]
    simp only [issue, applyReq, fetch, fetchTx, view_pc, view_mem, ↓reduceIte, four32]
    rw [wordAddr_of _ hal]
    split
    · rfl
    · split
      · rfl
      · rename_i hm
        rw [wordAddr_of _ (align4_of_bits _ ht0 (by rw [← hmis]; simpa using hm))]; rfl
  cases htk : archTaken bop (rX_bits a rs1) (rX_bits a rs2)
  · have hr : ∀ b, execOf a b = (.Retire_Success, m0 a b) := by intro b; rw [hex, htk]; rfl
    have htr : archTraps a = false := by rw [archTraps_base a hI h11, hr]; rfl
    simp only [htk, Bool.not_false, ↓reduceIte] at htx hnx
    refine ⟨by rw [txs, hnx, htx], by rw [hnx, htr]; simp, ?_⟩
    intro _ i a' i' hd
    have := step_post a hI h11 (by rw [hr]; rfl) (a.pc + 4#32) a.x a.mem hal
      (fun b => by rw [hr]; exact ⟨rfl, rfl, rfl, rfl, rfl, rfl, rfl⟩) i a' i' hd
    exact ⟨by rw [this.1, hnx], this.2⟩
  · rw [hmis] at htx hnx
    cases hb : (a.pc + imm.signExtend 32).getLsbD 1
    · have hr : ∀ b, execOf a b = (.Retire_Success, set_next_pc (m0 a b) (a.pc + imm.signExtend 32)) := by
        intro b; rw [hex, htk, hj, hb]; rfl
      have htr : archTraps a = false := by rw [archTraps_base a hI h11, hr]; rfl
      simp only [htk, hb, Bool.not_true, Bool.false_eq_true, ↓reduceIte] at htx hnx
      refine ⟨by rw [txs, hnx, htx], by rw [hnx, htr]; simp, ?_⟩
      intro _ i a' i' hd
      have := step_post a hI h11 (by rw [hr]; rfl) (a.pc + imm.signExtend 32) a.x a.mem
        (align4_of_bits _ ht0 hb) (fun b => by rw [hr]; exact ⟨rfl, rfl, rfl, rfl, rfl, rfl, rfl⟩) i a' i' hd
      exact ⟨by rw [this.1, hnx], this.2⟩
    · have hr : ∀ b, isRetire (execOf a b).1 = false := by intro b; rw [hex, htk, hj, hb]; rfl
      have htr : archTraps a = true := by rw [archTraps_base a hI h11, hr]; rfl
      simp only [htk, hb, Bool.not_true, Bool.false_eq_true, ↓reduceIte] at htx hnx
      refine ⟨by rw [txs, hnx, htx], by rw [hnx, htr]; simp, ?_⟩
      intro h; rw [htr] at h; cases h

/-- `widthOf` is the width the two models agree on. -/
theorem widthOf_of (width : Nat) (wd : Width) (hw : WidthRel width wd) : widthOf width = wd := by
  rcases hw with ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩ | ⟨rfl, rfl⟩ <;> rfl

/-- The byte counts of an access. -/
theorem width_cases (width : Nat) (wd : Width) (hw : WidthRel width wd) : width = 1 ∨ width = 2 ∨ width = 4 := by
  rcases hw with ⟨rfl, -⟩ | ⟨rfl, -⟩ | ⟨rfl, -⟩ <;> simp

/-- **A load.** -/
theorem G_load (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw0 : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2)
    (wd : Width) (u : Bool) (rd rs1 : BitVec 5) (imm : BitVec 12) (width : Nat)
    (hw : WidthRel width wd) (hu : width = 4 → u = false)
    (hdec : decode w = .load wd u rd rs1 (imm.signExtend 32))
    (hext : ext_decode a w = .LOAD imm rs1 rd u width) : StepGoal a := by
  subst hw0
  have hal := pc4_add4 a.pc hI.pc4
  have hmis := misaligned_of (rX_bits a rs1 + imm.signExtend 32) width wd hw
  have htx : archTxs a = if check_misaligned (rX_bits a rs1 + imm.signExtend 32) width then
        [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) true]
      else [fetchTx a.mem (a.pc + 4#32), .bus ⟨false, wordAddr (rX_bits a rs1 + imm.signExtend 32), 0, 0⟩
          (rd32 a.mem (wordAddr (rX_bits a rs1 + imm.signExtend 32))), .commit a.pc (tw (rd32 a.mem a.pc)) false] := by
    pico_archtx_tac h11 hext; rfl
  have hex : ∀ b, execOf a b = if check_misaligned (rX_bits a rs1 + imm.signExtend 32) width then
        (.Memory_Exception (rX_bits a rs1 + imm.signExtend 32) .E_Load_Addr_Align, m0 a b)
      else (.Retire_Success, wX_bits (m0 a b) rd
        (extend_value u (readBytes a.mem width (rX_bits a rs1 + imm.signExtend 32).toNat))) := by
    intro b; unfold execOf; rw [hext, execute_eq_hand]
    show execute_LOAD (m0 a b) imm rs1 rd u width = _
    unfold execute_LOAD; dsimp only
    rw [vmem_read_pico (m0 a b) hI.plat hI.htif rs1 _ width (width_cases width wd hw)]
    simp only [ext_data_get_addr, rX_m0]
    by_cases hc : check_misaligned (rX_bits a rs1 + imm.signExtend 32) width = true <;>
      simp only [hc, ↓reduceIte, Bool.false_eq_true] <;> rfl
  have hnx : next (view a) = if misaligned wd (rX_bits a rs1 + imm.signExtend 32) then
        ({ view a with status := .halt }, [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) true])
      else (⟨.run, a.pc + 4#32, tw (rd32 a.mem (a.pc + 4#32)),
          xv (a.toState.writeX (regFin rd) (loadVal wd u (rX_bits a rs1 + imm.signExtend 32)
            (rd32 a.mem (wordAddr (rX_bits a rs1 + imm.signExtend 32))))).x, a.mem⟩,
        [fetchTx a.mem (a.pc + 4#32), .bus ⟨false, wordAddr (rX_bits a rs1 + imm.signExtend 32), 0, 0⟩
          (rd32 a.mem (wordAddr (rX_bits a rs1 + imm.signExtend 32))), .commit a.pc (tw (rd32 a.mem a.pc)) false]) := by
    rw [next_view]; unfold exec; dsimp only
    rw [show effect (decode (view a).w) (view a).pc (view a).x = .load wd u rd (rX_bits a rs1 + imm.signExtend 32) by
        rw [view_w a h11, hdec]; simp only [effect, getX_view]]
    simp only [issue, applyReq, fetch, fetchTx, view_pc, view_mem, ↓reduceIte, four32]
    rw [wordAddr_of _ hal]
    split
    · rfl
    · rw [view_x, setX_xv]; rfl
  rw [hmis] at htx hex
  cases hm : misaligned wd (rX_bits a rs1 + imm.signExtend 32)
  · have hr : ∀ b, execOf a b = (.Retire_Success, wX_bits (m0 a b) rd
        (extend_value u (readBytes a.mem width (rX_bits a rs1 + imm.signExtend 32).toNat))) := by
      intro b; rw [hex, hm]; rfl
    have htr : archTraps a = false := by rw [archTraps_base a hI h11, hr]; rfl
    simp only [hm, Bool.false_eq_true, ↓reduceIte] at htx hnx
    refine ⟨by rw [txs, hnx, htx], by rw [hnx, htr]; simp, ?_⟩
    intro _ i a' i' hd
    have := step_post a hI h11 (by rw [hr]; rfl) (a.pc + 4#32) _ a.mem hal
      (fun b => by rw [hr]; exact wX_fields a b _ rd _) i a' i' hd
    refine ⟨?_, this.2⟩
    rw [this.1, hnx, load_val a.mem _ width wd u hw hu (aligned_of _ _ (by rw [hmis]; exact hm))]
  · have hr : ∀ b, isRetire (execOf a b).1 = false := by intro b; rw [hex, hm]; rfl
    have htr : archTraps a = true := by rw [archTraps_base a hI h11, hr]; rfl
    simp only [hm, ↓reduceIte] at htx hnx
    refine ⟨by rw [txs, hnx, htx], by rw [hnx, htr]; simp, ?_⟩
    intro h; rw [htr] at h; cases h

/-- **A store.** `noStoreNext` keeps the word PicoRV32 prefetched before it. -/
theorem G_store (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw0 : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (hns : noStoreNext a = true)
    (wd : Width) (rs1 rs2 : BitVec 5) (imm : BitVec 12) (width : Nat) (hw : WidthRel width wd)
    (hdec : decode w = .store wd rs1 rs2 (imm.signExtend 32))
    (hext : ext_decode a w = .STORE imm rs2 rs1 width) : StepGoal a := by
  subst hw0
  have hal := pc4_add4 a.pc hI.pc4
  have hmis := misaligned_of (rX_bits a rs1 + imm.signExtend 32) width wd hw
  have hwo := widthOf_of width wd hw
  have hne : wordAddr (rX_bits a rs1 + imm.signExtend 32) ≠ wordAddr (a.pc + 4#32) := by
    unfold noStoreNext at hns
    simp only [h11, bne_self_eq_false, Bool.false_eq_true, ↓reduceIte, hext, ext_data_get_addr] at hns
    simpa using hns
  have htx : archTxs a = if check_misaligned (rX_bits a rs1 + imm.signExtend 32) width then
        [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) true]
      else [fetchTx a.mem (a.pc + 4#32), .bus ⟨false, wordAddr (rX_bits a rs1 + imm.signExtend 32),
            strobes wd (rX_bits a rs1 + imm.signExtend 32), lanes wd (rX_bits a rs1 + imm.signExtend 32) (rX_bits a rs2)⟩
          (rd32 a.mem (wordAddr (rX_bits a rs1 + imm.signExtend 32))), .commit a.pc (tw (rd32 a.mem a.pc)) false] := by
    pico_archtx_tac h11 hext; rw [hwo]; rfl
  have hex : ∀ b, execOf a b = if check_misaligned (rX_bits a rs1 + imm.signExtend 32) width then
        (.Memory_Exception (rX_bits a rs1 + imm.signExtend 32) .E_SAMO_Addr_Align, m0 a b)
      else (.Retire_Success, { m0 a b with
        mem := (writeBytes a.mem (rX_bits a rs1 + imm.signExtend 32).toNat width (((rX_bits a rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width))) }) := by
    intro b; unfold execOf; rw [hext, execute_eq_hand]
    show execute_STORE (m0 a b) imm rs2 rs1 width = _
    unfold execute_STORE; dsimp only
    rw [vmem_write_pico (m0 a b) hI.plat hI.htif rs1 _ width (width_cases width wd hw)]
    simp only [ext_data_get_addr, rX_m0]
    by_cases hc : check_misaligned (rX_bits a rs1 + imm.signExtend 32) width = true <;>
      simp only [hc, ↓reduceIte, Bool.false_eq_true] <;> rfl
  have hnx : next (view a) = if misaligned wd (rX_bits a rs1 + imm.signExtend 32) then
        ({ view a with status := .halt }, [fetchTx a.mem (a.pc + 4#32), .commit a.pc (tw (rd32 a.mem a.pc)) true])
      else (⟨.run, a.pc + 4#32, tw (rd32 a.mem (a.pc + 4#32)), xv a.x,
          applyReq a.mem ⟨false, wordAddr (rX_bits a rs1 + imm.signExtend 32),
            strobes wd (rX_bits a rs1 + imm.signExtend 32), lanes wd (rX_bits a rs1 + imm.signExtend 32) (rX_bits a rs2)⟩⟩,
        [fetchTx a.mem (a.pc + 4#32), .bus ⟨false, wordAddr (rX_bits a rs1 + imm.signExtend 32),
            strobes wd (rX_bits a rs1 + imm.signExtend 32), lanes wd (rX_bits a rs1 + imm.signExtend 32) (rX_bits a rs2)⟩
          (rd32 a.mem (wordAddr (rX_bits a rs1 + imm.signExtend 32))), .commit a.pc (tw (rd32 a.mem a.pc)) false]) := by
    rw [next_view]; unfold exec; dsimp only
    rw [show effect (decode (view a).w) (view a).pc (view a).x =
        .store wd (rX_bits a rs1 + imm.signExtend 32) (rX_bits a rs2) by
        rw [view_w a h11, hdec]; simp only [effect, getX_view]]
    simp only [issue, fetch, fetchTx, view_pc, view_mem, four32]
    simp only [applyReq, ↓reduceIte]
    rw [wordAddr_of _ hal]
    split
    · rfl
    · rfl
  rw [hmis] at htx hex
  cases hm : misaligned wd (rX_bits a rs1 + imm.signExtend 32)
  · have hr : ∀ b, execOf a b = (.Retire_Success, { m0 a b with
        mem := (writeBytes a.mem (rX_bits a rs1 + imm.signExtend 32).toNat width (((rX_bits a rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width))) }) := by
      intro b; rw [hex, hm]; rfl
    have htr : archTraps a = false := by rw [archTraps_base a hI h11, hr]; rfl
    have haligned := aligned_of _ _ (by rw [hmis]; exact hm)
    simp only [hm, Bool.false_eq_true, ↓reduceIte] at htx hnx
    refine ⟨by rw [txs, hnx, htx], by rw [hnx, htr]; simp, ?_⟩
    intro _ i a' i' hd
    have := step_post a hI h11 (by rw [hr]; rfl) (a.pc + 4#32) a.x _ hal
      (fun b => by rw [hr]; exact ⟨rfl, rfl, rfl, rfl, rfl, rfl, rfl⟩) i a' i' hd
    refine ⟨?_, this.2⟩
    rw [this.1, hnx, store_mem a.mem _ width wd _ hw haligned,
      rd32_store_other a.mem _ width (width_cases width wd hw) haligned _ _ hal hne]
  · have hr : ∀ b, isRetire (execOf a b).1 = false := by intro b; rw [hex, hm]; rfl
    have htr : archTraps a = true := by rw [archTraps_base a hI h11, hr]; rfl
    simp only [hm, ↓reduceIte] at htx hnx
    refine ⟨by rw [txs, hnx, htx], by rw [hnx, htr]; simp, ?_⟩
    intro h; rw [htr] at h; cases h

/-- The low two bits of a word are those of its opcode. -/
theorem lo2_of_opc (x : BitVec 32) (c : BitVec 7) (h : x.extractLsb 6 0 = c) : x.extractLsb 1 0 = c.extractLsb 1 0 := by
  rw [← h]; apply BitVec.eq_of_getLsbD_eq; intro i hi
  rcases (by omega : i = 0 ∨ i = 1) with h | h <;> subst h <;> simp

/-- A word whose low two bits are not 11 is illegal for PicoRV32. -/
theorem decode_rvc (x : BitVec 32) (h : ¬ x.extractLsb 1 0 = 0b11#2) : decode x = .illegal := by
  have hne : ∀ c : BitVec 7, c.extractLsb 1 0 = 0b11#2 → (x.extractLsb 6 0 = c) = False := by
    intro c hc; apply eq_false; intro e; exact h ((lo2_of_opc x c e).trans hc)
  unfold decode
  simp only [hne 0b0110111#7 (by decide), hne 0b0010111#7 (by decide), hne 0b1101111#7 (by decide),
    hne 0b1100111#7 (by decide), hne 0b1100011#7 (by decide), hne 0b0000011#7 (by decide),
    hne 0b0100011#7 (by decide), hne 0b0010011#7 (by decide), hne 0b0110011#7 (by decide),
    hne 0b0001111#7 (by decide), ↓reduceIte]

/-- **A compressed parcel**: both trap (PicoRV32: illegal; `Arch_Model`: C is off). -/
theorem G_rvc (a : Machine) (hI : ArchInv a) (h : ¬ (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2) : StepGoal a := by
  have htr := archTraps_rvc a hI h
  have hal := pc4_add4 a.pc hI.pc4
  have htx : archTxs a = [.commit a.pc (tw (rd32 a.mem a.pc)) true, fetchTx a.mem (a.pc + 4#32)] := by
    unfold archTxs
    have : ((rd32 a.mem a.pc).extractLsb 1 0 != 0b11#2) = true := by simpa using h
    simp only [this, ↓reduceIte]
  have hd : decode (view a).w = .illegal := decode_rvc _ (by show ¬ (tw _).extractLsb 1 0 = _; rw [tw_lo2]; exact h)
  have hnx : (next (view a)).1.status = .halt ∧
      (next (view a)).2 = [.commit a.pc (tw (rd32 a.mem a.pc)) true, fetchTx a.mem (a.pc + 4#32)] := by
    rw [next_view]; unfold exec; dsimp only; rw [hd]
    simp only [effect, issue, applyReq, fetch, fetchTx, view_pc, view_mem, ↓reduceIte, four32]
    rw [wordAddr_of _ hal]; constructor <;> first | trivial | rfl
  refine ⟨?_, ?_, ?_⟩
  · rw [txs, hnx.2, htx]
  · rw [hnx.1, htr]; simp
  · intro h'; rw [htr] at h'; cases h'

/-! ## The instructions that write a register and go on -/

/-- `execute_ITYPE`'s value. -/
def itypeVal (op : iop) (a b : BitVec 32) : BitVec 32 :=
  match op with
  | .ADDI => a + b
  | .SLTI => (bool_to_bits (decide (a.toInt < b.toInt))).zeroExtend 32
  | .SLTIU => (bool_to_bits (decide (a.toNat < b.toNat))).zeroExtend 32
  | .ANDI => a &&& b
  | .ORI => a ||| b
  | .XORI => a ^^^ b

/-- `execute_ITYPE` with its value named. -/
theorem execute_ITYPE_eq (m : Machine) (imm : BitVec 12) (rs1 rd : regidx) (op : iop) :
    execute m (.ITYPE imm rs1 rd op) = (RETIRE_SUCCESS, wX_bits m rd (itypeVal op (rX_bits m rs1) (imm.signExtend 32))) := by
  simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_ITYPE itypeVal; cases op <;> rfl

/-- `execute_SHIFTIOP`'s value. -/
def shiftVal (op : sop) (a : BitVec 32) (s : BitVec 5) : BitVec 32 :=
  match op with
  | .SLLI => a <<< s
  | .SRLI => a >>> s
  | .SRAI => shift_bits_right_arith a s

/-- `execute_SHIFTIOP` with its value named. -/
theorem execute_SHIFTIOP_eq (m : Machine) (shamt : BitVec 6) (rs1 rd : regidx) (op : sop) :
    execute m (.SHIFTIOP shamt rs1 rd op) =
      (RETIRE_SUCCESS, wX_bits m rd (shiftVal op (rX_bits m rs1) (shamt.extractLsb 4 0))) := by
  simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_SHIFTIOP shiftVal; cases op <;> rfl

/-- **LUI.** -/
theorem G_lui (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (rd : BitVec 5) (imm : BitVec 20)
    (hdec : decode w = .lui rd (imm ++ 0#12)) (hext : ext_decode a w = .UTYPE imm rd .LUI) : StepGoal a := by
  subst hw
  exact G_next a hI h11 rd (imm ++ 0#12) (by rw [view_w a h11, hdec]; rfl) (by rw [hext]; rfl)
    (fun b => by
      unfold execOf; rw [hext]
      show (RETIRE_SUCCESS, wX_bits (m0 a b) rd ((imm ++ 0x000#12).signExtend 32)) = _
      rw [BitVec.signExtend_eq])

/-- **AUIPC.** -/
theorem G_auipc (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (rd : BitVec 5) (imm : BitVec 20)
    (hdec : decode w = .auipc rd (imm ++ 0#12)) (hext : ext_decode a w = .UTYPE imm rd .AUIPC) : StepGoal a := by
  subst hw
  exact G_next a hI h11 rd (a.pc + (imm ++ 0#12)) (by rw [view_w a h11, hdec]; rfl) (by rw [hext]; rfl)
    (fun b => by
      unfold execOf; rw [hext]
      show (RETIRE_SUCCESS, wX_bits (m0 a b) rd (a.pc + (imm ++ 0x000#12).signExtend 32)) = _
      rw [BitVec.signExtend_eq])

/-- **An I-type ALU instruction** (ADDI, SLTI, SLTIU, XORI, ORI, ANDI). -/
theorem G_itype (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (op : AluOp) (iop : iop) (hop : ∀ x y, alu op x y = itypeVal iop x y)
    (rd rs1 : BitVec 5) (imm : BitVec 12)
    (hdec : decode w = .opimm op rd rs1 (imm.signExtend 32)) (hext : ext_decode a w = .ITYPE imm rs1 rd iop) :
    StepGoal a := by
  subst hw
  exact G_next a hI h11 rd (alu op (rX_bits a rs1) (imm.signExtend 32))
    (by rw [view_w a h11, hdec]; simp only [effect, getX_view]) (by rw [hext]; rfl)
    (fun b => by unfold execOf; rw [hext, execute_ITYPE_eq, hop]; rfl)

/-- **A shift by an immediate** (SLLI, SRLI, SRAI): the amount is the immediate's low five bits. -/
theorem G_shift (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (op : AluOp) (sop : sop) (hop : ∀ x y, alu op x y = shiftVal sop x (y.extractLsb 4 0))
    (rd rs1 : BitVec 5) (imm : BitVec 12) (sh : BitVec 6) (hsh : sh.extractLsb 4 0 = (imm.signExtend 32).extractLsb 4 0)
    (hdec : decode w = .opimm op rd rs1 (imm.signExtend 32)) (hext : ext_decode a w = .SHIFTIOP sh rs1 rd sop) :
    StepGoal a := by
  subst hw
  exact G_next a hI h11 rd (alu op (rX_bits a rs1) (imm.signExtend 32))
    (by rw [view_w a h11, hdec]; simp only [effect, getX_view]) (by rw [hext]; rfl)
    (fun b => by unfold execOf; rw [hext, execute_SHIFTIOP_eq, hsh, hop]; rfl)

/-- **An R-type ALU instruction.** -/
theorem G_rtype (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (op : AluOp) (rop : rop) (hop : ∀ x y, alu op x y = Fast_Arch_Proof.rtypeVal rop x y)
    (rd rs1 rs2 : BitVec 5)
    (hdec : decode w = .op op rd rs1 rs2) (hext : ext_decode a w = .RTYPE rs2 rs1 rd rop) : StepGoal a := by
  subst hw
  exact G_next a hI h11 rd (alu op (rX_bits a rs1) (rX_bits a rs2))
    (by rw [view_w a h11, hdec]; simp only [effect, getX_view]) (by rw [hext]; rfl)
    (fun b => by unfold execOf; rw [hext, Fast_Arch_Proof.execute_RTYPE_eq, hop]; rfl)

/-- FENCE: PicoRV32 runs it as a no-op, and so does `Arch_Model` (FENCE, FENCE.TSO, the reserved fences). -/
theorem G_fence (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (i : Arch_Model.Instr)
    (hdec : decode w = .fence) (hext : ext_decode a w = i) (hns : isSpecial i = false)
    (hi : ∀ m, execute m i = (RETIRE_SUCCESS, m)) : StepGoal a := by
  subst hw
  exact G_next a hI h11 0#5 0#32 (by rw [view_w a h11, hdec]; rfl) (by rw [hext]; exact hns)
    (fun b => by unfold execOf; rw [hext, hi, wX_bits_zero])

/-- A word both models reject: PicoRV32's illegal word, an `Arch_Model` instruction that does not retire. -/
theorem G_trap (a : Machine) (hI : ArchInv a) (w : BitVec 32) (hw : rd32 a.mem a.pc = w)
    (h11 : w.extractLsb 1 0 = 0b11#2) (i : Arch_Model.Instr)
    (hdec : decode w = .illegal) (hext : ext_decode a w = i) (hns : isSpecial i = false)
    (hi : ∀ b, isRetire (execute (m0 a b) i).1 = false) : StepGoal a := by
  subst hw
  exact G_illegal a hI h11 (by rw [view_w a h11, hdec]; rfl) (by rw [hext]; exact hns)
    (fun b => by unfold execOf; rw [hext]; exact hi b)

end LIFTRVSail.Pico.ArchProof
