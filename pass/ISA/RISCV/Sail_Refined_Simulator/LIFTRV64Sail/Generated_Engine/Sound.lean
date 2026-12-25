/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `generated`: its step is `RV64_Arch_Model`'s driver step on the view

RV32's `Generated_Engine/Sound.lean` at RV64. `genStepF_spec`: one step of `generated` (`Generated_Engine/Step.lean`)
satisfies `RSpec` (`Fast_Arch_Proof/Slow.lean`) from every state with `Fast_Engine`'s invariant: its next state keeps
the invariant and is `RV64_Arch_Model.driverStep` on the view. One lemma does every arm (`genK_spec`, from `genFin_spec`):
- the fetched word decodes to the instruction `i` (`RV64_Arch_Model.ext_decode`), and `semOf i` is the kind's term with
  the word's fields: the decoder's facts of `Fast_Arch_Proof/DecSpec.lean` (`decode_spec`, `dec_utype` …), the same
  lemmas the hand-written arms use;
- the generated function is the compiler's code of the term in continuation style (`gen_NAME.eq`, from the
  specializer), which is the direct code with the arm's continuations (`compileRunK_eq`);
- when it retires: the compiler's theorem on `Fast_Engine`'s state (`compileRun_arch`) and `semOf.sound` (the
  instruction is not an AMO) give `execute (preExec m) i = (.Retire_Success, afterExec …)`, which is what
  `fast_retire` (`Fast_Arch_Proof/FastStep.lean`) takes; otherwise (a trap, an access or a TLB fill the target
  declines) the slow path's lemma (`slowF_spec`).
No instruction is proved by hand: the instruction semantics come from the compiler's theorem. The per-kind work is
the decoder's facts and the fields' values (`immI_f` …). Then `genStep_view`, `genRunN_view` (`n` steps are `n` steps
of the driver loop on the view, `archLoop`), `genLoop_eq_runN` (the loop on the state's fields is `genRunN` on the
record) and `genLoopStats_loop` (the counting loop runs as the loop). Kernel-only; gated in `LIFTRV64Sail/Audit.lean`.
-/
import LIFTRV64Sail.Generated_Engine.Step
import LIFTRV64Sail.Generated_Engine.IfaceSound
import LIFTRV64Sail.Fast_Arch_Proof.ArchFast

set_option maxHeartbeats 1000000

namespace LIFTRV64Sail.Generated_Engine

open LIFT LIFT.ISem LIFTRV64Sail.ISem LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Fast_Arch_Proof
  LIFTRV64Sail.RV64_Arch_Model

/-! ## The fields: the low bits of the decoder's words -/

theorem sext_field {n : Nat} (x : BitVec n) (hn : n ≤ 32) (u : UInt32) (hu : u.toBitVec = x.signExtend 32) :
    u.toBitVec.setWidth n = x := by
  rw [hu]; apply BitVec.eq_of_getLsbD_eq; intro i hi
  rw [BitVec.getLsbD_setWidth, BitVec.getLsbD_signExtend]
  simp [hi, show i < 32 by omega]

theorem immI_f (w : UInt32) : (immI w).toBitVec.setWidth 12 = iF w := sext_field _ (by decide) _ (immI_eq w)
theorem immS_f (w : UInt32) : (immS w).toBitVec.setWidth 12 = sF w := sext_field _ (by decide) _ (immS_eq w)
theorem immB_f (w : UInt32) : (immB w).toBitVec.setWidth 13 = bF w := sext_field _ (by decide) _ (immB_eq w)
theorem immJ_f (w : UInt32) : (immJ w).toBitVec.setWidth 21 = jF w := sext_field _ (by decide) _ (immJ_eq w)

