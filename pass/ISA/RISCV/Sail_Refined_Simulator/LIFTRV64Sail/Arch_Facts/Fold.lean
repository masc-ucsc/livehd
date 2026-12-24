/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, facts of `RV64_Arch_Model` alone: the frame of a step, and the runner's fold

For every step, with no class (`RV64_Arch_Model.try_step`, the driver step `RV64_Arch_Model.driverStep`), on `RV64_Arch_Model`'s side
alone:
- **a step changes memory only at the bytes the page-table fold writes** (`try_step_frame_all`,
  `driverStep_frame_all`: `foldIn`, a retired store's, SC's or AMO's bytes at its physical address on the machine after
  the fetch, as `Run.fold` computes them, `foldFoot`), from the instruction's frame (`execute_frame_all`,
  `Arch_Facts/Frame.lean`); the fold decodes and locates the instruction as the step does (`fold_eq`, `fetch_inc`,
  `rvc_zext`, `rvc_base`, `footOf_congr`);
- **a step changes no memory at or above 2^32** (`try_step_high`, `driverStep_high`): it writes RAM or ROM only;
- **the runner's fold keeps the memory** (`fold_step_all`): from a table whose pages hold 4096 bytes and whose memory
  is the machine's, the fold after a driver step gives the step's memory, keeps the pages at 4096 bytes, and its table
  is the folded machine's memory; so the folded machine is the step's machine (`fold_step_machine`);
- **the runner's loop is `RV64_Arch_Model`'s run loop** (`run_eq_driverRun`): `Run.run` with such a table (the image's, at
  the start) gives the same machine, the same stop and the same steps left as `driverRun`, the loop of driver steps
  with no page table.

Sail-free: `.build-proj.sh` builds it (through `LIFTRV64Sail.Audit`); the bridge (`Sail_Bridge/Fold.lean`,
`RunEnd.lean`) and the fast engines' slow path use it. The names keep the bridge's namespace, where they were first
proved.
-/
import LIFTRV64Sail.Arch_Facts.Frame
import LIFTRV64Sail.Arch_Facts.Pages

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open LIFT.ISem
open LIFTRV64Sail.ISem (archIface archWrMem isemSig64 archRun toResult semOf semOfC)

/-! ## The step -/

theorem toNat_and3 (x : Nat) : x &&& 3 = x % 4 := Nat.and_two_pow_sub_one_eq_mod x 2

theorem low2_toNat {n : Nat} (x : BitVec n) : (x.extractLsb 1 0).toNat = x.toNat % 4 := by
  simp [BitVec.extractLsb_toNat, Nat.shiftRight_zero]

