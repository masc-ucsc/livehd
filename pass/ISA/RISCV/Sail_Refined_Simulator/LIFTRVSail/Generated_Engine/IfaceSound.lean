/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `generated`: the compiler's target proved against `Arch_Model` (milestone G3)

`fastIface` (`Generated_Engine/Iface.lean`) is the compiler's target on `Fast_Engine`'s state. This module proves its
interface lemmas against `archIface` (`ISemIface.lean`), once per operation, under `Fast_Engine`'s invariant
(M2.3's `Inv`, `PagesOK`), and from them, by the compiler's theorem (`LIFT.ISem.compileRun_sound`),
the compiler's theorem for RISC-V on `Fast_Engine`'s state:
- the view `cview m s` is `Arch_Model`'s machine as an instruction of the fast path leaves it so far
  (`afterExec`, M2.3): the state before the instruction `m`, with the next pc, the registers (with the
  pending write, `CS.regs`) and the memory of `s`; at the start (`start m`) it is `preExec m`, the
  machine `Arch_Model`'s step runs `execute` on;
- `COk m s`: `Inv m`, and the registers (`CS.regs`) and pages of `s` in shape;
- `fastIface_sound`: `fastIface.Sound archIface cview COk`. Registers are M2.3's `rX_bits_view` and
  `wX_bits_view`; a load or store that `fastIface` makes (`ramOK`) is a plain RAM access
  (`mem_read_ram`, `mem_write_ram`) of the pages' bytes (`rd8_view` …, `viewMem_wr8` …); `misa` is the
  view's;
- `compileRun_arch`: when the code of a term returns, the term run on `preExec m` (as `archRun`, in the
  form of `Arch_Model.execute`'s result) gives the same outcome and `afterExec (view m).1 pc' x' pages'` of the
  code's state (its registers `CS.regs`, with the pending write): exactly what M2.3's `fast_retire`
  takes for a step on the fast path.
Kernel-only; gated in `LIFTRVSail/Audit.lean`.
-/
import LIFTRVSail.Generated_Engine.Iface
import LIFTRVSail.ISemIface
import LIFTRVSail.Fast_Arch_Proof.Branch
import LIFTRVSail.Fast_Arch_Proof.Load
import LIFTRVSail.Fast_Arch_Proof.Store

namespace LIFTRVSail.Generated_Engine

open LIFT LIFT.ISem LIFTRV LIFTRVSail.Fast_Engine LIFTRVSail.Fast_Arch_Proof LIFTRVSail.ISem LIFTRVSail.Arch_Model

/-- The view of compiled code's state `s` from the state before the instruction `m`: `Arch_Model`'s machine
as an instruction of the fast path leaves it so far (`afterExec`). -/
def cview (m : M) (s : CS) : Machine := afterExec (view m).1 s.npc s.regs s.pages

/-- What compiled code keeps: `Fast_Engine`'s invariant on the state before the instruction, and 33
registers (with the pending write) with entry 0 zero and well-formed pages in its own state. -/
def COk (m : M) (s : CS) : Prop := Inv m ∧ s.regs.size = 33 ∧ s.regs[0]? = some 0 ∧ PagesOK s.pages

theorem cview_start (m : M) : cview m (start m) = preExec m := preExec_after m

theorem cok_start (m : M) (h : Inv m) : COk m (start m) := ⟨h, h.xsize, h.x0, h.pages⟩

theorem regIdx_lt (r : UInt32) : (regIdx r).toNat < 32 := by
  unfold regIdx; rw [UInt32.toNat_and]
  exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)

theorem regIdx_abs (r : UInt32) : (regIdx r).toBitVec.setWidth 5 = r.toBitVec.setWidth 5 := by
  apply BitVec.eq_of_toNat_eq
  simp only [regIdx, BitVec.toNat_setWidth, UInt32.toNat_toBitVec, UInt32.toNat_and]
  rw [show (31 : UInt32).toNat = 2 ^ 5 - 1 from rfl, Nat.and_two_pow_sub_one_eq_mod, Nat.mod_mod]

/-- The state `cview` reads memory from: `m` with the pages of `s`. -/
theorem inv_pages (m : M) (s : CS) (h : COk m s) : Inv { m with pages := s.pages } :=
  ⟨h.1.xsize, h.1.x0, h.2.2.2, h.1.hb⟩

theorem ram_parts (k : K) (a : UInt32) (n : Nat) (mask : UInt32) (hmask : mask = UInt32.ofNat (n - 1))
    (hn : n = 1 ∨ n = 2 ∨ n = 4) (hr : ramOK k a mask = true) :
    a.toNat % n = 0 ∧ 0x80000000 ≤ a.toNat ∧ hOK k a = true ∧ a.toNat + n ≤ 2 ^ 32 := by
  obtain ⟨h1, h2, h3⟩ := ramOK_parts k a mask hr
  have hlt := a.toNat_lt
  have hal : a.toNat % n = 0 := by
    rcases hn with rfl | rfl | rfl
    · exact Nat.mod_one _
    · subst hmask; exact and_mask_mod a 1 (by decide) h1
    · subst hmask; exact and_mask_mod a 2 (by decide) h1
  refine ⟨hal, h2, h3, ?_⟩
  rcases hn with rfl | rfl | rfl <;> omega

/-- A load `fastIface` makes is a plain RAM read of the pages' bytes. -/
theorem mem_read_cview (m : M) (s : CS) (h : COk m s) (a : UInt32) (n : Nat) (mask : UInt32)
    (hmask : mask = UInt32.ofNat (n - 1)) (hn : n = 1 ∨ n = 2 ∨ n = 4) (hr : ramOK m.k a mask = true) :
    mem_read (cview m s) .Read (a.toBitVec.setWidth 34) n = .Ok (readBytes (viewMem s.pages) n a.toNat) := by
  obtain ⟨_, hge, hok, hend⟩ := ram_parts m.k a n mask hmask hn hr
  have hn4 : n ≤ 4 := by rcases hn with rfl | rfl | rfl <;> omega
  exact mem_read_ram { m with pages := s.pages } (inv_pages m s h) a a n (Nat.le_refl _) (by omega) hge hend
    hok .Read

/-- A store `fastIface` makes is a plain RAM write. -/
theorem mem_write_cview (m : M) (s : CS) (h : COk m s) (a : UInt32) (n : Nat) (mask : UInt32)
    (hmask : mask = UInt32.ofNat (n - 1)) (hn : n = 1 ∨ n = 2 ∨ n = 4) (hr : ramOK m.k a mask = true)
    (d : BitVec (8 * n)) :
    mem_write_value (cview m s) (a.toBitVec.setWidth 34) n d =
      (.Ok true, { cview m s with mem := writeBytes (viewMem s.pages) a.toNat n d }) := by
  obtain ⟨_, hge, hok, hend⟩ := ram_parts m.k a n mask hmask hn hr
  have hn4 : n ≤ 4 := by rcases hn with rfl | rfl | rfl <;> omega
  rw [mem_write_ram { m with pages := s.pages } (inv_pages m s h) a n hn4 hge hend hok d (cview m s) rfl rfl]
  simp only [write_ram, zext34_toNat]
  rfl

theorem rdMemF_none (k : K) (pages : Pages) (n : Nat) (a : UInt32) (h1 : n ≠ 1) (h2 : n ≠ 2) (h4 : n ≠ 4) :
    rdMemF k pages n a = none := by
  unfold rdMemF; split <;> simp_all

theorem wrMemF_none (k : K) (pages : Pages) (n : Nat) (a : UInt32) (v : Word (8 * n)) (h1 : n ≠ 1) (h2 : n ≠ 2)
    (h4 : n ≠ 4) : wrMemF k pages n a v = none := by
  unfold wrMemF; split <;> simp_all

/-- A store `fastIface` makes, on the view: the bytes written, nothing else changed. -/
theorem wr_step (m : M) (s : CS) (h : COk m s) (a : UInt32) (n : Nat) (mask : UInt32)
    (hmask : mask = UInt32.ofNat (n - 1)) (hn : n = 1 ∨ n = 2 ∨ n = 4) (hr : ramOK m.k a mask = true)
    (d : BitVec (8 * n)) (pages' : Pages) (hmem : viewMem pages' = writeBytes (viewMem s.pages) a.toNat n d) :
    (match mem_write_value (cview m s) (a.toBitVec.setWidth 34) n d with
      | (.Ok _, m') => ((none : Option ExceptionType), m')
      | (.Err e, m') => (some e, m')) = (none, cview m { s with pages := pages' }) := by
  rw [mem_write_cview m s h a n mask hmask hn hr d]
  show (none, _) = (none, afterExec (view m).1 s.npc s.regs pages')
  unfold afterExec cview
  rw [hmem]
  rfl

theorem viewMem_wr8' (pages : Pages) (hp : PagesOK pages) (a v : UInt32) :
    viewMem (wr8 pages a v.toUInt8) = writeBytes (viewMem pages) a.toNat 1 (v.toBitVec.setWidth (8 * 1)) := by
  rw [viewMem_wr8 _ hp, writeBytes_one]
  congr 1
  apply BitVec.eq_of_toNat_eq
  simp [BitVec.toNat_setWidth, UInt32.toBitVec_toUInt8]

theorem viewMem_wr16' (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 2 = 0) (v : UInt32) :
    viewMem (wr16 pages a v) = writeBytes (viewMem pages) a.toNat 2 (v.toBitVec.setWidth (8 * 2)) :=
  viewMem_wr16 _ hp _ ha _

theorem viewMem_wr32' (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 4 = 0) (v : UInt32) :
    viewMem (wr32 pages a v) = writeBytes (viewMem pages) a.toNat 4 (v.toBitVec.setWidth (8 * 4)) := by
  rw [viewMem_wr32 _ hp _ ha]
  show writeBytes (viewMem pages) a.toNat 4 v.toBitVec = writeBytes (viewMem pages) a.toNat 4 (v.toBitVec.setWidth 32)
  rw [BitVec.setWidth_eq]

/-- **The interface lemmas of `fastIface`**: each operation is `archIface`'s on the view. -/
theorem fastIface_sound : fastIface.Sound archIface cview COk where
  pc := fun {m s} _ => by
    show m.pc.toBitVec.setWidth 32 = m.pc.toBitVec
    exact BitVec.setWidth_eq _
  npc := fun {m s} _ => by
    show s.npc.toBitVec.setWidth 32 = s.npc.toBitVec
    exact BitVec.setWidth_eq _
  setPc := fun {m s} (v : UInt32) h => by
    refine ⟨h, ?_⟩
    show afterExec (view m).1 v s.regs s.pages =
      set_next_pc (afterExec (view m).1 s.npc s.regs s.pages) ((v : UInt32).toBitVec.setWidth 32)
    rw [BitVec.setWidth_eq]; rfl
  rdReg := fun {m s} (r : UInt32) h => by
    show (rget s.regs (regIdx r)).toBitVec.setWidth 32 = rX_bits (cview m s) ((r : UInt32).toBitVec.setWidth 5)
    rw [BitVec.setWidth_eq, ← regIdx_abs, rX_bits_view _ s.regs h.2.1 h.2.2.1 rfl _ (regIdx_lt r)]
  wrReg := fun {m s} (r v : UInt32) h => by
    -- the new state's registers are `rset s.regs (regIdx r) v` (`CS.regs` with the write pending)
    refine ⟨⟨h.1, rset_size _ h.2.1 _ _ (regIdx_lt r), rset_zero _ h.2.1 h.2.2.1 _ _ (regIdx_lt r), h.2.2.2⟩, ?_⟩
    show afterExec (view m).1 s.npc (rset s.regs (regIdx r) v) s.pages =
      wX_bits (cview m s) ((r : UInt32).toBitVec.setWidth 5) ((v : UInt32).toBitVec.setWidth 32)
    rw [BitVec.setWidth_eq, ← regIdx_abs, wX_bits_view _ s.regs h.2.1 rfl _ (regIdx_lt r)]
    rfl
  rdMem := fun {m s} n (a : UInt32) v h hv => by
    change rdMemF m.k s.pages n a = some v at hv
    show (match mem_read (cview m s) .Read (((a : UInt32).toBitVec.setWidth 32).setWidth 34) n with
      | .Ok v => Except.ok v
      | .Err e => Except.error e) = Except.ok (Word.abs v)
    rw [BitVec.setWidth_eq]
    by_cases h1 : n = 1
    · subst h1
      change (if ramOK m.k a 0 then some ((rd8 s.pages a).toUInt32 : UInt32) else none) = some v at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        rw [mem_read_cview m s h a 1 0 rfl (.inl rfl) hr, readBytes_one, ← rd8_view _ h.2.2.2]
        show _ = Except.ok (((rd8 s.pages a).toUInt32).toBitVec.setWidth 8)
        rw [UInt8.toBitVec_toUInt32, BitVec.setWidth_setWidth_of_le _ (by decide), BitVec.setWidth_eq]
      · simp at hv
    by_cases h2 : n = 2
    · subst h2
      change (if ramOK m.k a 1 then some ((rd16 s.pages a).toUInt32 : UInt32) else none) = some v at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, -, -⟩ := ram_parts m.k a 2 1 rfl (.inr (.inl rfl)) hr
        rw [mem_read_cview m s h a 2 1 rfl (.inr (.inl rfl)) hr, readBytes_two, ← rd16_view _ h.2.2.2 a hal]
        show _ = Except.ok (((rd16 s.pages a).toUInt32).toBitVec.setWidth 16)
        rw [UInt16.toBitVec_toUInt32, BitVec.setWidth_setWidth_of_le _ (by decide), BitVec.setWidth_eq]
      · simp at hv
    by_cases h4 : n = 4
    · subst h4
      change (if ramOK m.k a 3 then some (rd32 s.pages a : UInt32) else none) = some v at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, -, -⟩ := ram_parts m.k a 4 3 rfl (.inr (.inr rfl)) hr
        rw [mem_read_cview m s h a 4 3 rfl (.inr (.inr rfl)) hr, readBytes_four, ← rd32_view _ h.2.2.2 a hal]
        show _ = Except.ok ((rd32 s.pages a).toBitVec.setWidth 32)
        rw [BitVec.setWidth_eq]
      · simp at hv
    · rw [rdMemF_none _ _ _ _ h1 h2 h4] at hv; simp at hv
  wrMem := fun {m s} n (a : UInt32) v s' h hv => by
    change (wrMemF m.k s.pages n a v).map (fun p => { s with pages := p }) = some s' at hv
    show _ ∧ (match mem_write_value (cview m s) (((a : UInt32).toBitVec.setWidth 32).setWidth 34) n (Word.abs v) with
      | (.Ok _, m') => (none, m')
      | (.Err e, m') => (some e, m')) = (none, cview m s')
    rw [BitVec.setWidth_eq]
    by_cases h1 : n = 1
    · subst h1
      change (if ramOK m.k a 0 then some (wr8 s.pages a (v : UInt32).toUInt8) else none).map
        (fun p => { s with pages := p }) = some s' at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        exact ⟨⟨h.1, h.2.1, h.2.2.1, pagesOK_wr8 _ h.2.2.2 _ _⟩,
          wr_step m s h a 1 0 rfl (.inl rfl) hr _ _ (viewMem_wr8' _ h.2.2.2 a v)⟩
      · simp at hv
    by_cases h2 : n = 2
    · subst h2
      change (if ramOK m.k a 1 then some (wr16 s.pages a (v : UInt32)) else none).map
        (fun p => { s with pages := p }) = some s' at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, -, -⟩ := ram_parts m.k a 2 1 rfl (.inr (.inl rfl)) hr
        exact ⟨⟨h.1, h.2.1, h.2.2.1, pagesOK_wr16 _ h.2.2.2 _ hal _⟩,
          wr_step m s h a 2 1 rfl (.inr (.inl rfl)) hr _ _ (viewMem_wr16' _ h.2.2.2 a hal v)⟩
      · simp at hv
    by_cases h4 : n = 4
    · subst h4
      change (if ramOK m.k a 3 then some (wr32 s.pages a (v : UInt32)) else none).map
        (fun p => { s with pages := p }) = some s' at hv
      split at hv
      · rename_i hr
        obtain rfl := Option.some.inj hv
        obtain ⟨hal, -, -, -⟩ := ram_parts m.k a 4 3 rfl (.inr (.inr rfl)) hr
        exact ⟨⟨h.1, h.2.1, h.2.2.1, pagesOK_wr32 _ h.2.2.2 _ hal _⟩,
          wr_step m s h a 4 3 rfl (.inr (.inr rfl)) hr _ _ (viewMem_wr32' _ h.2.2.2 a hal v)⟩
      · simp at hv
    · rw [wrMemF_none _ _ _ _ _ h1 h2 h4] at hv; simp at hv
  rdCsr := fun {m s} n f _ hf => by
    change (if n = 0x301#12 then some (fun (m : M) (_ : CS) => (m.k.misa : UInt32)) else none) = some f at hf
    split at hf
    · rename_i hn; subst hn
      obtain rfl := Option.some.inj hf
      show m.k.misa.toBitVec.setWidth 32 = read_CSR (cview m s) 0x301#12
      rw [BitVec.setWidth_eq]; rfl
    · simp at hf

/-- **The compiler's theorem for RISC-V on `Fast_Engine`'s state.** When the code of a term `t` with the fields
`env` (keeping their forms `fm`) returns an outcome `o` and a state `s'` from the start of an
instruction at `m`, the term run on the fields' values (`env.absF fm`) on `Arch_Model`'s machine `preExec m`
(the machine `Arch_Model`'s step runs `execute` on) gives `o` and `Arch_Model`'s machine
`afterExec (view m).1 s'.npc s'.regs s'.pages` (the registers with the pending write); and `s'` keeps
its registers and pages in shape. -/
theorem compileRun_arch (m : M) (h : Inv m) {fm : List FForm} {Γ : List Ty} (t : Stmt isemSig ExceptionType Γ)
    (env : REnv Γ) (hfm : env.Holds fm) {o : Outcome ExceptionType 32} {s' : CS}
    (hc : compileRun fastIface fm t env m (start m) = some (o, s')) :
    COk m s' ∧ archRun t (env.absF fm) (preExec m) = (toResult o, afterExec (view m).1 s'.npc s'.regs s'.pages) := by
  obtain ⟨hok, hrun⟩ := compileRun_sound fastIface_sound t env m (start m) (cok_start m h) hfm hc
  refine ⟨hok, ?_⟩
  unfold archRun
  rw [← cview_start m, hrun]
  rfl

end LIFTRVSail.Generated_Engine