/-- A field of the word as a shift: its low bits. -/
theorem shr_f (w : UInt32) (s n : Nat) (hs : s < 32) (_hn : s + n ≤ 32) :
    (w >>> UInt32.ofNat s).toBitVec.setWidth n = (w.toBitVec >>> s).setWidth n := by
  rw [u32_shr, UInt32.toNat_ofNat', Nat.mod_eq_of_lt (by omega : s < 2 ^ 32), Nat.mod_eq_of_lt hs]

theorem shr_extract (w : UInt32) (s n : Nat) (_hn : s + n ≤ 32) (h0 : 0 < n) :
    (w.toBitVec >>> s).setWidth n = (w.toBitVec.extractLsb (s + n - 1) s).cast (by omega) := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp [BitVec.getLsbD_ushiftRight, hi]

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

/-- The decoder's immediates are sign-extended to 32 bits (the form `sext`). -/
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
theorem immU_f (w : UInt32) : Rep.abs ((FForm.shl 12).val (t := .bv 20) (w &&& 0xFFFFF000)) = uF w := by
  show ((w &&& 0xFFFFF000) >>> UInt32.ofNat 12).toBitVec.setWidth 20 = w.toBitVec.extractLsb 31 12
  rw [shr12_and]; exact f12_20 w

/-! ## One arm -/

/-- **Every arm of `generated`'s step**: the fetched word decodes to `i` (not an AMO), `semOf i` is the term `t`
with the fields' values through their forms (`env.absF fm`, the words keeping the forms' promises), and the arm runs
the code of `t` (`r`) from `start m`. -/
theorem genFin_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (wordAt m).toBitVec = i) (hA : i.isAMO = false)
    {Γ : List Ty} (t : Stmt isemSig64 ExceptionType Γ) (env : REnv Γ) (fm : List FForm) (hfm : env.Holds fm)
    (hsem : semOf i = some ⟨Γ, t, env.absF fm⟩)
    (r : Option (Outcome ExceptionType 64 × CS)) (hr : r = compileRun fastIface fm t env m (start m)) :
    RSpec m (genFin r m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  subst hr
  unfold genFin
  split
  next s' heq =>
    obtain ⟨hok, hrun⟩ := compileRun_arch m h t env hfm heq
    apply fast_retire m h hirq hal hpc hlow i hdec s'.npc s'.regs s'.pages hok.2.1 hok.2.2
    rw [semOf.sound hsem hA]; exact hrun
  next => exact slowF_spec m h

/-- The continuations `generated`'s arms pass at `m` (`genStepF`'s `retK done doneR slow` and `slow`). -/
abbrev armK (m : M) : Outcome ExceptionType 64 → CS → R :=
  retK (fun npc x pages => fin npc x pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k)
    (fun npc x pages rd v => fin npc (rset x rd v) pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k)
    (fun _ => slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k)

/-- The slow path from `m`, as the arms' second continuation. -/
abbrev armKf (m : M) : Unit → R :=
  fun _ => slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k

/-- **Every arm of `generated`'s step, in continuation style**: the arm runs the code of `t` from `start m` with the
continuations `armK m` and `armKf m`; by `compileRunK_eq` it is `genFin` of the direct code (on `retire`, whether a
write is pending or not: `doneR`'s write is `CS.regs`'s). -/
theorem genK_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (wordAt m).toBitVec = i) (hA : i.isAMO = false)
    {Γ : List Ty} (t : Stmt isemSig64 ExceptionType Γ) (env : REnv Γ) (fm : List FForm) (hfm : env.Holds fm)
    (hsem : semOf i = some ⟨Γ, t, env.absF fm⟩)
    (y : R) (hy : y = compileRunK fastIface R fm t env m (start m) (armK m) (armKf m)) : RSpec m y := by
  subst hy
  rw [compileRunK_eq]
  have e := genFin_spec m h hirq hal hpc hlow i hdec hA t env fm hfm hsem _ rfl
  revert e
  rcases compileRun fastIface fm t env m (start m) with _ | ⟨o, ⟨npc, x, pages, w, rd, v⟩⟩
  · exact id
  · cases o
    · cases w <;> exact id
    all_goals exact id

