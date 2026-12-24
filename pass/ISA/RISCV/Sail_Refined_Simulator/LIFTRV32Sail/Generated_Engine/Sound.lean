/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `generated`: its step is `RV32_Arch_Model`'s driver step on the view (milestone G3)

`genStepF_spec`: one step of `generated` (`Generated_Engine/Step.lean`) satisfies M2.3's `RSpec` from every state with
`Fast_Engine`'s invariant: its next state keeps the invariant and is `RV32_Arch_Model.driverStep` on the view, or `RV32_Arch_Model`
stops and the state is unchanged. One lemma does every arm (`genK_spec`, from `genFin_spec`):
- the fetched word decodes to the instruction `i` (`RV32_Arch_Model.ext_decode`; the decoder's facts are M2.3's,
  `decode_spec`), and `semOf i` is the kind's term with the decoder's fields (`rfl`);
- the generated function is the compiler's code of the term in continuation style (`gen_NAME.eq`, from
  the specializer), which is the direct code with the arm's continuations (`compileRunK_eq`);
- when it retires: the compiler's theorem on `Fast_Engine`'s state (`compileRun_arch`) and `semOf.sound`
  (`execute_eq_isem`) give `execute (preExec m) i = (.Retire_Success, afterExec …)`, which is what M2.3's
  `fast_retire` takes; otherwise the slow path's lemma (`slowF_spec`).
No instruction is proved by hand: the instruction semantics come from the compiler's theorem. The
per-kind work is the decoder's facts and the fields' values (`immI_f` …), as in M2.3's `FastPath.lean`.
Then `genStep_view`, `genLoop_eq` (the loop on fields is `runByStep` on `genStep`) and
`genLoopStats_loop` (the counting loop runs as the loop). Kernel-only; gated in `LIFTRV32Sail/Audit.lean`.
-/
import LIFTRV32Sail.Generated_Engine.Step
import LIFTRV32Sail.Generated_Engine.IfaceSound
import LIFTRV32Sail.Fast_Arch_Proof.ArchFast

namespace LIFTRV32Sail.Generated_Engine

open LIFT LIFT.ISem LIFTRV LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof LIFTRV32Sail.ISem LIFTRV32Sail.RV32_Arch_Model

/-! ## The fields: the low bits of the decoder's words -/

theorem sext_field {n : Nat} (x : BitVec n) (hn : n ≤ 32) (u : UInt32) (hu : u.toBitVec = x.signExtend 32) :
    u.toBitVec.setWidth n = x := by
  rw [hu]; apply BitVec.eq_of_getLsbD_eq; intro i hi
  rw [BitVec.getLsbD_setWidth, BitVec.getLsbD_signExtend]
  simp [hi, show i < 32 by omega]

theorem immI_f (w : UInt32) : (immI w).toBitVec.setWidth 12 = w.toBitVec.extractLsb 31 20 :=
  sext_field _ (by decide) _ (immI_eq w)

theorem immS_f (w : UInt32) :
    (immS w).toBitVec.setWidth 12 = (w.toBitVec.extractLsb 31 25 ++ w.toBitVec.extractLsb 11 7 : BitVec 12) :=
  sext_field _ (by decide) _ (immS_eq w)

