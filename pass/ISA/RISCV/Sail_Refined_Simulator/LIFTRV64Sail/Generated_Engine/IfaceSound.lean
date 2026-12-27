/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `generated`: the compiler's target proved against `RV64_Arch_Model`

RV32's `Generated_Engine/IfaceSound.lean` at RV64. `fastIface` (`Generated_Engine/Iface.lean`) is the compiler's target
on `Fast_Engine`'s state. This module proves its interface lemmas against `archIface` (`ISemIface.lean`), once per
operation, under `Fast_Engine`'s invariant (`Inv`, `Fast_Arch_Proof/Slow.lean`), and from them, by the compiler's
theorem (`LIFT.ISem.compileRun_sound`), the compiler's theorem for RV64 on `Fast_Engine`'s state:
- the view `cview m s` is `RV64_Arch_Model`'s machine as an instruction of the fast path leaves it so far (`afterExec`,
  `Fast_Arch_Proof/Fin.lean`): the state before the instruction `m`, with the next pc, the registers (with the pending
  write, `CS.regs`) and the memory of `s`; at the start (`start m`) it is `preExec m`, the machine `RV64_Arch_Model`'s
  step runs `execute` on (`cview_start`);
- `COk m s`: `Inv m`, x0 of `s`'s registers (`CS.regs`) reads 0, and `s`'s pages are in shape;
- `fastIface_sound`: `fastIface.Sound archIface cview COk`. Registers are `rX_bits_view` and `wX_bits_view`
  (`Fast_Arch_Proof/Regs.lean`); a load or store that `fastIface` makes (`ramOK` of `xlR`/`xlW`) is `archRdMem` or
  `archWrMem` at that translation, a plain RAM access with no TLB fill (`archRdMem_fast`, `archWrMem_fast`,
  `Fast_Arch_Proof/Map.lean`) of the pages' bytes (`rd*_view`, `wr*_view`); `misa` is the view's; and **the CSR write
  the target makes**, the TLB fill of a load's translation (`xlatRCsr`), is `archWrCsr`'s `xlatFill` of a Bare or
  software-TLB-hit translation, which changes nothing (`xlatFill_R`, `Fast_Arch_Proof/Xlat.lean`);