/-- An arm with three fields: their values `e0 e1 e2` are the instruction's fields. -/
theorem arm3 (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (wordAt m).toBitVec = i) (hA : i.isAMO = false)
    {t0 t1 t2 : Ty} (t : Stmt isemSig64 ExceptionType [t0, t1, t2]) (f0 : Rep t0) (f1 : Rep t1) (f2 : Rep t2)
    (p0 p1 p2 : FForm) (e0 : t0.denote) (e1 : t1.denote) (e2 : t2.denote) (h0 : Rep.abs (p0.val f0) = e0)
    (h1 : Rep.abs (p1.val f1) = e1) (h2 : Rep.abs (p2.val f2) = e2)
    (hsem : semOf i = some ⟨_, t, .cons e0 (.cons e1 (.cons e2 .nil))⟩)
    (hfm : REnv.Holds [p0, p1, p2] (.cons f0 (.cons f1 (.cons f2 .nil))))
    (y : R) (hy : y = compileRunK fastIface R [p0, p1, p2] t (.cons f0 (.cons f1 (.cons f2 .nil))) m (start m)
      (armK m) (armKf m)) :
    RSpec m y := by
  refine genK_spec m h hirq hal hpc hlow i hdec hA t _ [p0, p1, p2] hfm ?_ y hy
  show semOf i = some ⟨_, t, .cons (Rep.abs (p0.val f0)) (.cons (Rep.abs (p1.val f1)) (.cons (Rep.abs (p2.val f2)) .nil))⟩
  rw [h0, h1, h2]; exact hsem

/-- An arm with two fields. -/
theorem arm2 (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (wordAt m).toBitVec = i) (hA : i.isAMO = false)
    {t0 t1 : Ty} (t : Stmt isemSig64 ExceptionType [t0, t1]) (f0 : Rep t0) (f1 : Rep t1) (p0 p1 : FForm)
    (e0 : t0.denote) (e1 : t1.denote) (h0 : Rep.abs (p0.val f0) = e0) (h1 : Rep.abs (p1.val f1) = e1)
    (hsem : semOf i = some ⟨_, t, .cons e0 (.cons e1 .nil)⟩) (hfm : REnv.Holds [p0, p1] (.cons f0 (.cons f1 .nil)))
    (y : R) (hy : y = compileRunK fastIface R [p0, p1] t (.cons f0 (.cons f1 .nil)) m (start m) (armK m) (armKf m)) :
    RSpec m y := by
  refine genK_spec m h hirq hal hpc hlow i hdec hA t _ [p0, p1] hfm ?_ y hy
  show semOf i = some ⟨_, t, .cons (Rep.abs (p0.val f0)) (.cons (Rep.abs (p1.val f1)) .nil)⟩
  rw [h0, h1]; exact hsem

/-! ## The arms by the fields' layout -/

section Arms