theorem immB_f (w : UInt32) : (immB w).toBitVec.setWidth 13 =
    (w.toBitVec.extractLsb 31 31 ++ w.toBitVec.extractLsb 7 7 ++ w.toBitVec.extractLsb 30 25 ++
      w.toBitVec.extractLsb 11 8 ++ 0#1 : BitVec 13) :=
  sext_field _ (by decide) _ (immB_eq w)

theorem immJ_f (w : UInt32) : (immJ w).toBitVec.setWidth 21 =
    (w.toBitVec.extractLsb 31 31 ++ w.toBitVec.extractLsb 19 12 ++ w.toBitVec.extractLsb 20 20 ++
      w.toBitVec.extractLsb 30 25 ++ w.toBitVec.extractLsb 24 21 ++ 0#1 : BitVec 21) :=
  sext_field _ (by decide) _ (immJ_eq w)

/-- A field of the word as a shift: its low bits. -/
theorem shr_f (w : UInt32) (s n : Nat) (hs : s < 32) (_hn : s + n ≤ 32) :
    (w >>> UInt32.ofNat s).toBitVec.setWidth n = (w.toBitVec >>> s).setWidth n := by
  rw [u32_shr, UInt32.toNat_ofNat', Nat.mod_eq_of_lt (by omega : s < 2 ^ 32), Nat.mod_eq_of_lt hs]

theorem shr_extract (w : UInt32) (s n : Nat) (_hn : s + n ≤ 32) (h0 : 0 < n) :
    (w.toBitVec >>> s).setWidth n = (w.toBitVec.extractLsb (s + n - 1) s).cast (by omega) := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp [BitVec.getLsbD_ushiftRight, hi]

theorem f20_6 (w : UInt32) : (w >>> 20).toBitVec.setWidth 6 = w.toBitVec.extractLsb 25 20 := by
  rw [show (20 : UInt32) = UInt32.ofNat 20 from rfl, shr_f w 20 6 (by decide) (by decide),
    shr_extract w 20 6 (by decide) (by decide)]; rfl

theorem f12_20 (w : UInt32) : (w >>> 12).toBitVec.setWidth 20 = w.toBitVec.extractLsb 31 12 := by
  rw [show (12 : UInt32) = UInt32.ofNat 12 from rfl, shr_f w 12 20 (by decide) (by decide),
    shr_extract w 12 20 (by decide) (by decide)]; rfl

theorem f24_4 (w : UInt32) : (w >>> 24).toBitVec.setWidth 4 = w.toBitVec.extractLsb 27 24 := by
  rw [show (24 : UInt32) = UInt32.ofNat 24 from rfl, shr_f w 24 4 (by decide) (by decide),
    shr_extract w 24 4 (by decide) (by decide)]; rfl

theorem f20_4 (w : UInt32) : (w >>> 20).toBitVec.setWidth 4 = w.toBitVec.extractLsb 23 20 := by
  rw [show (20 : UInt32) = UInt32.ofNat 20 from rfl, shr_f w 20 4 (by decide) (by decide),
    shr_extract w 20 4 (by decide) (by decide)]; rfl

/-! ## The decoder's immediates in their forms (`rvForm`) -/

/-- The decoder's immediates are sign-extended (the form `sext`). -/
theorem immI_s (w : UInt32) : FForm.Holds .sext (t := .bv 12) (immI w) := by
  show (immI w).toBitVec = ((immI w).toBitVec.setWidth 12).signExtend 32
  rw [immI_f]; exact immI_eq w

theorem immS_s (w : UInt32) : FForm.Holds .sext (t := .bv 12) (immS w) := by
  show (immS w).toBitVec = ((immS w).toBitVec.setWidth 12).signExtend 32
  rw [immS_f]; exact immS_eq w

theorem immB_s (w : UInt32) : FForm.Holds .sext (t := .bv 13) (immB w) := by
  show (immB w).toBitVec = ((immB w).toBitVec.setWidth 13).signExtend 32
  rw [immB_f]; exact immB_eq w

theorem immJ_s (w : UInt32) : FForm.Holds .sext (t := .bv 21) (immJ w) := by
  show (immJ w).toBitVec = ((immJ w).toBitVec.setWidth 21).signExtend 32
  rw [immJ_f]; exact immJ_eq w

/-- The decoder's upper immediate `w &&& 0xFFFFF000` has its low 12 bits zero (the form `shl 12`). -/
theorem immU_z (w : UInt32) : FForm.Holds (.shl 12) (t := .bv 20) (w &&& 0xFFFFF000) := by
  show (w &&& 0xFFFFF000) &&& UInt32.ofNat (2 ^ 12 - 1) = 0
  apply UInt32.toBitVec_inj.mp
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  have e : (0xFFFFF000 : UInt32).toBitVec = 0xFFFFF000#32 := rfl
  have e2 : (UInt32.ofNat (2 ^ 12 - 1)).toBitVec = 0xFFF#32 := rfl
  have hc : ∀ i < 32, (0xFFFFF000#32 &&& 0xFFF#32 : BitVec 32).getLsbD i = false := by decide
  rw [UInt32.toBitVec_and, UInt32.toBitVec_and, e, e2, BitVec.and_assoc, BitVec.getLsbD_and, hc i hi]
  simp

theorem shr12_and (w : UInt32) : (w &&& 0xFFFFF000) >>> UInt32.ofNat 12 = w >>> 12 := by
  apply UInt32.toBitVec_inj.mp
  have e12 : (UInt32.ofNat 12).toNat % 32 = 12 := rfl
  have f12 : (12 : UInt32).toNat % 32 = 12 := rfl
  rw [u32_shr, u32_shr, e12, f12, UInt32.toBitVec_and]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  have e : (0xFFFFF000 : UInt32).toBitVec = 0xFFFFF000#32 := rfl
  have hc : ∀ i < 32, (0xFFFFF000#32 : BitVec 32).getLsbD i = decide (12 ≤ i) := by decide
  rw [e, BitVec.getLsbD_ushiftRight, BitVec.getLsbD_ushiftRight, BitVec.getLsbD_and]
  by_cases h : 12 + i < 32
  · rw [hc _ h]; simp
  · simp [BitVec.getLsbD_of_ge w.toBitVec (12 + i) (by omega)]

/-- The field of the upper immediate in its form: bits 31..12 of the word. -/
theorem immU_f (w : UInt32) :
    Rep.abs ((FForm.shl 12).val (t := .bv 20) (w &&& 0xFFFFF000)) = w.toBitVec.extractLsb 31 12 := by
  show ((w &&& 0xFFFFF000) >>> UInt32.ofNat 12).toBitVec.setWidth 20 = w.toBitVec.extractLsb 31 12
  rw [shr12_and]; exact f12_20 w

/-! ## One arm -/

/-- **Every arm of `generated`'s step**: the fetched word decodes to `i`, `semOf i` is the term `t` with the
fields' values through their forms (`env.absF fm`, the words keeping the forms' promises), and the arm
runs the code of `t` (`r`) from `start m`. -/
theorem genFin_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (hlow : rd32 m.pages m.pc &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = i)
    {Γ : List Ty} (t : Stmt isemSig ExceptionType Γ) (env : REnv Γ) (fm : List FForm) (hfm : env.Holds fm)
    (hsem : semOf i = some ⟨Γ, t, env.absF fm⟩)
    (r : Option (Outcome ExceptionType 32 × CS)) (hr : r = compileRun fastIface fm t env m (start m)) :
    RSpec m (genFin r m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  subst hr
  unfold genFin
  split
  next s' heq =>
    obtain ⟨hok, hrun⟩ := compileRun_arch m h t env hfm heq
    apply fast_retire m h hirq hpc hlow i hdec s'.npc s'.regs s'.pages hok.2.1 hok.2.2
    rw [execute_eq_isem hsem]; exact hrun
  next => exact slowF_spec m h

/-- The continuations `generated`'s arms pass at `m` (`genStepF`'s `retK done doneR slow` and `slow`). -/
abbrev armK (m : M) : Outcome ExceptionType 32 → CS → R :=
  retK (fun npc x pages => fin npc x pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k)
    (fun npc x pages rd v => fin npc (rset x rd v) pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k)
    (fun _ => slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k)

/-- The slow path from `m`, as the arms' second continuation. -/
abbrev armKf (m : M) : Unit → R :=
  fun _ => slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k

/-- **Every arm of `generated`'s step, in continuation style**: the arm runs the code of `t` from `start m`
with the continuations `armK m` and `armKf m`; by `compileRunK_eq` it is `genFin` of the direct code
(on `retire`, whether a write is pending or not: `doneR`'s write is `CS.regs`'s). -/
theorem genK_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (hlow : rd32 m.pages m.pc &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = i)
    {Γ : List Ty} (t : Stmt isemSig ExceptionType Γ) (env : REnv Γ) (fm : List FForm) (hfm : env.Holds fm)
    (hsem : semOf i = some ⟨Γ, t, env.absF fm⟩)
    (y : R) (hy : y = compileRunK fastIface R fm t env m (start m) (armK m) (armKf m)) : RSpec m y := by
  subst hy
  rw [compileRunK_eq]
  have e := genFin_spec m h hirq hpc hlow i hdec t env fm hfm hsem _ rfl
  revert e
  rcases compileRun fastIface fm t env m (start m) with _ | ⟨o, ⟨npc, x, pages, w, rd, v⟩⟩
  · exact id
  · cases o
    · cases w <;> exact id
    all_goals exact id

/-- A step of an arm that stops is the slow path's stop: the state is unchanged. -/
theorem armK_stop {fm : List FForm} {Γ : List Ty} {t : Stmt isemSig ExceptionType Γ} {env : REnv Γ} {c : M} {s : CS}
    {pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64} {mip : UInt32}
    {minc cnt : Bool} {k : K} {pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k'}
    (h : compileRunK fastIface R fm t env c s
      (retK (fun npc x pages => fin npc x pages minstret mcycle mtime mip cnt k)
        (fun npc x pages rd v => fin npc (rset x rd v) pages minstret mcycle mtime mip cnt k)
        (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k))
      (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k) =
        .stop pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    (⟨pc', x', pages', minstret', mcycle', mtime', mip', minc', cnt', k'⟩ : M) =
      ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ := by
  rw [compileRunK_eq] at h
  split at h
  · rename_i o s' _
    cases o
    · rcases s' with ⟨_, _, _, _ | _, _, _⟩ <;> exact absurd h fin_ne_stop
    all_goals exact slowF_stop h
  · exact slowF_stop h

/-! ## The arms by format: the decoder's fields as the term's -/

/-- An arm with three fields: their values `e0 e1 e2` are the instruction's fields. -/
theorem arm3 (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (hlow : rd32 m.pages m.pc &&& 3 = 3) (i : Instr) (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = i)
    {t0 t1 t2 : Ty} (t : Stmt isemSig ExceptionType [t0, t1, t2]) (f0 : Rep t0) (f1 : Rep t1) (f2 : Rep t2)
    (p0 p1 p2 : FForm) (e0 : t0.denote) (e1 : t1.denote) (e2 : t2.denote) (h0 : Rep.abs (p0.val f0) = e0)
    (h1 : Rep.abs (p1.val f1) = e1) (h2 : Rep.abs (p2.val f2) = e2)
    (hsem : semOf i = some ⟨_, t, .cons e0 (.cons e1 (.cons e2 .nil))⟩)
    (hfm : REnv.Holds [p0, p1, p2] (.cons f0 (.cons f1 (.cons f2 .nil))))
    (y : R) (hy : y = compileRunK fastIface R [p0, p1, p2] t (.cons f0 (.cons f1 (.cons f2 .nil))) m (start m)
      (armK m) (armKf m)) :
    RSpec m y := by
  refine genK_spec m h hirq hpc hlow i hdec t _ [p0, p1, p2] hfm ?_ y hy
  show semOf i = some ⟨_, t, .cons (Rep.abs (p0.val f0)) (.cons (Rep.abs (p1.val f1)) (.cons (Rep.abs (p2.val f2)) .nil))⟩
  rw [h0, h1, h2]; exact hsem

/-- An arm with two fields. -/
theorem arm2 (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (hlow : rd32 m.pages m.pc &&& 3 = 3) (i : Instr) (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = i)
    {t0 t1 : Ty} (t : Stmt isemSig ExceptionType [t0, t1]) (f0 : Rep t0) (f1 : Rep t1) (p0 p1 : FForm)
    (e0 : t0.denote) (e1 : t1.denote) (h0 : Rep.abs (p0.val f0) = e0) (h1 : Rep.abs (p1.val f1) = e1)
    (hsem : semOf i = some ⟨_, t, .cons e0 (.cons e1 .nil)⟩) (hfm : REnv.Holds [p0, p1] (.cons f0 (.cons f1 .nil)))
    (y : R) (hy : y = compileRunK fastIface R [p0, p1] t (.cons f0 (.cons f1 .nil)) m (start m) (armK m) (armKf m)) :
    RSpec m y := by
  refine genK_spec m h hirq hpc hlow i hdec t _ [p0, p1] hfm ?_ y hy
  show semOf i = some ⟨_, t, .cons (Rep.abs (p0.val f0)) (.cons (Rep.abs (p1.val f1)) .nil)⟩
  rw [h0, h1]; exact hsem

section Arms

variable (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
include h hirq hpc

set_option quotPrecheck false

local notation "W" => rd32 m.pages m.pc
local notation "RS1" => (rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5
local notation "RS2" => (rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5
local notation "RD" => (rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5
local notation "IMMI" => (rd32 m.pages m.pc).toBitVec.extractLsb 31 20
local notation "GK" y => RSpec m y

theorem itype_gen (op : iop) (hop : opOf W = 0x13) (hdec : ext_decode (view m).1 (W).toBitVec = .ITYPE IMMI RS1 RD op)
    (t : Stmt isemSig ExceptionType [.bv 12, .bv 5, .bv 5])
    (hsem : semOf (.ITYPE IMMI RS1 RD op) = some ⟨_, t, .cons IMMI (.cons RS1 (.cons RD .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.sext, .low, .low] t (.cons (immI W) (.cons (rs1Of W) (.cons (rdOf W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .sext .low .low _ _ _ (immI_f W) rfl rfl hsem
    ⟨immI_s W, trivial, trivial, trivial⟩ y hy

theorem load_gen (u : Bool) (width : Nat) (hop : opOf W = 0x03)
    (hdec : ext_decode (view m).1 (W).toBitVec = .LOAD IMMI RS1 RD u width)
    (t : Stmt isemSig ExceptionType [.bv 12, .bv 5, .bv 5])
    (hsem : semOf (.LOAD IMMI RS1 RD u width) = some ⟨_, t, .cons IMMI (.cons RS1 (.cons RD .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.sext, .low, .low] t (.cons (immI W) (.cons (rs1Of W) (.cons (rdOf W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .sext .low .low _ _ _ (immI_f W) rfl rfl hsem
    ⟨immI_s W, trivial, trivial, trivial⟩ y hy

theorem jalr_gen (hop : opOf W = 0x67) (hdec : ext_decode (view m).1 (W).toBitVec = .JALR IMMI RS1 RD)
    (t : Stmt isemSig ExceptionType [.bv 12, .bv 5, .bv 5])
    (hsem : semOf (.JALR IMMI RS1 RD) = some ⟨_, t, .cons IMMI (.cons RS1 (.cons RD .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.sext, .low, .low] t (.cons (immI W) (.cons (rs1Of W) (.cons (rdOf W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .sext .low .low _ _ _ (immI_f W) rfl rfl hsem
    ⟨immI_s W, trivial, trivial, trivial⟩ y hy

/-- The fields `(rs2, rs1, rd)`: the register operations and M. -/
theorem rtype_gen (op : rop) (hop : opOf W = 0x33) (hdec : ext_decode (view m).1 (W).toBitVec = .RTYPE RS2 RS1 RD op)
    (t : Stmt isemSig ExceptionType [.bv 5, .bv 5, .bv 5])
    (hsem : semOf (.RTYPE RS2 RS1 RD op) = some ⟨_, t, .cons RS2 (.cons RS1 (.cons RD .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.low, .low, .low] t (.cons (rs2Of W) (.cons (rs1Of W) (.cons (rdOf W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .low .low .low _ _ _ rfl rfl rfl hsem
    ⟨trivial, trivial, trivial, trivial⟩ y hy

theorem mul_gen (op : mul_op) (hop : opOf W = 0x33) (hdec : ext_decode (view m).1 (W).toBitVec = .MUL RS2 RS1 RD op)
    (t : Stmt isemSig ExceptionType [.bv 5, .bv 5, .bv 5])
    (hsem : semOf (.MUL RS2 RS1 RD op) = some ⟨_, t, .cons RS2 (.cons RS1 (.cons RD .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.low, .low, .low] t (.cons (rs2Of W) (.cons (rs1Of W) (.cons (rdOf W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .low .low .low _ _ _ rfl rfl rfl hsem
    ⟨trivial, trivial, trivial, trivial⟩ y hy

theorem div_gen (u : Bool) (hop : opOf W = 0x33) (hdec : ext_decode (view m).1 (W).toBitVec = .DIV RS2 RS1 RD u)
    (t : Stmt isemSig ExceptionType [.bv 5, .bv 5, .bv 5])
    (hsem : semOf (.DIV RS2 RS1 RD u) = some ⟨_, t, .cons RS2 (.cons RS1 (.cons RD .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.low, .low, .low] t (.cons (rs2Of W) (.cons (rs1Of W) (.cons (rdOf W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .low .low .low _ _ _ rfl rfl rfl hsem
    ⟨trivial, trivial, trivial, trivial⟩ y hy

theorem rem_gen (u : Bool) (hop : opOf W = 0x33) (hdec : ext_decode (view m).1 (W).toBitVec = .REM RS2 RS1 RD u)
    (t : Stmt isemSig ExceptionType [.bv 5, .bv 5, .bv 5])
    (hsem : semOf (.REM RS2 RS1 RD u) = some ⟨_, t, .cons RS2 (.cons RS1 (.cons RD .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.low, .low, .low] t (.cons (rs2Of W) (.cons (rs1Of W) (.cons (rdOf W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .low .low .low _ _ _ rfl rfl rfl hsem
    ⟨trivial, trivial, trivial, trivial⟩ y hy

theorem shift_gen (op : sop) (hop : opOf W = 0x13)
    (hdec : ext_decode (view m).1 (W).toBitVec = .SHIFTIOP ((W).toBitVec.extractLsb 25 20) RS1 RD op)
    (t : Stmt isemSig ExceptionType [.bv 6, .bv 5, .bv 5])
    (hsem : semOf (.SHIFTIOP ((W).toBitVec.extractLsb 25 20) RS1 RD op) =
      some ⟨_, t, .cons ((W).toBitVec.extractLsb 25 20) (.cons RS1 (.cons RD .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.low, .low, .low] t (.cons (W >>> 20) (.cons (rs1Of W) (.cons (rdOf W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .low .low .low _ _ _ (f20_6 W) rfl rfl hsem
    ⟨trivial, trivial, trivial, trivial⟩ y hy

theorem utype_gen (op : uop) (c : UInt32) (hop : opOf W = c) (hc : c &&& 3 = 3)
    (hdec : ext_decode (view m).1 (W).toBitVec = .UTYPE ((W).toBitVec.extractLsb 31 12) RD op)
    (t : Stmt isemSig ExceptionType [.bv 20, .bv 5])
    (hsem : semOf (.UTYPE ((W).toBitVec.extractLsb 31 12) RD op) = some ⟨_, t, .cons ((W).toBitVec.extractLsb 31 12) (.cons RD .nil)⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.shl 12, .low] t (.cons (W &&& 0xFFFFF000) (.cons (rdOf W) .nil)) m (start m)
      (armK m) (armKf m)) : GK y :=
  arm2 m h hirq hpc (low_of_op _ _ hop hc) _ hdec t _ _ (.shl 12) .low _ _ (immU_f W) rfl hsem
    ⟨immU_z W, trivial, trivial⟩ y hy

theorem branch_gen (op : bop) (hop : opOf W = 0x63)
    (hdec : ext_decode (view m).1 (W).toBitVec = .BTYPE ((W).toBitVec.extractLsb 31 31 ++ (W).toBitVec.extractLsb 7 7 ++
      (W).toBitVec.extractLsb 30 25 ++ (W).toBitVec.extractLsb 11 8 ++ 0#1) RS2 RS1 op)
    (t : Stmt isemSig ExceptionType [.bv 13, .bv 5, .bv 5])
    (hsem : semOf (.BTYPE ((W).toBitVec.extractLsb 31 31 ++ (W).toBitVec.extractLsb 7 7 ++ (W).toBitVec.extractLsb 30 25 ++
      (W).toBitVec.extractLsb 11 8 ++ 0#1) RS2 RS1 op) = some ⟨_, t, .cons ((W).toBitVec.extractLsb 31 31 ++
        (W).toBitVec.extractLsb 7 7 ++ (W).toBitVec.extractLsb 30 25 ++ (W).toBitVec.extractLsb 11 8 ++ 0#1) (.cons RS2 (.cons RS1 .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.sext, .low, .low] t (.cons (immB W) (.cons (rs2Of W) (.cons (rs1Of W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .sext .low .low _ _ _ (immB_f W) rfl rfl hsem
    ⟨immB_s W, trivial, trivial, trivial⟩ y hy

theorem store_gen (width : Nat) (hop : opOf W = 0x23)
    (hdec : ext_decode (view m).1 (W).toBitVec = .STORE ((W).toBitVec.extractLsb 31 25 ++ (W).toBitVec.extractLsb 11 7) RS2 RS1 width)
    (t : Stmt isemSig ExceptionType [.bv 12, .bv 5, .bv 5])
    (hsem : semOf (.STORE ((W).toBitVec.extractLsb 31 25 ++ (W).toBitVec.extractLsb 11 7) RS2 RS1 width) =
      some ⟨_, t, .cons ((W).toBitVec.extractLsb 31 25 ++ (W).toBitVec.extractLsb 11 7) (.cons RS2 (.cons RS1 .nil))⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.sext, .low, .low] t (.cons (immS W) (.cons (rs2Of W) (.cons (rs1Of W) .nil))) m (start m) (armK m) (armKf m)) : GK y :=
  arm3 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ _ .sext .low .low _ _ _ (immS_f W) rfl rfl hsem
    ⟨immS_s W, trivial, trivial, trivial⟩ y hy

theorem jal_gen (hop : opOf W = 0x6f)
    (hdec : ext_decode (view m).1 (W).toBitVec = .JAL ((W).toBitVec.extractLsb 31 31 ++ (W).toBitVec.extractLsb 19 12 ++
      (W).toBitVec.extractLsb 20 20 ++ (W).toBitVec.extractLsb 30 25 ++ (W).toBitVec.extractLsb 24 21 ++ 0#1) RD)
    (t : Stmt isemSig ExceptionType [.bv 21, .bv 5])
    (hsem : semOf (.JAL ((W).toBitVec.extractLsb 31 31 ++ (W).toBitVec.extractLsb 19 12 ++ (W).toBitVec.extractLsb 20 20 ++
      (W).toBitVec.extractLsb 30 25 ++ (W).toBitVec.extractLsb 24 21 ++ 0#1) RD) = some ⟨_, t, .cons
        ((W).toBitVec.extractLsb 31 31 ++ (W).toBitVec.extractLsb 19 12 ++ (W).toBitVec.extractLsb 20 20 ++
          (W).toBitVec.extractLsb 30 25 ++ (W).toBitVec.extractLsb 24 21 ++ 0#1) (.cons RD .nil)⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.sext, .low] t (.cons (immJ W) (.cons (rdOf W) .nil)) m (start m) (armK m) (armKf m)) : GK y :=
  arm2 m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec t _ _ .sext .low _ _ (immJ_f W) rfl hsem
    ⟨immJ_s W, trivial, trivial⟩ y hy

theorem fence_gen (hw : W &&& 0xF00FFFFF = 0x0000000F) (t : Stmt isemSig ExceptionType [.bv 4, .bv 4])
    (hsem : semOf (.FENCE ((W).toBitVec.extractLsb 27 24) ((W).toBitVec.extractLsb 23 20)) =
      some ⟨_, t, .cons ((W).toBitVec.extractLsb 27 24) (.cons ((W).toBitVec.extractLsb 23 20) .nil)⟩)
    (y : R)
    (hy : y = compileRunK fastIface R [.low, .low] t (.cons (W >>> 24) (.cons (W >>> 20) .nil)) m (start m) (armK m) (armKf m)) : GK y := by
  have hlow : W &&& 3 = 3 := by
    have e : (W &&& 0xF00FFFFF) &&& 3 = 0x0000000F &&& 3 := by rw [hw]
    refine Eq.trans ?_ e
    apply UInt32.toBitVec_inj.mp
    simp only [UInt32.toBitVec_and, BitVec.and_assoc]
    congr 1
  exact arm2 m h hirq hpc hlow _ (fence_dec _ _ hw) t _ _ .low .low _ _ (f24_4 W) (f20_4 W) hsem
    ⟨trivial, trivial, trivial⟩ y hy

end Arms

/-! ## The step -/

/-- **One step of `generated`, on the state's fields, is `RV32_Arch_Model`'s driver step on the view** (M2.3's `RSpec`). -/
theorem genStepF_spec (m : M) (h : Inv m) :
    RSpec m (genStepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  unfold genStepF
  split
  next hg =>
    simp only [Bool.and_eq_true] at hg
    obtain ⟨hirq, hpc⟩ := hg
    have hspec := decode_spec (rd32 m.pages m.pc) (m.k.misa &&& 0x1000 != 0) _ rfl
    dsimp only
    generalize fastDecode (rd32 m.pages m.pc) (m.k.misa &&& 0x1000 != 0) = d at hspec ⊢
    cases d with
    | slow => exact slowF_spec m h
    | lui rd imm =>
      obtain ⟨h1, rfl, rfl⟩ := hspec
      exact utype_gen m h hirq hpc .LUI _ h1 (by decide)
        (by rw [← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1]; rfl) sem_LUI rfl _ (gen_LUI.eq _ _ m (start m) _ _)
    | auipc rd imm =>
      obtain ⟨h1, rfl, rfl⟩ := hspec
      exact utype_gen m h hirq hpc .AUIPC _ h1 (by decide)
        (by rw [← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1]; rfl) sem_AUIPC rfl _ (gen_AUIPC.eq _ _ m (start m) _ _)
    | jal rd imm =>
      obtain ⟨h1, rfl, rfl⟩ := hspec
      exact jal_gen m h hirq hpc h1 (by rw [← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1]; rfl)
        sem_JAL rfl _ (gen_JAL.eq _ _ m (start m) _ _)
    | jalr rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact jalr_gen m h hirq hpc h1 (by rw [← rs1_eq, ← rd_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_JALR rfl _ (gen_JALR.eq _ _ _ m (start m) _ _)
    | beq a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact branch_gen m h hirq hpc .BEQ h1 (by rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_BEQ rfl _ (gen_BEQ.eq _ _ _ m (start m) _ _)
    | bne a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact branch_gen m h hirq hpc .BNE h1 (by rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_BNE rfl _ (gen_BNE.eq _ _ _ m (start m) _ _)
    | blt a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact branch_gen m h hirq hpc .BLT h1 (by rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_BLT rfl _ (gen_BLT.eq _ _ _ m (start m) _ _)
    | bge a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact branch_gen m h hirq hpc .BGE h1 (by rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_BGE rfl _ (gen_BGE.eq _ _ _ m (start m) _ _)
    | bltu a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact branch_gen m h hirq hpc .BLTU h1 (by rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_BLTU rfl _ (gen_BLTU.eq _ _ _ m (start m) _ _)
    | bgeu a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact branch_gen m h hirq hpc .BGEU h1 (by rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_BGEU rfl _ (gen_BGEU.eq _ _ _ m (start m) _ _)
    | lb rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact load_gen m h hirq hpc false 1 h1 (by dec_itype_tac h1 h2) sem_LB rfl _ (gen_LB.eq _ _ _ m (start m) _ _)
    | lh rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact load_gen m h hirq hpc false 2 h1 (by dec_itype_tac h1 h2) sem_LH rfl _ (gen_LH.eq _ _ _ m (start m) _ _)
    | lw rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact load_gen m h hirq hpc false 4 h1 (by dec_itype_tac h1 h2) sem_LW rfl _ (gen_LW.eq _ _ _ m (start m) _ _)
    | lbu rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact load_gen m h hirq hpc true 1 h1 (by dec_itype_tac h1 h2) sem_LBU rfl _ (gen_LBU.eq _ _ _ m (start m) _ _)
    | lhu rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact load_gen m h hirq hpc true 2 h1 (by dec_itype_tac h1 h2) sem_LHU rfl _ (gen_LHU.eq _ _ _ m (start m) _ _)
    | sb a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact store_gen m h hirq hpc 1 h1 (by rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_SB rfl _ (gen_SB.eq _ _ _ m (start m) _ _)
    | sh a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact store_gen m h hirq hpc 2 h1 (by rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_SH rfl _ (gen_SH.eq _ _ _ m (start m) _ _)
    | sw a b imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact store_gen m h hirq hpc 4 h1 (by rw [← rs2_eq, ← rs1_eq]; unfold ext_decode; simp only [op_lit _ _ h1, f3_lit _ _ h2]; rfl)
        sem_SW rfl _ (gen_SW.eq _ _ _ m (start m) _ _)
    | addi rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_gen m h hirq hpc .ADDI h1 (by dec_itype_tac h1 h2) sem_ADDI rfl _ (gen_ADDI.eq _ _ _ m (start m) _ _)
    | slti rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_gen m h hirq hpc .SLTI h1 (by dec_itype_tac h1 h2) sem_SLTI rfl _ (gen_SLTI.eq _ _ _ m (start m) _ _)
    | sltiu rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_gen m h hirq hpc .SLTIU h1 (by dec_itype_tac h1 h2) sem_SLTIU rfl _ (gen_SLTIU.eq _ _ _ m (start m) _ _)
    | xori rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_gen m h hirq hpc .XORI h1 (by dec_itype_tac h1 h2) sem_XORI rfl _ (gen_XORI.eq _ _ _ m (start m) _ _)
    | ori rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_gen m h hirq hpc .ORI h1 (by dec_itype_tac h1 h2) sem_ORI rfl _ (gen_ORI.eq _ _ _ m (start m) _ _)
    | andi rd a imm =>
      obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
      exact itype_gen m h hirq hpc .ANDI h1 (by dec_itype_tac h1 h2) sem_ANDI rfl _ (gen_ANDI.eq _ _ _ m (start m) _ _)
    | slli rd a sh =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact shift_gen m h hirq hpc .SLLI h1 (by
          rw [← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f3_lit _ _ h2, hi6_zero _ h3, b25_zero _ h3]; rfl)
        sem_SLLI rfl _ (gen_SLLI.eq _ _ _ m (start m) _ _)
    | srli rd a sh =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact shift_gen m h hirq hpc .SRLI h1 (by
          rw [← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f3_lit _ _ h2, hi6_zero _ h3, b25_zero _ h3]; rfl)
        sem_SRLI rfl _ (gen_SRLI.eq _ _ _ m (start m) _ _)
    | srai rd a sh =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact shift_gen m h hirq hpc .SRAI h1 (by
          rw [← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f3_lit _ _ h2, hi6_srai _ h3, b25_srai _ h3]; rfl)
        sem_SRAI rfl _ (gen_SRAI.eq _ _ _ m (start m) _ _)
    | add rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .ADD h1 (by dec_rtype_tac h1 h2 h3) sem_ADD rfl _ (gen_ADD.eq _ _ _ m (start m) _ _)
    | sub rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .SUB h1 (by dec_rtype_tac h1 h2 h3) sem_SUB rfl _ (gen_SUB.eq _ _ _ m (start m) _ _)
    | sll rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .SLL h1 (by dec_rtype_tac h1 h2 h3) sem_SLL rfl _ (gen_SLL.eq _ _ _ m (start m) _ _)
    | slt rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .SLT h1 (by dec_rtype_tac h1 h2 h3) sem_SLT rfl _ (gen_SLT.eq _ _ _ m (start m) _ _)
    | sltu rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .SLTU h1 (by dec_rtype_tac h1 h2 h3) sem_SLTU rfl _ (gen_SLTU.eq _ _ _ m (start m) _ _)
    | xor rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .XOR h1 (by dec_rtype_tac h1 h2 h3) sem_XOR rfl _ (gen_XOR.eq _ _ _ m (start m) _ _)
    | srl rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .SRL h1 (by dec_rtype_tac h1 h2 h3) sem_SRL rfl _ (gen_SRL.eq _ _ _ m (start m) _ _)
    | sra rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .SRA h1 (by dec_rtype_tac h1 h2 h3) sem_SRA rfl _ (gen_SRA.eq _ _ _ m (start m) _ _)
    | or rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .OR h1 (by dec_rtype_tac h1 h2 h3) sem_OR rfl _ (gen_OR.eq _ _ _ m (start m) _ _)
    | and rd a b =>
      obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
      exact rtype_gen m h hirq hpc .AND h1 (by dec_rtype_tac h1 h2 h3) sem_AND rfl _ (gen_AND.eq _ _ _ m (start m) _ _)
    | mul rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact mul_gen m h hirq hpc ⟨false, true, true⟩ h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        sem_MUL rfl _ (gen_MUL.eq _ _ _ m (start m) _ _)
    | mulh rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact mul_gen m h hirq hpc ⟨true, true, true⟩ h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        sem_MULH rfl _ (gen_MULH.eq _ _ _ m (start m) _ _)
    | mulhsu rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact mul_gen m h hirq hpc ⟨true, true, false⟩ h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        sem_MULHSU rfl _ (gen_MULHSU.eq _ _ _ m (start m) _ _)
    | mulhu rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact mul_gen m h hirq hpc ⟨true, false, false⟩ h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        sem_MULHU rfl _ (gen_MULHU.eq _ _ _ m (start m) _ _)
    | div rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact div_gen m h hirq hpc false h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        sem_DIV rfl _ (gen_DIV.eq _ _ _ m (start m) _ _)
    | divu rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact div_gen m h hirq hpc true h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        sem_DIVU rfl _ (gen_DIVU.eq _ _ _ m (start m) _ _)
    | rem rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rem_gen m h hirq hpc false h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        sem_REM rfl _ (gen_REM.eq _ _ _ m (start m) _ _)
    | remu rd a b =>
      obtain ⟨h1, h2, hm, h3, rfl, rfl, rfl⟩ := hspec
      exact rem_gen m h hirq hpc true h1 (by
          rw [← rs2_eq, ← rs1_eq, ← rd_eq]; unfold ext_decode
          simp only [op_lit _ _ h1, f7_lit _ _ h2, f3_lit _ _ h3, m_enabled m hm, zmmul_enabled m hm]; rfl)
        sem_REMU rfl _ (gen_REMU.eq _ _ _ m (start m) _ _)
    | fence => exact fence_gen m h hirq hpc hspec sem_FENCE rfl _ (gen_FENCE.eq _ _ m (start m) _ _)
  · exact slowF_spec m h

/-! ## The step on the record, and the loops -/

/-- A step of `generated` that stops leaves the state as it was (for every state). -/
theorem genStepF_stop (m : M) (pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k')
    (h : genStepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k =
      .stop pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    (⟨pc', x', pages', minstret', mcycle', mtime', mip', minc', cnt', k'⟩ : M) = m := by
  unfold genStepF at h
  dsimp only at h
  split at h
  · generalize fastDecode (rd32 m.pages m.pc) (m.k.misa &&& 0x1000 != 0) = d at h
    -- an arm: the generated function is the compiler's code (`gen_NAME.eq`), which stops only on the
    -- slow path
    cases d <;> first
      | exact slowF_stop h
      | (simp only [
      gen_LUI.eq, gen_AUIPC.eq, gen_JAL.eq, gen_JALR.eq, gen_BEQ.eq, gen_BNE.eq, gen_BLT.eq, gen_BGE.eq,
      gen_BLTU.eq, gen_BGEU.eq, gen_LB.eq, gen_LH.eq, gen_LW.eq, gen_LBU.eq, gen_LHU.eq, gen_SB.eq,
      gen_SH.eq, gen_SW.eq, gen_ADDI.eq, gen_SLTI.eq, gen_SLTIU.eq, gen_XORI.eq, gen_ORI.eq, gen_ANDI.eq,
      gen_SLLI.eq, gen_SRLI.eq, gen_SRAI.eq, gen_ADD.eq, gen_SUB.eq, gen_SLL.eq, gen_SLT.eq, gen_SLTU.eq,
      gen_XOR.eq, gen_SRL.eq, gen_SRA.eq, gen_OR.eq, gen_AND.eq, gen_FENCE.eq, gen_MUL.eq, gen_MULH.eq,
      gen_MULHSU.eq, gen_MULHU.eq, gen_DIV.eq, gen_DIVU.eq, gen_REM.eq, gen_REMU.eq] at h
         exact armK_stop h)
  · exact slowF_stop h

/-- One step of `generated` is one step of `RV32_Arch_Model`'s driver on the view, and keeps the invariant. -/
theorem genStep_view (m : M) (h : Inv m) :
    (∀ m', genStep m = some m' → Inv m') ∧ (genStep m).map view = RV32_Arch_Model.driverStep (view m).1 (view m).2 := by
  have hs := genStepF_spec m h
  unfold genStep
  revert hs
  cases genStepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | next pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨fun m' e => by cases e; exact hi, by rw [hd]; rfl⟩
  | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨fun m' e => by cases e; exact hi, by rw [hd]; rfl⟩
  | stop pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨_, hd⟩
    refine ⟨fun m' e => ?_, ?_⟩
    · simp at e
    · rw [hd]; rfl

/-- `generated`'s loop on the state's fields is LIFT's `runByStep` on `genStep`. -/
theorem genLoop_eq : ∀ (n : Nat) (m : M),
    genLoop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n =
      runByStep genStep (fun m => m.k.htif.done) n m
  | 0, _ => rfl
  | n + 1, m => by
    simp only [genLoop, runByStep]
    split
    · rfl
    · unfold genStep
      cases hs : genStepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
      | next pc x pages minstret mcycle mtime mip minc cnt k =>
        exact genLoop_eq n ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
      | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        exact genLoop_eq n ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
      | stop pc x pages minstret mcycle mtime mip minc cnt k =>
        have := genStepF_stop m _ _ _ _ _ _ _ _ _ _ hs
        simp only
        rw [this]

/-- The counting loop runs as the loop: the same state, stop reason and steps left. -/
theorem genLoopStats_loop : ∀ (n : Nat) (pc : UInt32) (x : Regs) (pages : Pages)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (slow : Nat),
    ((genLoopStats pc x pages minstret mcycle mtime mip minc cnt k slow n).1,
      (genLoopStats pc x pages minstret mcycle mtime mip minc cnt k slow n).2.1,
      (genLoopStats pc x pages minstret mcycle mtime mip minc cnt k slow n).2.2.1) =
      genLoop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k, slow => by
    simp only [genLoopStats, genLoop]
    split
    · rfl
    · cases genStepF pc x pages minstret mcycle mtime mip minc cnt k with
      | next pc x pages minstret mcycle mtime mip minc cnt k => exact genLoopStats_loop n _ _ _ _ _ _ _ _ _ _ _
      | nextS pc x pages minstret mcycle mtime mip minc cnt k => exact genLoopStats_loop n _ _ _ _ _ _ _ _ _ _ _
      | stop pc x pages minstret mcycle mtime mip minc cnt k => rfl

/-- `genRunStats` runs as `genRun`. -/
theorem genRunStats_run (m : M) (n : Nat) :
    ((genRunStats m n).1, (genRunStats m n).2.1, (genRunStats m n).2.2.1) = genRun m n :=
  genLoopStats_loop n _ _ _ _ _ _ _ _ _ _ 0

end LIFTRV32Sail.Generated_Engine