/-- A compressed parcel, widened to the step's word, is a parcel for the fold (`Run.fold`'s test). -/
theorem rvc_zext (h16 : BitVec 16) (hr : RV64_Arch_Model.isRVC h16 = true) :
    ((h16.zeroExtend 32).toNat < 0x10000 && (h16.zeroExtend 32).toNat &&& 3 != 3) = true := by
  have hl := low2_toNat h16
  simp only [RV64_Arch_Model.isRVC, Bool.not_eq_true', beq_eq_false_iff_ne, ne_eq] at hr
  have h3 : h16.toNat % 4 ≠ 3 := by
    intro h; apply hr; apply BitVec.eq_of_toNat_eq; rw [hl, h]; rfl
  have hlt := h16.isLt
  simp only [BitVec.truncate_eq_setWidth, BitVec.toNat_setWidth, toNat_and3, Bool.and_eq_true, decide_eq_true_eq,
    bne_iff_ne, ne_eq]
  refine ⟨by omega, by omega⟩

theorem extract_zext (h16 : BitVec 16) : (h16.zeroExtend 32).extractLsb 15 0 = h16 := by
  apply BitVec.eq_of_toNat_eq
  have hlt := h16.isLt
  simp [BitVec.extractLsb_toNat, BitVec.toNat_setWidth]
  omega

/-- A 32-bit word with low bits 0b11 is no parcel for the fold. -/
theorem rvc_base {w : BitVec 32} (hw : w.extractLsb 1 0 = 0b11#2) :
    (w.toNat < 0x10000 && w.toNat &&& 3 != 3) = false := by
  have hl := low2_toNat w
  rw [hw] at hl
  simp only [toNat_and3, Bool.and_eq_false_iff, decide_eq_false_iff_not, bne_eq_false_iff_eq]
  right
  have : (0b11#2 : BitVec 2).toNat = 3 := rfl
  omega

/-- The bytes an instruction writes, on two machines with the same registers and translation state. -/
theorem footOf_congr {m m' : RV64_Arch_Model.Machine} (h : SameX m m') (hx : m'.x = m.x) (i : RV64_Arch_Model.Instr) :
    footOf m' i = footOf m i := by
  have hrx : RV64_Arch_Model.rX_bits m' = RV64_Arch_Model.rX_bits m := by funext r; simp only [RV64_Arch_Model.rX_bits, hx]
  have hmo : LIFTRV64Sail.Run.memOf m' i = LIFTRV64Sail.Run.memOf m i := by
    cases i <;> simp only [LIFTRV64Sail.Run.memOf, hrx]
  have hxl : RV64_Arch_Model.xlatPA m' = RV64_Arch_Model.xlatPA m := by funext v ac; exact xlatPA_congrX h v ac
  unfold footOf
  rw [hmo, hxl]

/-- **The bytes the runner's page-table fold writes** after the step from `m` with result `st` (`Run.fold`): a retired
instruction's (`footOf`), on the machine after the fetch, the instruction decoded from the step's word as the fold
decodes it. -/
def foldFoot (m : RV64_Arch_Model.Machine) (st : RV64_Arch_Model.Step) : Option (Nat × Nat) :=
  match st with
  | .Step_Execute .Retire_Success w =>
    let rvc := w.toNat < 0x10000 && w.toNat &&& 3 != 3
    let i := if rvc then RV64_Arch_Model.ext_decode_compressed (w.extractLsb 15 0) else RV64_Arch_Model.ext_decode m w
    footOf (RV64_Arch_Model.fetch m).2 i
  | _ => none

/-- The byte `k` is one the fold writes (`foldFoot`). -/
def foldIn (m : RV64_Arch_Model.Machine) (st : RV64_Arch_Model.Step) (k : Nat) : Prop :=
  match foldFoot m st with
  | some (pa, wd) => pa ≤ k ∧ k < pa + wd
  | none => False

theorem fold_inner (pages : Std.HashMap Nat ByteArray) (mf m' : RV64_Arch_Model.Machine) (i : RV64_Arch_Model.Instr) :
    (match LIFTRV64Sail.Run.memOf mf i with
      | some (va, some (_, wd)) =>
        let pa := match RV64_Arch_Model.xlatPA mf (BitVec.ofNat 64 va) (LIFTRV64Sail.Run.accOf i) with
          | .Ok pa => pa.toNat | .Err _ => va
        let t := LIFTRV64Sail.Run.setPages pages m'.mem pa wd
        (t, { m' with mem := LIFTRV64Sail.Run.memOfPages t })
      | some (va, none) =>
        match i with
        | .AMO _ _ _ _ _ wd _ =>
          let pa := match RV64_Arch_Model.xlatPA mf (BitVec.ofNat 64 va) .ReadWrite with
            | .Ok pa => pa.toNat | .Err _ => va
          let t := LIFTRV64Sail.Run.setPages pages m'.mem pa wd
          (t, { m' with mem := LIFTRV64Sail.Run.memOfPages t })
        | _ => (pages, m')
      | none => (pages, m')) =
    match footOf mf i with
      | some (pa, wd) => (LIFTRV64Sail.Run.setPages pages m'.mem pa wd,
          { m' with mem := LIFTRV64Sail.Run.memOfPages (LIFTRV64Sail.Run.setPages pages m'.mem pa wd) })
      | none => (pages, m') := by
  unfold footOf
  rcases LIFTRV64Sail.Run.memOf mf i with _ | ⟨va, _ | ⟨v, wd⟩⟩
  · rfl
  · cases i <;> rfl
  · rfl

/-- `Run.fold` writes `foldFoot`'s bytes of the step's memory into the page table, and gives the machine the table's
memory; it changes nothing else. -/
theorem fold_eq (pages : Std.HashMap Nat ByteArray) (m : RV64_Arch_Model.Machine) (st : RV64_Arch_Model.Step)
    (m' : RV64_Arch_Model.Machine) :
    LIFTRV64Sail.Run.fold pages m st m' = match foldFoot m st with
      | some (pa, wd) => (LIFTRV64Sail.Run.setPages pages m'.mem pa wd,
          { m' with mem := LIFTRV64Sail.Run.memOfPages (LIFTRV64Sail.Run.setPages pages m'.mem pa wd) })
      | none => (pages, m') := by
  obtain ⟨t, ht⟩ := fetch_frame m
  have hmo : ∀ i, LIFTRV64Sail.Run.memOf (RV64_Arch_Model.fetch m).2 i = LIFTRV64Sail.Run.memOf m i := by
    intro i; rw [ht]; rfl
  cases st with
  | Step_Pending_Interrupt _ _ => rfl
  | Step_Fetch_Failure _ _ => rfl
  | Step_Execute r w =>
    cases r with
    | Retire_Success =>
      simp only [LIFTRV64Sail.Run.fold, foldFoot]
      rw [← hmo]
      exact fold_inner pages (RV64_Arch_Model.fetch m).2 m' _
    | _ => rfl

theorem try_step_parts (m : RV64_Arch_Model.Machine) :
    (RV64_Arch_Model.try_step m).1 =
        (RV64_Arch_Model.run_hart_active { m with minstret_increment := RV64_Arch_Model.should_inc_minstret m m.priv }).1 ∧
      (RV64_Arch_Model.try_step m).2.mem =
        (RV64_Arch_Model.run_hart_active { m with minstret_increment := RV64_Arch_Model.should_inc_minstret m m.priv }).2.mem := by
  unfold RV64_Arch_Model.try_step
  dsimp only
  generalize RV64_Arch_Model.run_hart_active { m with minstret_increment := RV64_Arch_Model.should_inc_minstret m m.priv } = R
  obtain ⟨st, m2⟩ := R
  dsimp only
  refine ⟨rfl, ?_⟩
  cases st with
  | Step_Pending_Interrupt i p =>
    dsimp only; split <;> simp [RV64_Arch_Model.tick_pc, RV64_Arch_Model.Machine.setCsr, handle_interrupt_mem]
  | Step_Fetch_Failure v e =>
    dsimp only; split <;> simp [RV64_Arch_Model.tick_pc, RV64_Arch_Model.Machine.setCsr, handle_exception_mem]
  | Step_Execute r w =>
    cases r <;> dsimp only <;> split <;>
      simp [RV64_Arch_Model.tick_pc, RV64_Arch_Model.Machine.setCsr, RV64_Arch_Model.set_next_pc, handle_exception_mem,
        exception_handler_mem]

/-- **A step changes memory only at the bytes the page-table fold writes** (`foldIn`: a retired store's, SC's or AMO's,
at its physical address on the machine after the fetch, as `Run.fold` computes it), for every step. -/
theorem try_step_frame_all (m : RV64_Arch_Model.Machine) :
    ∀ k, ¬ foldIn m (RV64_Arch_Model.try_step m).1 k → (RV64_Arch_Model.try_step m).2.mem k = m.mem k := by
  intro k hk
  obtain ⟨h1, h2⟩ := try_step_parts m
  rw [h1] at hk
  rw [h2]
  generalize RV64_Arch_Model.should_inc_minstret m m.priv = b at hk ⊢
  have hdi : RV64_Arch_Model.dispatchInterrupt { m with minstret_increment := b } m.priv =
      RV64_Arch_Model.dispatchInterrupt m m.priv := rfl
  have hF := fetch_inc m b
  obtain ⟨t, ht⟩ := fetch_frame m
  cases hd : RV64_Arch_Model.dispatchInterrupt m m.priv with
  | some q =>
    obtain ⟨i, p⟩ := q
    have ha : RV64_Arch_Model.run_hart_active { m with minstret_increment := b } =
        (.Step_Pending_Interrupt i p, { m with minstret_increment := b }) := by
      simp only [RV64_Arch_Model.run_hart_active, hdi, hd]
    rw [ha]
  | none =>
    cases hfa : (RV64_Arch_Model.fetch m).1 with
    | F_Error e addr =>
      have ha : RV64_Arch_Model.run_hart_active { m with minstret_increment := b } =
          (.Step_Fetch_Failure addr e, { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }) := by
        simp only [RV64_Arch_Model.run_hart_active, hdi, hd, hF, hfa]
      rw [ha]
      show (RV64_Arch_Model.fetch m).2.mem k = m.mem k
      rw [ht]
    | F_RVC h16 =>
      cases hz : RV64_Arch_Model.currentlyEnabled { (RV64_Arch_Model.fetch m).2 with minstret_increment := b } .Ext_Zca
      · have ha : RV64_Arch_Model.run_hart_active { m with minstret_increment := b } =
            (.Step_Execute .Illegal_Instruction (h16.zeroExtend 32),
              { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }) := by
          simp only [RV64_Arch_Model.run_hart_active, hdi, hd, hF, hfa, hz, Bool.false_eq_true, ite_false]
        rw [ha]
        show (RV64_Arch_Model.fetch m).2.mem k = m.mem k
        rw [ht]
      · have ha : RV64_Arch_Model.run_hart_active { m with minstret_increment := b } =
            (.Step_Execute (RV64_Arch_Model.execute (RV64_Arch_Model.set_next_pc
                { (RV64_Arch_Model.fetch m).2 with minstret_increment := b } ((RV64_Arch_Model.fetch m).2.pc + 2#64))
                (RV64_Arch_Model.ext_decode_compressed h16)).1 (h16.zeroExtend 32),
              (RV64_Arch_Model.execute (RV64_Arch_Model.set_next_pc
                { (RV64_Arch_Model.fetch m).2 with minstret_increment := b } ((RV64_Arch_Model.fetch m).2.pc + 2#64))
                (RV64_Arch_Model.ext_decode_compressed h16)).2) := by
          simp only [RV64_Arch_Model.run_hart_active, hdi, hd, hF, hfa, hz, ite_true]
        rw [ha] at hk ⊢
        dsimp only at hk ⊢
        have hmx : (RV64_Arch_Model.set_next_pc { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }
            ((RV64_Arch_Model.fetch m).2.pc + 2#64)).mem = m.mem := by
          show (RV64_Arch_Model.fetch m).2.mem = m.mem
          rw [ht]
        by_cases hr : (RV64_Arch_Model.execute (RV64_Arch_Model.set_next_pc
            { (RV64_Arch_Model.fetch m).2 with minstret_increment := b } ((RV64_Arch_Model.fetch m).2.pc + 2#64))
            (RV64_Arch_Model.ext_decode_compressed h16)).1 = .Retire_Success
        · rw [hr] at hk
          have hfoot : foldFoot m (.Step_Execute .Retire_Success (h16.zeroExtend 32)) =
              footOf (RV64_Arch_Model.set_next_pc { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }
                ((RV64_Arch_Model.fetch m).2.pc + 2#64)) (RV64_Arch_Model.ext_decode_compressed h16) := by
            simp only [foldFoot, rvc_zext h16 (fetch_rvc hfa), ite_true, extract_zext]
            exact footOf_congr (m := RV64_Arch_Model.set_next_pc { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }
              ((RV64_Arch_Model.fetch m).2.pc + 2#64)) (m' := (RV64_Arch_Model.fetch m).2) ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩ rfl _
          have hk' : ¬ inFoot (RV64_Arch_Model.set_next_pc { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }
              ((RV64_Arch_Model.fetch m).2.pc + 2#64)) (RV64_Arch_Model.ext_decode_compressed h16) k := by
            unfold inFoot; rw [← hfoot]; exact hk
          rw [execute_frame_all _ _ k hk', hmx]
        · rw [execute_nonret hr, hmx]
    | F_Base w =>
      have hlow : w.extractLsb 1 0 = 0b11#2 := fetch_base_low (a := m) hfa
      have hdec : RV64_Arch_Model.ext_decode { (RV64_Arch_Model.fetch m).2 with minstret_increment := b } w =
          RV64_Arch_Model.ext_decode m w := by
        rw [ht]; rfl
      have ha : RV64_Arch_Model.run_hart_active { m with minstret_increment := b } =
          (.Step_Execute (RV64_Arch_Model.execute (RV64_Arch_Model.set_next_pc
              { (RV64_Arch_Model.fetch m).2 with minstret_increment := b } ((RV64_Arch_Model.fetch m).2.pc + 4#64))
              (RV64_Arch_Model.ext_decode m w)).1 w,
            (RV64_Arch_Model.execute (RV64_Arch_Model.set_next_pc
              { (RV64_Arch_Model.fetch m).2 with minstret_increment := b } ((RV64_Arch_Model.fetch m).2.pc + 4#64))
              (RV64_Arch_Model.ext_decode m w)).2) := by
        simp only [RV64_Arch_Model.run_hart_active, hdi, hd, hF, hfa, hdec]
      rw [ha] at hk ⊢
      dsimp only at hk ⊢
      have hmx : (RV64_Arch_Model.set_next_pc { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }
          ((RV64_Arch_Model.fetch m).2.pc + 4#64)).mem = m.mem := by
        show (RV64_Arch_Model.fetch m).2.mem = m.mem
        rw [ht]
      by_cases hr : (RV64_Arch_Model.execute (RV64_Arch_Model.set_next_pc
          { (RV64_Arch_Model.fetch m).2 with minstret_increment := b } ((RV64_Arch_Model.fetch m).2.pc + 4#64))
          (RV64_Arch_Model.ext_decode m w)).1 = .Retire_Success
      · rw [hr] at hk
        have hfoot : foldFoot m (.Step_Execute .Retire_Success w) =
            footOf (RV64_Arch_Model.set_next_pc { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }
              ((RV64_Arch_Model.fetch m).2.pc + 4#64)) (RV64_Arch_Model.ext_decode m w) := by
          simp only [foldFoot, rvc_base hlow, Bool.false_eq_true, ite_false]
          exact footOf_congr (m := RV64_Arch_Model.set_next_pc { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }
            ((RV64_Arch_Model.fetch m).2.pc + 4#64)) (m' := (RV64_Arch_Model.fetch m).2) ⟨⟨rfl, rfl, rfl⟩, rfl, rfl⟩ rfl _
        have hk' : ¬ inFoot (RV64_Arch_Model.set_next_pc { (RV64_Arch_Model.fetch m).2 with minstret_increment := b }
            ((RV64_Arch_Model.fetch m).2.pc + 4#64)) (RV64_Arch_Model.ext_decode m w) k := by
          unfold inFoot; rw [← hfoot]; exact hk
        rw [execute_frame_all _ _ k hk', hmx]
      · rw [execute_nonret hr, hmx]

/-- `run_hart_active` changes memory only through `execute`: its machine's memory is the start's, or `execute`'s on a
machine with the start's memory. -/
theorem run_hart_active_mem (m : RV64_Arch_Model.Machine) :
    (RV64_Arch_Model.run_hart_active m).2.mem = m.mem ∨
      ∃ m1 i, m1.mem = m.mem ∧ (RV64_Arch_Model.run_hart_active m).2.mem = (RV64_Arch_Model.execute m1 i).2.mem := by
  have hf := fetch_mem m
  unfold RV64_Arch_Model.run_hart_active
  split
  · exact Or.inl rfl
  · split
    · next heq => rw [heq] at hf; exact Or.inl hf
    · next heq =>
      split
      · rw [heq] at hf; exact Or.inr ⟨_, _, by exact hf, rfl⟩
      · rw [heq] at hf; exact Or.inl hf
    · next heq => rw [heq] at hf; exact Or.inr ⟨_, _, by exact hf, rfl⟩

/-- **A step changes no memory at or above 2^32.** -/
theorem try_step_high (m : RV64_Arch_Model.Machine) (k : Nat) (hk : 2 ^ 32 ≤ k) :
    (RV64_Arch_Model.try_step m).2.mem k = m.mem k := by
  rw [(try_step_parts m).2]
  rcases run_hart_active_mem { m with minstret_increment := RV64_Arch_Model.should_inc_minstret m m.priv } with
    h | ⟨m1, i, h1, h2⟩
  · rw [h]
  · rw [h2, execute_high m1 i k hk, h1]

theorem driverStep_fst (m : RV64_Arch_Model.Machine) (cnt : Nat) :
    (RV64_Arch_Model.driverStep m cnt).1 = (RV64_Arch_Model.try_step m).1 := by
  unfold RV64_Arch_Model.driverStep
  dsimp only
  split <;> rfl

theorem driverStep_mem (m : RV64_Arch_Model.Machine) (cnt : Nat) :
    (RV64_Arch_Model.driverStep m cnt).2.1.mem = (RV64_Arch_Model.try_step m).2.mem := by
  unfold RV64_Arch_Model.driverStep
  dsimp only
  split
  · exact tick_clock_mem _
  · rfl

/-- **A driver step changes memory only at the bytes the page-table fold writes**, for every step. -/
theorem driverStep_frame_all (m : RV64_Arch_Model.Machine) (cnt : Nat) :
    ∀ k, ¬ foldIn m (RV64_Arch_Model.driverStep m cnt).1 k → (RV64_Arch_Model.driverStep m cnt).2.1.mem k = m.mem k := by
  intro k hk
  rw [driverStep_fst] at hk
  rw [driverStep_mem]
  exact try_step_frame_all m k hk

/-- **A driver step changes no memory at or above 2^32**, for every step: it writes RAM or ROM only. -/
theorem driverStep_high (m : RV64_Arch_Model.Machine) (cnt k : Nat) (hk : 2 ^ 32 ≤ k) :
    (RV64_Arch_Model.driverStep m cnt).2.1.mem k = m.mem k := by
  rw [driverStep_mem]
  exact try_step_high m k hk

/-! ## The fold keeps the memory -/

/-- **The runner's page-table fold keeps the memory, for every step**: from a table whose pages hold 4096 bytes and
whose memory is the machine's, after a driver step the fold gives the machine the step's memory, and the table after
the fold has 4096-byte pages and is the folded machine's memory. -/
theorem fold_step_all {pages : Std.HashMap Nat ByteArray} {m : RV64_Arch_Model.Machine} (cnt : Nat)
    (hp : LIFTRV64Sail.Run.PagesOK pages) (hi : LIFTRV64Sail.Run.memOfPages pages = m.mem) :
    (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).2.mem =
        (RV64_Arch_Model.driverStep m cnt).2.1.mem ∧
      LIFTRV64Sail.Run.PagesOK
        (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).1 ∧
      LIFTRV64Sail.Run.memOfPages
          (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).1 =
        (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).2.mem := by
  have hfr := try_step_frame_all m
  have hst := driverStep_fst m cnt
  have hdm := driverStep_mem m cnt
  rw [fold_eq]
  generalize hD : RV64_Arch_Model.driverStep m cnt = D at hst hdm
  obtain ⟨st, m', cnt'⟩ := D
  simp only at hst hdm ⊢
  subst hst
  cases hF : foldFoot m (RV64_Arch_Model.try_step m).1 with
  | none =>
    refine ⟨rfl, hp, ?_⟩
    funext k
    rw [hi, hdm, hfr k (by simp only [foldIn, hF]; exact id)]
  | some q =>
    obtain ⟨pa, wd⟩ := q
    obtain ⟨hp', hs⟩ := LIFTRV64Sail.Run.setPages_spec hp m'.mem pa wd
    refine ⟨funext fun k => ?_, hp', rfl⟩
    show LIFTRV64Sail.Run.memOfPages (LIFTRV64Sail.Run.setPages pages m'.mem pa wd) k = m'.mem k
    rw [hs k]
    split
    · rfl
    · next hk =>
      rw [hi, hdm, hfr k (by simp only [foldIn, hF]; exact hk)]

/-- `Run.fold`'s machine is the step's machine with another memory. -/
theorem fold_fields (pages : Std.HashMap Nat ByteArray) (m : RV64_Arch_Model.Machine) (st : RV64_Arch_Model.Step)
    (m' : RV64_Arch_Model.Machine) :
    (LIFTRV64Sail.Run.fold pages m st m').2 = { m' with mem := (LIFTRV64Sail.Run.fold pages m st m').2.mem } := by
  unfold LIFTRV64Sail.Run.fold
  dsimp only
  repeat' split
  all_goals rfl

/-- **The fold gives the step's machine**: from a table whose pages hold 4096 bytes and whose memory is the machine's,
the machine `Run.fold` gives after a driver step is the step's machine. -/
theorem fold_step_machine {pages : Std.HashMap Nat ByteArray} {m : RV64_Arch_Model.Machine} (cnt : Nat)
    (hp : LIFTRV64Sail.Run.PagesOK pages) (hi : LIFTRV64Sail.Run.memOfPages pages = m.mem) :
    (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).2 =
      (RV64_Arch_Model.driverStep m cnt).2.1 := by
  rw [fold_fields, (fold_step_all cnt hp hi).1]

/-- **`RV64_Arch_Model`'s run loop**: at most `n` driver steps (`RV64_Arch_Model.driverStep`), until HTIF reports the end
(`Run.run`'s loop without its page table). -/
def driverRun (m : RV64_Arch_Model.Machine) (cnt : Nat) : Nat → RV64_Arch_Model.Machine × Nat × LIFTRV64Sail.Run.Stop
  | 0 => (m, 0, .fuel)
  | n + 1 =>
    if m.htif.done then (m, n + 1, .done)
    else
      let (_, m', cnt') := RV64_Arch_Model.driverStep m cnt
      driverRun m' cnt' n

/-- **The runner's loop is `RV64_Arch_Model`'s run loop, for every step**: from a table whose pages hold 4096 bytes and whose
memory is the machine's, `Run.run` (the loop `lift_run64` runs, with its page table) gives the same machine, the same
stop and the same steps left as `driverRun` (the loop of driver steps, with no page table). -/
theorem run_eq_driverRun : ∀ (n : Nat) (pages : Std.HashMap Nat ByteArray) (m : RV64_Arch_Model.Machine) (cnt : Nat),
    LIFTRV64Sail.Run.PagesOK pages → LIFTRV64Sail.Run.memOfPages pages = m.mem →
    LIFTRV64Sail.Run.run pages m cnt n = driverRun m cnt n
  | 0, _, _, _, _, _ => rfl
  | n + 1, pages, m, cnt, hp, hi => by
    by_cases hd : m.htif.done = true
    · simp [LIFTRV64Sail.Run.run, driverRun, hd]
    · have hd' : m.htif.done = false := by simpa using hd
      obtain ⟨h1, h2, h3⟩ := fold_step_all cnt hp hi
      have e1 : LIFTRV64Sail.Run.run pages m cnt (n + 1) = LIFTRV64Sail.Run.run
          (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).1
          (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).2
          (RV64_Arch_Model.driverStep m cnt).2.2 n := by
        simp only [LIFTRV64Sail.Run.run, hd', Bool.false_eq_true, ite_false]
      have e2 : driverRun m cnt (n + 1) =
          driverRun (RV64_Arch_Model.driverStep m cnt).2.1 (RV64_Arch_Model.driverStep m cnt).2.2 n := by
        simp only [driverRun, hd', Bool.false_eq_true, ite_false]
      rw [e1, e2, fold_step_machine cnt hp hi]
      exact run_eq_driverRun n _ _ _ h2 (h3.trans h1)

/-- **The runner's run from a program image is `driverRun`** from the same start: the image's table has 4096-byte
pages, and its memory is the start's (`Run.start` takes `memOfImage`). -/
theorem run_image_eq_driverRun (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    LIFTRV64Sail.Run.run (LIFTRV64Sail.Run.pagesOfImage img) (LIFTRV64Sail.Run.start img tohost) 0 n =
      driverRun (LIFTRV64Sail.Run.start img tohost) 0 n :=
  run_eq_driverRun n _ _ 0 (LIFTRV64Sail.Run.pagesOfImage_ok img) rfl

end LIFTRV64Sail.Sail_Bridge