variable (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
  (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true)
include h hirq hal hpc

set_option quotPrecheck false

local notation "W" => wordAt m

/-- The fields `(imm, rs1, rd)` with an I-format immediate: the I-type ALU instructions, JALR, the loads, ADDIW. -/
theorem iarm (c : UInt32) (hop : opOf W = c) (hc : c &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (W).toBitVec = i) (hA : i.isAMO = false) (t : Stmt isemSig64 ExceptionType [.bv 12, .bv 5, .bv 5])
    (hsem : semOf i = some ⟨_, t, .cons (iF W) (.cons (rs1F W) (.cons (rdF W) .nil))⟩)
    (y : R) (hy : y = compileRunK fastIface R [.sext, .low, .low] t (.cons (immI W) (.cons (rs1Of W) (.cons (rdOf W) .nil)))
      m (start m) (armK m) (armKf m)) : RSpec m y :=
  arm3 m h hirq hal hpc (low_of_op _ _ hop hc) i hdec hA t _ _ _ .sext .low .low _ _ _ (immI_f W) (rs1R_f W)
    (rdR_f W) hsem ⟨immI_s W, trivial, trivial, trivial⟩ y hy

/-- The fields `(imm, rs2, rs1)` with an S-format immediate: the stores. -/
theorem sarm (hop : opOf W = 0x23) (i : Instr) (hdec : ext_decode (view m).1 (W).toBitVec = i) (hA : i.isAMO = false)
    (t : Stmt isemSig64 ExceptionType [.bv 12, .bv 5, .bv 5])
    (hsem : semOf i = some ⟨_, t, .cons (sF W) (.cons (rs2F W) (.cons (rs1F W) .nil))⟩)
    (y : R) (hy : y = compileRunK fastIface R [.sext, .low, .low] t (.cons (immS W) (.cons (rs2Of W) (.cons (rs1Of W) .nil)))
      m (start m) (armK m) (armKf m)) : RSpec m y :=
  arm3 m h hirq hal hpc (low_of_op _ _ hop (by decide)) i hdec hA t _ _ _ .sext .low .low _ _ _ (immS_f W) (rs2R_f W)
    (rs1R_f W) hsem ⟨immS_s W, trivial, trivial, trivial⟩ y hy

/-- The fields `(imm, rs2, rs1)` with a B-format offset: the branches. -/
theorem barm (hop : opOf W = 0x63) (i : Instr) (hdec : ext_decode (view m).1 (W).toBitVec = i) (hA : i.isAMO = false)
    (t : Stmt isemSig64 ExceptionType [.bv 13, .bv 5, .bv 5])
    (hsem : semOf i = some ⟨_, t, .cons (bF W) (.cons (rs2F W) (.cons (rs1F W) .nil))⟩)
    (y : R) (hy : y = compileRunK fastIface R [.sext, .low, .low] t (.cons (immB W) (.cons (rs2Of W) (.cons (rs1Of W) .nil)))
      m (start m) (armK m) (armKf m)) : RSpec m y :=
  arm3 m h hirq hal hpc (low_of_op _ _ hop (by decide)) i hdec hA t _ _ _ .sext .low .low _ _ _ (immB_f W) (rs2R_f W)
    (rs1R_f W) hsem ⟨immB_s W, trivial, trivial, trivial⟩ y hy

/-- The fields `(rs2, rs1, rd)`: the register operations, M, and their word forms. -/
theorem rarm (c : UInt32) (hop : opOf W = c) (hc : c &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (W).toBitVec = i) (hA : i.isAMO = false) (t : Stmt isemSig64 ExceptionType [.bv 5, .bv 5, .bv 5])
    (hsem : semOf i = some ⟨_, t, .cons (rs2F W) (.cons (rs1F W) (.cons (rdF W) .nil))⟩)
    (y : R) (hy : y = compileRunK fastIface R [.low, .low, .low] t (.cons (rs2Of W) (.cons (rs1Of W) (.cons (rdOf W) .nil)))
      m (start m) (armK m) (armKf m)) : RSpec m y :=
  arm3 m h hirq hal hpc (low_of_op _ _ hop hc) i hdec hA t _ _ _ .low .low .low _ _ _ (rs2R_f W) (rs1R_f W) (rdR_f W)
    hsem ⟨trivial, trivial, trivial, trivial⟩ y hy

/-- The fields `(shamt, rs1, rd)` with a 6-bit amount: the shifts by an immediate. -/
theorem sh6arm (hop : opOf W = 0x13) (i : Instr) (hdec : ext_decode (view m).1 (W).toBitVec = i) (hA : i.isAMO = false)
    (t : Stmt isemSig64 ExceptionType [.bv 6, .bv 5, .bv 5])
    (hsem : semOf i = some ⟨_, t, .cons (sh6F W) (.cons (rs1F W) (.cons (rdF W) .nil))⟩)
    (y : R) (hy : y = compileRunK fastIface R [.low, .low, .low] t (.cons (sh6Of W) (.cons (rs1Of W) (.cons (rdOf W) .nil)))
      m (start m) (armK m) (armKf m)) : RSpec m y :=
  arm3 m h hirq hal hpc (low_of_op _ _ hop (by decide)) i hdec hA t _ _ _ .low .low .low _ _ _ (sh6_eq W).symm
    (rs1R_f W) (rdR_f W) hsem ⟨trivial, trivial, trivial, trivial⟩ y hy

/-- The fields `(shamt, rs1, rd)` with a 5-bit amount: the word shifts by an immediate. -/
theorem sh5arm (hop : opOf W = 0x1b) (i : Instr) (hdec : ext_decode (view m).1 (W).toBitVec = i) (hA : i.isAMO = false)
    (t : Stmt isemSig64 ExceptionType [.bv 5, .bv 5, .bv 5])
    (hsem : semOf i = some ⟨_, t, .cons (rs2F W) (.cons (rs1F W) (.cons (rdF W) .nil))⟩)
    (y : R) (hy : y = compileRunK fastIface R [.low, .low, .low] t (.cons (rs2Of W) (.cons (rs1Of W) (.cons (rdOf W) .nil)))
      m (start m) (armK m) (armKf m)) : RSpec m y :=
  arm3 m h hirq hal hpc (low_of_op _ _ hop (by decide)) i hdec hA t _ _ _ .low .low .low _ _ _ (rs2_eq W).symm
    (rs1R_f W) (rdR_f W) hsem ⟨trivial, trivial, trivial, trivial⟩ y hy

/-- The fields `(imm, rd)` with the upper immediate: LUI, AUIPC. -/
theorem uarm (c : UInt32) (hop : opOf W = c) (hc : c &&& 3 = 3) (i : Instr)
    (hdec : ext_decode (view m).1 (W).toBitVec = i) (hA : i.isAMO = false) (t : Stmt isemSig64 ExceptionType [.bv 20, .bv 5])
    (hsem : semOf i = some ⟨_, t, .cons (uF W) (.cons (rdF W) .nil)⟩)
    (y : R) (hy : y = compileRunK fastIface R [.shl 12, .low] t (.cons (W &&& 0xFFFFF000) (.cons (rdOf W) .nil))
      m (start m) (armK m) (armKf m)) : RSpec m y :=
  arm2 m h hirq hal hpc (low_of_op _ _ hop hc) i hdec hA t _ _ (.shl 12) .low _ _ (immU_f W) (rdR_f W) hsem
    ⟨immU_z W, trivial, trivial⟩ y hy

/-- The fields `(imm, rd)` with a J-format offset: JAL. -/
theorem jarm (hop : opOf W = 0x6f) (i : Instr) (hdec : ext_decode (view m).1 (W).toBitVec = i) (hA : i.isAMO = false)
    (t : Stmt isemSig64 ExceptionType [.bv 21, .bv 5])
    (hsem : semOf i = some ⟨_, t, .cons (jF W) (.cons (rdF W) .nil)⟩)
    (y : R) (hy : y = compileRunK fastIface R [.sext, .low] t (.cons (immJ W) (.cons (rdOf W) .nil))
      m (start m) (armK m) (armKf m)) : RSpec m y :=
  arm2 m h hirq hal hpc (low_of_op _ _ hop (by decide)) i hdec hA t _ _ .sext .low _ _ (immJ_f W) (rdR_f W) hsem
    ⟨immJ_s W, trivial, trivial⟩ y hy

/-- FENCE's fields `(pred, succ)`. -/
theorem farm (hw : W &&& 0xF00FFFFF = 0x0000000F)
    (y : R) (hy : y = compileRunK fastIface R [.low, .low] sem_FENCE (.cons (W >>> 24) (.cons (W >>> 20) .nil))
      m (start m) (armK m) (armKf m)) : RSpec m y := by
  obtain ⟨hdec, hsem⟩ := dec_fence (view m).1 _ hw
  exact arm2 m h hirq hal hpc (fence_low _ hw) _ hdec rfl sem_FENCE _ _ .low .low _ _ (f24_4 W) (f20_4 W) hsem
    ⟨trivial, trivial, trivial⟩ y hy

end Arms

/-! ## The step -/

/-- **One step of `generated`, on the state's fields, is `RV64_Arch_Model`'s driver step on the view** (`RSpec`), and
keeps the invariant. -/
theorem genStepF_spec (m : M) (h : Inv m) :
    RSpec m (genStepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  unfold genStepF genStepFK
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
      | fence => exact farm m h hirq hal hpc hspec _ (gen_FENCE.eq _ _ m (start m) _ _)
      | lui rd imm =>
        obtain ⟨h1, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_utype (view m).1 _ _ h1 _ sem_LUI (.inl ⟨rfl, rfl, rfl⟩)
        exact uarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_LUI.eq _ _ m (start m) _ _)
      | auipc rd imm =>
        obtain ⟨h1, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_utype (view m).1 _ _ h1 _ sem_AUIPC (.inr ⟨rfl, rfl, rfl⟩)
        exact uarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_AUIPC.eq _ _ m (start m) _ _)
      | jal rd imm =>
        obtain ⟨h1, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_jal (view m).1 _ h1
        exact jarm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_JAL.eq _ _ m (start m) _ _)
      | jalr rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_jalr (view m).1 _ h1 h2
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_JALR.eq _ _ _ m (start m) _ _)
      | beq a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BEQ (.inl ⟨rfl, rfl, rfl⟩)
        exact barm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_BEQ.eq _ _ _ m (start m) _ _)
      | bne a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BNE (.inr (.inl ⟨rfl, rfl, rfl⟩))
        exact barm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_BNE.eq _ _ _ m (start m) _ _)
      | blt a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BLT (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        exact barm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_BLT.eq _ _ _ m (start m) _ _)
      | bge a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BGE (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))
        exact barm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_BGE.eq _ _ _ m (start m) _ _)
      | bltu a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BLTU
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))))
        exact barm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_BLTU.eq _ _ _ m (start m) _ _)
      | bgeu a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_btype (view m).1 _ h1 _ h2 _ sem_BGEU
          (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩)))))
        exact barm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_BGEU.eq _ _ _ m (start m) _ _)
      | lb rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LB (.inl ⟨rfl, rfl, rfl, rfl⟩)
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_LB.eq _ _ _ m (start m) _ _)
      | lh rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LH (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_LH.eq _ _ _ m (start m) _ _)
      | lw rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LW (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_LW.eq _ _ _ m (start m) _ _)
      | ld rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LD
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_LD.eq _ _ _ m (start m) _ _)
      | lbu rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LBU
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_LBU.eq _ _ _ m (start m) _ _)
      | lhu rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LHU
          (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_LHU.eq _ _ _ m (start m) _ _)
      | lwu rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_load (view m).1 _ h1 _ h2 _ _ sem_LWU
          (.inr (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩))))))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_LWU.eq _ _ _ m (start m) _ _)
      | sb a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_store (view m).1 _ h1 _ h2 _ sem_SB (.inl ⟨rfl, rfl, rfl⟩)
        exact sarm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SB.eq _ _ _ m (start m) _ _)
      | sh a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_store (view m).1 _ h1 _ h2 _ sem_SH (.inr (.inl ⟨rfl, rfl, rfl⟩))
        exact sarm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SH.eq _ _ _ m (start m) _ _)
      | sw a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_store (view m).1 _ h1 _ h2 _ sem_SW (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        exact sarm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SW.eq _ _ _ m (start m) _ _)
      | sd a b imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_store (view m).1 _ h1 _ h2 _ sem_SD (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩)))
        exact sarm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SD.eq _ _ _ m (start m) _ _)
      | addi rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_ADDI (.inl ⟨rfl, rfl, rfl⟩)
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_ADDI.eq _ _ _ m (start m) _ _)
      | slti rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_SLTI (.inr (.inl ⟨rfl, rfl, rfl⟩))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SLTI.eq _ _ _ m (start m) _ _)
      | sltiu rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_SLTIU (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SLTIU.eq _ _ _ m (start m) _ _)
      | xori rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_XORI (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_XORI.eq _ _ _ m (start m) _ _)
      | ori rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_ORI
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_ORI.eq _ _ _ m (start m) _ _)
      | andi rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_itype (view m).1 _ h1 _ h2 _ sem_ANDI
          (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩)))))
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_ANDI.eq _ _ _ m (start m) _ _)
      | slli rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shift (view m).1 _ h1 _ _ h2 h3 _ sem_SLLI (.inl ⟨rfl, rfl, rfl, rfl⟩)
        exact sh6arm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SLLI.eq _ _ _ m (start m) _ _)
      | srli rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shift (view m).1 _ h1 _ _ h2 h3 _ sem_SRLI (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        exact sh6arm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SRLI.eq _ _ _ m (start m) _ _)
      | srai rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shift (view m).1 _ h1 _ _ h2 h3 _ sem_SRAI (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩))
        exact sh6arm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SRAI.eq _ _ _ m (start m) _ _)
      | add rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_ADD (.inl ⟨rfl, rfl, rfl, rfl⟩)
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_ADD.eq _ _ _ m (start m) _ _)
      | sll rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_SLL (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SLL.eq _ _ _ m (start m) _ _)
      | slt rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_SLT (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SLT.eq _ _ _ m (start m) _ _)
      | sltu rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_SLTU
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SLTU.eq _ _ _ m (start m) _ _)
      | xor rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_XOR
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_XOR.eq _ _ _ m (start m) _ _)
      | srl rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_SRL
          (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SRL.eq _ _ _ m (start m) _ _)
      | or rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_OR
          (.inr (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_OR.eq _ _ _ m (start m) _ _)
      | and rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_AND
          (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_AND.eq _ _ _ m (start m) _ _)
      | sub rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_SUB
          (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))))))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SUB.eq _ _ _ m (start m) _ _)
      | sra rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtype (view m).1 _ h1 _ _ h7 h3 _ sem_SRA
          (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩)))))))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SRA.eq _ _ _ m (start m) _ _)
      | mul rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MUL (.inl ⟨rfl, rfl, rfl⟩)
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_MUL.eq _ _ _ m (start m) _ _)
      | mulh rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MULH (.inr (.inl ⟨rfl, rfl, rfl⟩))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_MULH.eq _ _ _ m (start m) _ _)
      | mulhsu rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MULHSU
          (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_MULHSU.eq _ _ _ m (start m) _ _)
      | mulhu rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MULHU
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_MULHU.eq _ _ _ m (start m) _ _)
      | div rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_DIV
          (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_DIV.eq _ _ _ m (start m) _ _)
      | divu rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_DIVU
          (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_DIVU.eq _ _ _ m (start m) _ _)
      | rem rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_REM
          (.inr (.inr (.inr (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_REM.eq _ _ _ m (start m) _ _)
      | remu rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mul (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_REMU
          (.inr (.inr (.inr (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩)))))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_REMU.eq _ _ _ m (start m) _ _)
      | addiw rd a imm =>
        obtain ⟨h1, h2, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_addiw (view m).1 _ h1 h2
        exact iarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_ADDIW.eq _ _ _ m (start m) _ _)
      | slliw rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shiftw (view m).1 _ h1 _ _ h2 h3 _ sem_SLLIW (.inl ⟨rfl, rfl, rfl, rfl⟩)
        exact sh5arm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SLLIW.eq _ _ _ m (start m) _ _)
      | srliw rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shiftw (view m).1 _ h1 _ _ h2 h3 _ sem_SRLIW (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        exact sh5arm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SRLIW.eq _ _ _ m (start m) _ _)
      | sraiw rd a sh =>
        obtain ⟨h1, h2, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_shiftw (view m).1 _ h1 _ _ h2 h3 _ sem_SRAIW (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩))
        exact sh5arm m h hirq hal hpc h1 _ hdec rfl _ hsem _ (gen_SRAIW.eq _ _ _ m (start m) _ _)
      | addw rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h7 h3 _ sem_ADDW (.inl ⟨rfl, rfl, rfl, rfl⟩)
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_ADDW.eq _ _ _ m (start m) _ _)
      | sllw rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h7 h3 _ sem_SLLW (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SLLW.eq _ _ _ m (start m) _ _)
      | srlw rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h7 h3 _ sem_SRLW (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩)))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SRLW.eq _ _ _ m (start m) _ _)
      | subw rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h7 h3 _ sem_SUBW
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl, rfl⟩))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SUBW.eq _ _ _ m (start m) _ _)
      | sraw rd a b =>
        obtain ⟨h1, h7, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_rtypew (view m).1 _ h1 _ _ h7 h3 _ sem_SRAW
          (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl, rfl⟩))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_SRAW.eq _ _ _ m (start m) _ _)
      | mulw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_MULW (.inl ⟨rfl, rfl, rfl⟩)
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_MULW.eq _ _ _ m (start m) _ _)
      | divw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_DIVW (.inr (.inl ⟨rfl, rfl, rfl⟩))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_DIVW.eq _ _ _ m (start m) _ _)
      | divuw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_DIVUW
          (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩)))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_DIVUW.eq _ _ _ m (start m) _ _)
      | remw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_REMW
          (.inr (.inr (.inr (.inl ⟨rfl, rfl, rfl⟩))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_REMW.eq _ _ _ m (start m) _ _)
      | remuw rd a b =>
        obtain ⟨h1, h7, hmo, h3, rfl, rfl, rfl⟩ := hspec
        obtain ⟨hdec, hsem⟩ := dec_mulw (view m).1 _ (hm hmo) h1 h7 _ h3 _ sem_REMUW
          (.inr (.inr (.inr (.inr ⟨rfl, rfl, rfl⟩))))
        exact rarm m h hirq hal hpc _ h1 (by decide) _ hdec rfl _ hsem _ (gen_REMUW.eq _ _ _ m (start m) _ _)
    next => exact slowF_spec m h
  next => exact slowF_spec m h

/-! ## The step on the record, and the loops -/

/-- **One step of `generated`** keeps the invariant and is `RV64_Arch_Model`'s driver step on the view. -/
theorem genStep_view (m : M) (h : Inv m) :
    Inv (genStep m) ∧ view (genStep m) = (RV64_Arch_Model.driverStep (view m).1 (view m).2).2 := by
  have hs := genStepF_spec m h
  unfold genStep
  revert hs
  cases genStepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | next pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨hi, hd.symm⟩
  | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨hi, hd.symm⟩

/-- At most `n` steps of `generated` on the record, as the driver loop runs them: stop when HTIF is done. The proofs'
form of `genLoop` (`genLoop_eq_runN`). -/
def genRunN : Nat → M → M × Fast_Engine.Stop × Nat
  | 0, m => (m, .fuel, 0)
  | n + 1, m => if m.k.hot.done then (m, .done, n + 1) else genRunN n (genStep m)

/-- **`n` steps of `generated` are `n` steps of `RV64_Arch_Model`'s driver loop on the view** (`archLoop`), and keep the
invariant. -/
theorem genRunN_view (n : Nat) (m : M) (h : Inv m) :
    Inv (genRunN n m).1 ∧ (view (genRunN n m).1, (genRunN n m).2) = archLoop n (view m) := by
  induction n generalizing m with
  | zero => exact ⟨h, rfl⟩
  | succ n ih =>
    obtain ⟨hinv, hst⟩ := genStep_view m h
    unfold genRunN archLoop LIFT.runByStep
    rw [done_view m h]
    split
    · exact ⟨h, rfl⟩
    · obtain ⟨h1, h2⟩ := ih (genStep m) hinv
      refine ⟨h1, ?_⟩
      rw [h2, hst]
      rfl

/-- **`generated`'s loop** (the state's fields as arguments) is `genRunN` on the record. -/
theorem genLoop_eq_runN (n : Nat) (m : M) :
    genLoop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n = genRunN n m := by
  induction n generalizing m with
  | zero => rfl
  | succ n ih =>
    unfold genLoop genRunN
    split
    · rfl
    · unfold genStep
      cases genStepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
      | next pc x pages minstret mcycle mtime mip minc cnt k =>
        exact ih ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
      | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        exact ih ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩

/-- `genRun` is `genRunN`. -/
theorem genRun_eq_runN (m : M) (n : Nat) : genRun m n = genRunN n m := genLoop_eq_runN n m

/-- **`generated`'s run is the driver loop on the view**: from a state with the invariant, `genRun m n` keeps it and
is `n` steps of `RV64_Arch_Model`'s driver loop on the view, with the same stop and the same steps left. -/
theorem genRun_view (m : M) (h : Inv m) (n : Nat) :
    Inv (genRun m n).1 ∧ (view (genRun m n).1, (genRun m n).2) = archLoop n (view m) := by
  rw [genRun_eq_runN]; exact genRunN_view n m h

/-- **The counting loop runs as the loop**: its state, stop and steps left are the loop's. -/
theorem genLoopStats_loop : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (slow : Nat),
    (fun r : M × Fast_Engine.Stop × Nat × Nat => (r.1, r.2.1, r.2.2.1))
        (genLoopStats pc x pages minstret mcycle mtime mip minc cnt k slow n) =
      genLoop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k, slow => by
    unfold genLoopStats genLoop
    split
    · rfl
    · cases genStepF pc x pages minstret mcycle mtime mip minc cnt k with
      | next pc x pages minstret mcycle mtime mip minc cnt k =>
        exact genLoopStats_loop n pc x pages minstret mcycle mtime mip minc cnt k slow
      | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        exact genLoopStats_loop n pc x pages minstret mcycle mtime mip minc cnt k (slow + 1)

/-- `genRunStats` runs as `genRun`. -/
theorem genRunStats_run (m : M) (n : Nat) :
    ((genRunStats m n).1, (genRunStats m n).2.1, (genRunStats m n).2.2.1) = genRun m n :=
  genLoopStats_loop n m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0

end LIFTRV64Sail.Generated_Engine