- `compileRun_arch`: when the code of a term returns, the term run on `preExec m` (as `archRun`, in the form of
  `RV64_Arch_Model.execute`'s result) gives the same outcome and `afterExec (view m).1 pc' x' pages'` of the code's state
  (its registers `CS.regs`, with the pending write): exactly what `fast_retire` (`Fast_Arch_Proof/FastStep.lean`)
  takes for a step on the fast path.
Kernel-only; gated in `LIFTRV64Sail/Audit.lean`.
-/
import LIFTRV64Sail.Generated_Engine.Iface
import LIFTRV64Sail.Fast_Arch_Proof.FastStep

namespace LIFTRV64Sail.Generated_Engine

open LIFT LIFT.ISem LIFTRV64Sail.ISem LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Fast_Arch_Proof
  LIFTRV64Sail.RV64_Arch_Model

/-- The view of compiled code's state `s` from the state before the instruction `m`: `RV64_Arch_Model`'s machine as an
instruction of the fast path leaves it so far (`afterExec`). -/
def cview (m : M) (s : CS) : Machine := afterExec (view m).1 s.npc s.regs s.pages

/-- What compiled code keeps: `Fast_Engine`'s invariant on the state before the instruction, and in its own state
registers (with the pending write) whose x0 reads 0 and pages in shape. -/
def COk (m : M) (s : CS) : Prop := Inv m ∧ rget s.regs 0 = 0 ∧ LIFTRV32Sail.Fast_Arch_Proof.PagesOK s.pages

/-- At the start, the view is the machine `RV64_Arch_Model`'s step runs `execute` on. -/
theorem cview_start (m : M) : cview m (start m) = preExec m := by
  simp only [cview, start, CS.regs, Bool.cond_false, afterExec, preExec, set_next_pc, view, pc4_toBitVec,
    viewMem64_viewMem64]

theorem cok_start (m : M) (h : Inv m) : COk m (start m) := ⟨h, h.x0, h.pages⟩

theorem regIdx_abs (r : UInt32) : (regIdx r).val.toBitVec.setWidth 5 = r.toBitVec.setWidth 5 := by
  apply BitVec.eq_of_toNat_eq
  simp only [regIdx, Reg.ofLow, BitVec.toNat_setWidth, UInt32.toNat_toBitVec, UInt32.toNat_and]
  rw [show (31 : UInt32).toNat = 2 ^ 5 - 1 from rfl, Nat.and_two_pow_sub_one_eq_mod, Nat.mod_mod]

/-- The view agrees with the state's `K.a` on what translation reads. -/
theorem cview_sameXl (m : M) (s : CS) : SameXl m.k.a (cview m s) := ⟨rfl, rfl, rfl, rfl⟩

/-- The view's memory: `s`'s pages below 2^32, `K.a`'s memory above. -/
theorem cview_mem (m : M) (s : CS) : (cview m s).mem = viewMem64 s.pages m.k.a.mem := by
  simp only [cview, afterExec, view, viewMem64_viewMem64]

/-- The view's memory is `s`'s pages (what the superpage's walk reads). -/
theorem cview_sameMem (m : M) (s : CS) (h : COk m s) : SameMem m.k.a (cview m s) s.pages :=
  ⟨h.2.2, ⟨_, cview_mem m s⟩, rfl⟩

theorem rdMemF_none (h : Hot) (pages : Pages) (n : Nat) (a : UInt64) (h1 : n ≠ 1) (h2 : n ≠ 2) (h4 : n ≠ 4)
    (h8 : n ≠ 8) : rdMemF h pages n a = none := by
  unfold rdMemF; split <;> simp_all

theorem wrMemF_none (h : Hot) (pages : Pages) (n : Nat) (a : UInt64) (v : Word (8 * n)) (h1 : n ≠ 1) (h2 : n ≠ 2)
    (h4 : n ≠ 4) (h8 : n ≠ 8) : wrMemF h pages n a v = none := by
  unfold wrMemF; split <;> simp_all

/-- A load `fastIface` makes, through `archRdMem` on the view: the bytes of `s`'s pages at the translation. -/
theorem rd_cview (m : M) (s : CS) (h : COk m s) (a mask : UInt64) (n : Nat)
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7))
    (hr : ramOK m.k.hot (xlR m.k.hot s.pages a) mask = true) :
    archRdMem (cview m s) n a.toBitVec =
      .ok (readBytes (viewMem64 s.pages m.k.a.mem) n (xlR m.k.hot s.pages a).toUInt32.toNat) := by
  rw [archRdMem_fast m h.1 (cview m s) (cview_sameXl m s) s.pages (cview_sameMem m s h) a mask n hw hr, cview_mem,
    (ramOK_al _ _ _ n hw hr).2.2]

/-- A store `fastIface` makes, through `archWrMem` on the view: no fault, and the view of `s` with the new pages,
given the new pages' bytes. -/
theorem wr_cview (m : M) (s : CS) (h : COk m s) (a mask : UInt64) (n : Nat)
    (hw : (n = 1 ∧ mask = 0) ∨ (n = 2 ∧ mask = 1) ∨ (n = 4 ∧ mask = 3) ∨ (n = 8 ∧ mask = 7))
    (hr : ramOK m.k.hot (xlW m.k.hot s.pages a) mask = true) (d : BitVec (8 * n)) (pages' : Pages)
    (hmem : viewMem64 pages' m.k.a.mem =
      writeBytes (viewMem64 s.pages m.k.a.mem) (xlW m.k.hot s.pages a).toUInt32.toNat n d) :
    archWrMem (cview m s) n a.toBitVec d = (none, cview m { s with pages := pages' }) := by
  rw [archWrMem_fast m h.1 (cview m s) (cview_sameXl m s) s.pages (cview_sameMem m s h) a mask n hw hr d]
  rw [(ramOK_al _ _ _ n hw hr).2.2] at hmem
  have e : writeBytes (cview m s).mem (xlW m.k.hot s.pages a).toBitVec.toNat n d = (cview m { s with pages := pages' }).mem := by
    rw [cview_mem, cview_mem, UInt64.toNat_toBitVec, hmem]
  show (none, { cview m s with mem := writeBytes (cview m s).mem (xlW m.k.hot s.pages a).toBitVec.toNat n d }) = _
  rw [e]
  rfl

theorem hw1 : (1 = 1 ∧ (0 : UInt64) = 0) ∨ (1 = 2 ∧ (0 : UInt64) = 1) ∨ (1 = 4 ∧ (0 : UInt64) = 3) ∨
    (1 = 8 ∧ (0 : UInt64) = 7) := .inl ⟨rfl, rfl⟩
theorem hw2 : (2 = 1 ∧ (1 : UInt64) = 0) ∨ (2 = 2 ∧ (1 : UInt64) = 1) ∨ (2 = 4 ∧ (1 : UInt64) = 3) ∨
    (2 = 8 ∧ (1 : UInt64) = 7) := .inr (.inl ⟨rfl, rfl⟩)
theorem hw4 : (4 = 1 ∧ (3 : UInt64) = 0) ∨ (4 = 2 ∧ (3 : UInt64) = 1) ∨ (4 = 4 ∧ (3 : UInt64) = 3) ∨
    (4 = 8 ∧ (3 : UInt64) = 7) := .inr (.inr (.inl ⟨rfl, rfl⟩))
theorem hw8 : (8 = 1 ∧ (7 : UInt64) = 0) ∨ (8 = 2 ∧ (7 : UInt64) = 1) ∨ (8 = 4 ∧ (7 : UInt64) = 3) ∨
    (8 = 8 ∧ (7 : UInt64) = 7) := .inr (.inr (.inr ⟨rfl, rfl⟩))

/-- The TLB fill's test (`wrCsrF`): data accesses not translated, or a hit of the software TLB for a read. Then the
fill changes nothing: a Bare translation (`bareD_ok`), or a translation that is not a miss (`xlatFill_R`). -/
theorem xlatFill_R_fill (m : M) (h : Inv m) (a' : RV64_Arch_Model.Machine) (hs : SameXl m.k.a a') (pages : Pages)
    (hm : SameMem m.k.a a' pages) (va : UInt64)
    (hc : (m.k.hot.bareD || look m.k.hot.tags m.k.hot.pas m.k.hot.sp pages 2 va != 0) = true) :
    RV64_Arch_Model.xlatFill a' va.toBitVec .Read = a' := by
  by_cases hb : m.k.hot.bareD = true
  · have hb' : bareDOf m.k.a = true := by rw [h.hot] at hb; exact hb
    unfold RV64_Arch_Model.xlatFill
    rw [bareD_ok m.k.a a' hs hb' _ _ (.inl rfl)]
  · have hl : (look m.k.hot.tags m.k.hot.pas m.k.hot.sp pages 2 va != 0) = true := by
      simpa [hb] using hc
    apply xlatFill_R m h a' hs pages hm va
    unfold xlR
    simp only [hb, Bool.false_eq_true, ↓reduceIte]
    simpa using hl

/-- **The interface lemmas of `fastIface`**: each operation is `archIface`'s on the view, the TLB fill of a load's
translation included. -/
theorem fastIface_sound : fastIface.Sound archIface cview COk where
  pc := fun {m s} _ => by
    show m.pc.toBitVec.setWidth 64 = m.pc.toBitVec
    exact BitVec.setWidth_eq _
  npc := fun {m s} _ => by
    show s.npc.toBitVec.setWidth 64 = s.npc.toBitVec
    exact BitVec.setWidth_eq _
  setPc := fun {m s} (v : UInt64) h => by
    refine ⟨h, ?_⟩
    show afterExec (view m).1 v s.regs s.pages =
      set_next_pc (afterExec (view m).1 s.npc s.regs s.pages) ((v : UInt64).toBitVec.setWidth 64)
    rw [BitVec.setWidth_eq]; rfl
  rdReg := fun {m s} (r : UInt32) h => by
    show (rget s.regs (regIdx r)).toBitVec.setWidth 64 = rX_bits (cview m s) ((r : UInt32).toBitVec.setWidth 5)
    rw [BitVec.setWidth_eq, ← regIdx_abs, rX_bits_view _ s.regs h.2.1 rfl (regIdx r)]
  wrReg := fun {m s} (r : UInt32) (v : UInt64) h => by
    -- the new state's registers are `rset s.regs (regIdx r) v` (`CS.regs` with the write pending)
    refine ⟨⟨h.1, by show rget (rset s.regs (regIdx r) v) 0 = 0; rw [rget_rset_zero]; exact h.2.1, h.2.2⟩, ?_⟩
    show afterExec (view m).1 s.npc (rset s.regs (regIdx r) v) s.pages =
      wX_bits (cview m s) ((r : UInt32).toBitVec.setWidth 5) ((v : UInt64).toBitVec.setWidth 64)
    rw [BitVec.setWidth_eq, ← regIdx_abs, wX_bits_view _ s.regs rfl (regIdx r)]
    rfl
  rdMem := fun {m s} n (a : UInt64) v h hv => by
    change rdMemF m.k.hot s.pages n a = some v at hv
    show archRdMem (cview m s) n ((a : UInt64).toBitVec.setWidth 64) = Except.ok (Word.abs v)
    rw [BitVec.setWidth_eq]
    by_cases h1 : n = 1
    · subst h1
      change (if ramOK m.k.hot (xlR m.k.hot s.pages a) 0 then some ((rd8 s.pages (xlR m.k.hot s.pages a).toUInt32).toUInt32 : UInt32)
        else none) = some v at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        rw [rd_cview m s h a 0 1 hw1 hr, ← rd8_view _ h.2.2]
        show _ = Except.ok (((rd8 s.pages (xlR m.k.hot s.pages a).toUInt32).toUInt32).toBitVec.setWidth 8)
        rw [UInt8.toBitVec_toUInt32, BitVec.setWidth_setWidth_of_le _ (by decide), BitVec.setWidth_eq]
      · simp at hv
    by_cases h2 : n = 2
    · subst h2
      change (if ramOK m.k.hot (xlR m.k.hot s.pages a) 1 then some ((rd16 s.pages (xlR m.k.hot s.pages a).toUInt32).toUInt32 : UInt32)
        else none) = some v at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, h32⟩ := ramOK_al _ _ _ 2 hw2 hr
        rw [rd_cview m s h a 1 2 hw2 hr, ← rd16_view _ h.2.2 _ _ (by rw [h32]; exact hal)]
        show _ = Except.ok (((rd16 s.pages (xlR m.k.hot s.pages a).toUInt32).toUInt32).toBitVec.setWidth 16)
        rw [UInt16.toBitVec_toUInt32, BitVec.setWidth_setWidth_of_le _ (by decide), BitVec.setWidth_eq]
      · simp at hv
    by_cases h4 : n = 4
    · subst h4
      change (if ramOK m.k.hot (xlR m.k.hot s.pages a) 3 then some (rd32 s.pages (xlR m.k.hot s.pages a).toUInt32 : UInt32)
        else none) = some v at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, h32⟩ := ramOK_al _ _ _ 4 hw4 hr
        rw [rd_cview m s h a 3 4 hw4 hr, ← rd32_view _ h.2.2 _ _ (by rw [h32]; exact hal)]
        show _ = Except.ok ((rd32 s.pages (xlR m.k.hot s.pages a).toUInt32).toBitVec.setWidth 32)
        rw [BitVec.setWidth_eq]
      · simp at hv
    by_cases h8 : n = 8
    · subst h8
      change (if ramOK m.k.hot (xlR m.k.hot s.pages a) 7 then some (rd64 s.pages (xlR m.k.hot s.pages a).toUInt32 : UInt64)
        else none) = some v at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, h32⟩ := ramOK_al _ _ _ 8 hw8 hr
        rw [rd_cview m s h a 7 8 hw8 hr, ← rd64_view _ h.2.2 _ _ (by rw [h32]; exact hal)]
        show _ = Except.ok ((rd64 s.pages (xlR m.k.hot s.pages a).toUInt32).toBitVec.setWidth 64)
        rw [BitVec.setWidth_eq]
      · simp at hv
    · rw [rdMemF_none _ _ _ _ h1 h2 h4 h8] at hv; simp at hv
  wrMem := fun {m s} n (a : UInt64) v s' h hv => by
    change (wrMemF m.k.hot s.pages n a v).map (fun p => { s with pages := p }) = some s' at hv
    show _ ∧ archWrMem (cview m s) n ((a : UInt64).toBitVec.setWidth 64) (Word.abs v) = (none, cview m s')
    rw [BitVec.setWidth_eq]
    by_cases h1 : n = 1
    · subst h1
      change (if ramOK m.k.hot (xlW m.k.hot s.pages a) 0 then some (wr8 s.pages (xlW m.k.hot s.pages a).toUInt32 (v : UInt32).toUInt8)
        else none).map (fun p => { s with pages := p }) = some s' at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hp, hm⟩ := wr8_view s.pages h.2.2 m.k.a.mem (xlW m.k.hot s.pages a).toUInt32 (v : UInt32).toUInt8
        refine ⟨⟨h.1, h.2.1, hp⟩, wr_cview m s h a 0 1 hw1 hr _ _ ?_⟩
        rw [hm]
        congr 1
      · simp at hv
    by_cases h2 : n = 2
    · subst h2
      change (if ramOK m.k.hot (xlW m.k.hot s.pages a) 1 then some (wr16 s.pages (xlW m.k.hot s.pages a).toUInt32 (v : UInt32))
        else none).map (fun p => { s with pages := p }) = some s' at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, h32⟩ := ramOK_al _ _ _ 2 hw2 hr
        obtain ⟨hp, hm⟩ := wr16_view s.pages h.2.2 m.k.a.mem (xlW m.k.hot s.pages a).toUInt32 (by rw [h32]; exact hal)
          (v : UInt32)
        exact ⟨⟨h.1, h.2.1, hp⟩, wr_cview m s h a 1 2 hw2 hr _ _ hm⟩
      · simp at hv
    by_cases h4 : n = 4
    · subst h4
      change (if ramOK m.k.hot (xlW m.k.hot s.pages a) 3 then some (wr32 s.pages (xlW m.k.hot s.pages a).toUInt32 (v : UInt32))
        else none).map (fun p => { s with pages := p }) = some s' at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, h32⟩ := ramOK_al _ _ _ 4 hw4 hr
        obtain ⟨hp, hm⟩ := wr32_view s.pages h.2.2 m.k.a.mem (xlW m.k.hot s.pages a).toUInt32 (by rw [h32]; exact hal)
          (v : UInt32)
        refine ⟨⟨h.1, h.2.1, hp⟩, wr_cview m s h a 3 4 hw4 hr _ _ ?_⟩
        rw [hm]
        show _ = writeBytes _ _ 4 ((v : UInt32).toBitVec.setWidth 32)
        rw [BitVec.setWidth_eq]
      · simp at hv
    by_cases h8 : n = 8
    · subst h8
      change (if ramOK m.k.hot (xlW m.k.hot s.pages a) 7 then some (wr64 s.pages (xlW m.k.hot s.pages a).toUInt32 (v : UInt64))
        else none).map (fun p => { s with pages := p }) = some s' at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, h32⟩ := ramOK_al _ _ _ 8 hw8 hr
        obtain ⟨hp, hm⟩ := wr64_view s.pages h.2.2 m.k.a.mem (xlW m.k.hot s.pages a).toUInt32 (by rw [h32]; exact hal)
          (v : UInt64)
        refine ⟨⟨h.1, h.2.1, hp⟩, wr_cview m s h a 7 8 hw8 hr _ _ ?_⟩
        rw [hm]
        show _ = writeBytes _ _ 8 ((v : UInt64).toBitVec.setWidth 64)
        rw [BitVec.setWidth_eq]
      · simp at hv
    · rw [wrMemF_none _ _ _ _ _ h1 h2 h4 h8] at hv; simp at hv
  rdCsr := fun {m s} n f _ hf => by
    change (if n = 0x301#12 then some (fun (m : M) (_ : CS) => (UInt64.ofBitVec m.k.a.csr.misa : UInt64))
      else none) = some f at hf
    split at hf
    · rename_i hn; subst hn
      obtain rfl := Option.some.inj hf
      show m.k.a.csr.misa.setWidth 64 = archRdCsr (cview m s) 0x301#12
      rw [BitVec.setWidth_eq]; rfl
    · simp at hf
  wrCsr := fun {m s} n f (v : UInt64) s' h hf hv => by
    change (if n = xlatRCsr then some (fun (m : M) (s : CS) (a : UInt64) => wrCsrF m.k.hot s a) else none) =
      some f at hf
    split at hf
    · rename_i hn; subst hn
      obtain rfl := Option.some.inj hf
      change (if (m.k.hot.bareD || look m.k.hot.tags m.k.hot.pas m.k.hot.sp s.pages 2 v != 0) = true then some s
        else none) = some s' at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        refine ⟨h, ?_⟩
        show cview m s = xlatFill (cview m s) ((v : UInt64).toBitVec.setWidth 64) .Read
        rw [BitVec.setWidth_eq, xlatFill_R_fill m h.1 (cview m s) (cview_sameXl m s) s.pages (cview_sameMem m s h) v hr]
      · simp at hv
    · simp at hf

/-- **The compiler's theorem for RV64 on `Fast_Engine`'s state.** When the code of a term `t` with the fields `env`
(keeping their forms `fm`) returns an outcome `o` and a state `s'` from the start of an instruction at `m`, the term
run on the fields' values (`env.absF fm`) on `RV64_Arch_Model`'s machine `preExec m` (the machine `RV64_Arch_Model`'s step runs
`execute` on) gives `o` and `RV64_Arch_Model`'s machine `afterExec (view m).1 s'.npc s'.regs s'.pages` (the registers with
the pending write); and `s'` keeps x0 and its pages in shape. -/
theorem compileRun_arch (m : M) (h : Inv m) {fm : List FForm} {Γ : List Ty}
    (t : Stmt isemSig64 ExceptionType Γ) (env : REnv Γ) (hfm : env.Holds fm) {o : Outcome ExceptionType 64}
    {s' : CS} (hc : compileRun fastIface fm t env m (start m) = some (o, s')) :
    COk m s' ∧ archRun t (env.absF fm) (preExec m) = (toResult o, afterExec (view m).1 s'.npc s'.regs s'.pages) := by
  obtain ⟨hok, hrun⟩ := compileRun_sound fastIface_sound t env m (start m) (cok_start m h) hfm hc
  refine ⟨hok, ?_⟩
  unfold archRun
  rw [← cview_start m, hrun]
  rfl

end LIFTRV64Sail.Generated_Engine
