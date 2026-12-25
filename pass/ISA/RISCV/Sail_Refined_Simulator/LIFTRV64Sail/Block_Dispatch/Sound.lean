/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the block dispatch runs as the cache dispatch, for any code with the contract

RV32's `Block_Dispatch/Sound.lean` at RV64. Kernel-only, gated in `LIFTRV64Sail/Audit.lean`. The proof is stated once
for every instruction code with the contract (`Instruction_Code/Contract.lean`).

**The fetch guard, hoisted to the fill: `FetchOK code c k`.** Every physical address with an entry in the cache
passes `Fast_Engine`'s fetch guard `ramOK h a 3`: the cache dispatch's step fills an entry only after that guard held
at the translated pc (`missC`), and a store or a drop only removes entries (`stepC_fok`). The empty cache has it.

**Translation within a page.** A hit of the software TLB keeps the page offset (`look` puts the virtual address's
low 12 bits under the entry's page base), and Bare mode is the identity, so: a translation that is not 0 has the
virtual address's offset (`xlF4_off`), and another virtual address in the same virtual page translates into the same
physical page, at its own offset (`xlF4_same_toNat`). So the next slot of a page is the translation of the next
virtual pc (`xlF4_add4`), and a jump within the virtual page lands in the same page array. Blocks translate with
`xlF4` (the 4 KiB table, no superpage), which reads no memory; where it gives an address, `stepC`'s `xlF` gives the
same one (`xlF_of_xlF4`).

**The counters at once: `adv`.** `adv k s C` is `s` updates of `Fast_Engine.fin` (`adv_succ`: one more step is one
more `fin`, `finC_eq`), with the clock's ticks counted by parity and `mip.MTI` set by the last tick (`mipT_mipT`: a
later tick overrides an earlier one).

**The mtime bound: `irq_adv`.** Every step `s` below `irqBudget` starts with `Fast_Engine`'s `noIrq` true:
interrupts off in Machine mode (`irqOff`); or no enabled interrupt pending and the timer's masked (a fast step
changes only `mip.MTI`); or, with MTIE on, `mtime` stays below `mtimecmp` (`(s + [cnt]) / 2` ticks, at most
`mtimecmp - mtime - 1`). The argument is about the guard's bits only; that the guard means no interrupt, Machine's
or a delegated Supervisor's, is `Fast_Arch_Proof.noIrq_dispatch`.

**One instruction in a block is the cache's arm** (`execI_res`): by the contract's `exec_result` both are `elim` of
the code's direct result, with the block's and the cache's ends of a step.

**The simulation, `execBlock = stepC^[i]`** (`execBlock_sim`): from a state whose counters are `adv k s C0`, a run
of blocks that retires `i` instructions is `i` steps of `Cache_Dispatch.loopC`, each a fast step of `stepC` (a hit,
with its guard true by `FetchOK`, the translation within a page and `irq_adv`), ending in the state the run of
blocks gives with the counters `adv k (s + i) C0`. `BlockOK` says the page array and slot the block reads are those
of a physical address `a` that, when it passes the fetch guard, is the translation of the block's virtual pc, so the
entry it runs is `stepC`'s.

**The run:** `loopB_eq` (by strong induction on the fuel: a run of blocks, then the cache's step as `loopC` takes
it), `run_eq_cache`: **`Block_Dispatch.run code m n = Cache_Dispatch.run code m n` for every state**, and with
`Cache_Dispatch.run_eq`, **`Block_Dispatch.run code m n = Step_Dispatch.run code m n` under `Fast_Arch_Proof.Inv`**
(`run_eq`); `runStats_run`.
-/
import LIFTRV64Sail.Block_Dispatch.Step
import LIFTRV64Sail.Cache_Dispatch.Sound

namespace LIFTRV64Sail.Block_Dispatch

open LIFT LIFTRV LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Instruction_Code
  LIFTRV64Sail.Cache_Dispatch LIFTRV64Sail.Fast_Arch_Proof LIFTRV32Sail.Fast_Arch_Proof

variable {code : CodeKnob}

/-! ## The fetch guard: every entry is at a physical address that passes `ramOK` -/

/-- **`FetchOK code c k`: every entry of the cache is at a physical address that passes `Fast_Engine`'s fetch
guard** (in RAM, 4-aligned, outside HTIF, for `k`). -/
def FetchOK (code : CodeKnob) (c : DC code) (k : K) : Prop :=
  ∀ a : UInt32, a.toNat % 4 = 0 → cget code c a ≠ unknownOf code → ramOK k.hot a.toUInt64 3 = true

theorem fetchOK_empty (k : K) : FetchOK code #[] k := fun a _ h => absurd (cget_empty a) h

theorem fetchOK_cset {c : DC code} {k : K} {a : UInt32} (d : DecodedOf code) (hc : FetchOK code c k)
    (hr : ramOK k.hot a.toUInt64 3 = true) : FetchOK code (cset code c a d) k := by
  intro b hb hs
  rcases cget_cset c a d b with h | h | ⟨e1, e2, _⟩
  · exact absurd h hs
  · rw [h] at hs; exact hc b hb hs
  · have hw := word_of_key e1 e2
    have ha : a.toNat % 4 = 0 := by
      have := and3_mod4_64 _ (align_of_ramOK hr)
      rwa [UInt32.toNat_toUInt64] at this
    have : b = a := UInt32.toNat_inj.mp (by omega)
    rw [this]; exact hr

theorem fetchOK_cclear {c : DC code} {k : K} (a : UInt32) (hc : FetchOK code c k) : FetchOK code (cclear code c a) k := by
  intro b hb hs
  rw [cget_cclear] at hs
  split at hs
  · exact absurd rfl hs
  · exact hc b hb hs

theorem fetchOK_cinval (hcon : Contract code) {c : DC code} {k : K} (ea : UInt64) (hc : FetchOK code c k) :
    FetchOK code (cinval code c ea) k := by
  intro b hb hs
  rw [cget_cinval hcon] at hs
  split at hs
  · exact absurd rfl hs
  · exact hc b hb hs

/-- After a fast step, the cache has `FetchOK` (after a slow step the loop drops it). -/
def fokR (k : K) : RC code → Prop
  | .next _ _ _ c _ _ _ _ _ _ => FetchOK code c k
  | .slow _ => True

theorem fok_finC (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (minstret mcycle mtime mip : UInt64)
    (cnt : Bool) (k : K) :
    fokR k (finC code pc x pages c minstret mcycle mtime mip cnt k) = FetchOK code c k := by
  cases cnt <;> rfl

theorem fok_slow (k : K) (r : R) : fokR k (RC.slow r : RC code) = True := rfl

/-- The cache's ends of a step keep `FetchOK`: a store only drops entries. -/
theorem fok_elim (hcon : Contract code) (r : ExecResult) (pc : UInt64) (x : Regs) (pages : Pages)
    (c : DC code) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (miss : Unit → RC code)
    (hc : FetchOK code c k) (hm : r = .miss → fokR k (miss ())) :
    fokR k (r.elim (fun _ => finC code (pc + 4) x pages c minstret mcycle mtime mip cnt k)
        (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (fun t => finC code t x pages c minstret mcycle mtime mip cnt k)
        (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
        (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)) miss) := by
  cases r <;> simp only [ExecResult.elim, fok_finC]
  · exact hc
  · exact hc
  · exact hc
  · exact hc
  · exact fetchOK_cinval hcon _ hc
  · exact True.intro
  · exact hm rfl

theorem missC_fok (hcon : Contract code) (pc : UInt64) (a : UInt32) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (hc : FetchOK code c k)
    (hr : ramOK k.hot a.toUInt64 3 = true) :
    fokR k (missC code pc a x pages c minstret mcycle mtime mip minc cnt k) := by
  unfold missC
  rw [hcon.exec_result]
  exact fok_elim hcon _ _ _ _ _ _ _ _ _ _ _ _ _ (fetchOK_cset _ hc hr) fun _ => trivial

/-- **Every fast step of the cache dispatch keeps `FetchOK`**: a miss fills its physical pc after the fetch guard
held there; a store only drops entries. -/
theorem stepC_fok (hcon : Contract code) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (hc : FetchOK code c k) :
    fokR k (stepC code pc x pages c minstret mcycle mtime mip minc cnt k) := by
  unfold stepC
  dsimp only
  split
  · split
    · rename_i hr
      have hr' : ramOK k.hot (xlF k.hot pages pc).toUInt32.toUInt64 3 = true := by
        rw [toUInt64_toUInt32_of_ramOK hr]; exact hr
      rw [hcon.exec_result]
      exact fok_elim hcon _ _ _ _ _ _ _ _ _ _ _ _ _ hc fun _ => missC_fok hcon _ _ _ _ _ _ _ _ _ _ _ _ hc hr'
    · trivial
  · trivial

/-! ## Translation within a page -/

/-- The low 12 bits of a 64-bit mask. -/
theorem lowF_bit (i : Nat) (hi : i < 64) : (0xFFF : UInt64).toBitVec.getLsbD i = decide (i < 12) := by
  have t : ∀ i < 64, (0xFFF : UInt64).toBitVec.getLsbD i = decide (i < 12) := by decide
  exact t i hi

/-- A page base or-ed with an offset, masked to the page again, is the page base. -/
theorem mask_or_low (u v : UInt64) :
    ((u &&& 0xFFFFFFFFFFFFF000) ||| (v &&& 0xFFF)) &&& 0xFFFFFFFFFFFFF000 = u &&& 0xFFFFFFFFFFFFF000 := by
  apply UInt64.toBitVec_inj.mp
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [UInt64.toBitVec_and, UInt64.toBitVec_or, BitVec.getLsbD_and, BitVec.getLsbD_or, maskF_bit i hi,
    lowF_bit i hi]
  by_cases h12 : 12 ≤ i <;> simp [h12] <;> omega

/-- An address is its page base or-ed with its offset. -/
theorem page_or_low (u : UInt64) : u = (u &&& 0xFFFFFFFFFFFFF000) ||| (u &&& 0xFFF) := by
  apply UInt64.toBitVec_inj.mp
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [UInt64.toBitVec_and, UInt64.toBitVec_or, BitVec.getLsbD_and, BitVec.getLsbD_or, maskF_bit i hi,
    lowF_bit i hi]
  by_cases h12 : 12 ≤ i <;> simp [h12] <;> omega

/-- The page base of `x` and an offset, as a number. -/
theorem or_low_toNat (u v : UInt64) :
    ((u &&& 0xFFFFFFFFFFFFF000) ||| (v &&& 0xFFF)).toNat = (u &&& 0xFFFFFFFFFFFFF000).toNat + v.toNat % 4096 := by
  rw [UInt64.toNat_or, low_toNat, or_low _ _ (mask_mod u) (Nat.mod_lt _ (by decide))]

/-- A page base as a number: the address less its offset. -/
theorem mask_toNat (u : UInt64) : (u &&& 0xFFFFFFFFFFFFF000).toNat = u.toNat / 4096 * 4096 := by
  have h := congrArg UInt64.toNat (page_or_low u)
  rw [or_low_toNat] at h
  have := mask_mod u
  omega

theorem shr12_toNat (u : UInt64) : (u >>> 12).toNat = u.toNat / 4096 := by
  rw [UInt64.toNat_shiftRight, show (12 : UInt64).toNat % 64 = 12 from rfl, Nat.shiftRight_eq_div_pow]

/-- Two addresses in the same page have the same page base. -/
theorem mask_eq_of_shr {t va : UInt64} (hpg : t >>> 12 = va >>> 12) :
    t &&& 0xFFFFFFFFFFFFF000 = va &&& 0xFFFFFFFFFFFFF000 := by
  have e := congrArg UInt64.toNat hpg
  rw [shr12_toNat, shr12_toNat] at e
  apply UInt64.toNat_inj.mp
  rw [mask_toNat, mask_toNat, e]

/-- **A lookup of another address in the same page**: the hit's page base, at that address's offset. -/
theorem look4_same (tags pas : Vector UInt64 64) (bit va t : UInt64) (hpg : t >>> 12 = va >>> 12)
    (hne : look4 tags pas bit va ≠ 0) :
    look4 tags pas bit t = (look4 tags pas bit va &&& 0xFFFFFFFFFFFFF000) ||| (t &&& 0xFFF) := by
  unfold look4 at hne ⊢
  have hs : slot t = slot va := by unfold slot; rw [hpg]
  simp only [hs, hpg]
  split
  · split
    · exact congrArg (· ||| (t &&& 0xFFF)) (mask_or_low _ _).symm
    · exact absurd (by simp_all) hne
  · exact absurd (by simp_all) hne

/-- **A fetch's translation of another address in the same virtual page**: the same physical page, at that address's
offset (Bare: the address itself; Sv39: a hit of the same slot). -/
theorem xlF4_same (hh : Hot) (va t : UInt64) (hpg : t >>> 12 = va >>> 12) (hne : xlF4 hh va ≠ 0) :
    xlF4 hh t = (xlF4 hh va &&& 0xFFFFFFFFFFFFF000) ||| (t &&& 0xFFF) := by
  unfold xlF4 at hne ⊢
  split
  · rw [mask_eq_of_shr hpg.symm]
    exact page_or_low t
  · rename_i hb
    simp only [hb, Bool.false_eq_true, ite_false] at hne
    exact look4_same _ _ 1 va t hpg hne

/-- **A translation that is not 0 keeps the page offset.** -/
theorem xlF4_off (hh : Hot) (va : UInt64) (hne : xlF4 hh va ≠ 0) : (xlF4 hh va).toNat % 4096 = va.toNat % 4096 := by
  have h := congrArg UInt64.toNat (xlF4_same hh va va rfl hne)
  rw [or_low_toNat] at h
  have := mask_mod (xlF4 hh va)
  omega

/-- The translation of an address in the same virtual page, as a number. -/
theorem xlF4_same_toNat (hh : Hot) (va t : UInt64) (hpg : t >>> 12 = va >>> 12) (hne : xlF4 hh va ≠ 0) :
    (xlF4 hh t).toNat = (xlF4 hh va).toNat / 4096 * 4096 + t.toNat % 4096 := by
  rw [xlF4_same hh va t hpg hne, or_low_toNat, mask_toNat]

theorem shr12_eq {u v : UInt64} (h : u.toNat / 4096 = v.toNat / 4096) : u >>> 12 = v >>> 12 :=
  UInt64.toNat_inj.mp (by rw [shr12_toNat, shr12_toNat, h])

theorem add4_toNat (pc : UInt64) (h : pc.toNat % 4096 + 4 < 4096) : (pc + 4).toNat = pc.toNat + 4 := by
  have hl := pc.toNat_lt
  rw [UInt64.toNat_add, show (4 : UInt64).toNat = 4 from rfl]
  exact Nat.mod_eq_of_lt (by omega)

/-- **The next virtual pc in the page translates to the next physical address.** -/
theorem xlF4_add4 (hh : Hot) (pc : UInt64) (hne : xlF4 hh pc ≠ 0) (h : pc.toNat % 4096 + 4 < 4096) :
    (xlF4 hh (pc + 4)).toNat = (xlF4 hh pc).toNat + 4 := by
  have h4 := add4_toNat pc h
  rw [xlF4_same_toNat hh pc (pc + 4) (shr12_eq (by omega)) hne, h4]
  have := xlF4_off hh pc hne
  omega

/-- A 4-aligned address has a 4-aligned translation. -/
theorem xlF4_mod4 (hh : Hot) (t : UInt64) (ht : t.toNat % 4 = 0) : (xlF4 hh t).toNat % 4 = 0 := by
  by_cases h0 : xlF4 hh t = 0
  · rw [h0]; rfl
  · have := xlF4_off hh t h0
    omega

/-! ## The counters at once -/

/-- `Fast_Engine.fin`'s update of the counters (`minc` is `mincB`). -/
def finCtr (k : K) (C : Ctr) : Ctr :=
  let minstret := if k.hot.mincB then C.minstret + 1 else C.minstret
  if C.cnt then
    let mcycle := if k.hot.mcycB then C.mcycle + 1 else C.mcycle
    let mtime := C.mtime + 1
    ⟨minstret, mcycle, mtime, mipT k C.mip mtime, k.hot.mincB, false⟩
  else ⟨minstret, C.mcycle, C.mtime, C.mip, k.hot.mincB, true⟩

/-- The cache dispatch's end of a fast step is `finCtr` on the counters. -/
theorem finC_eq (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (C : Ctr) (k : K) :
    finC code pc x pages c C.minstret C.mcycle C.mtime C.mip C.cnt k =
      .next pc x pages c (finCtr k C).minstret (finCtr k C).mcycle (finCtr k C).mtime (finCtr k C).mip
        (finCtr k C).minc (finCtr k C).cnt := by
  rcases C with ⟨a, b, t, m, i, n⟩
  cases n <;> rfl

theorem or80_and (a : UInt64) : (a ||| 0x80) &&& 0xFFFFFFFFFFFFFF7F = a &&& 0xFFFFFFFFFFFFFF7F := by
  apply UInt64.toBitVec_inj.mp
  simp only [UInt64.toBitVec_or, UInt64.toBitVec_and, BitVec.and_or_distrib_right]
  have : (0x80 : UInt64).toBitVec &&& (0xFFFFFFFFFFFFFF7F : UInt64).toBitVec = 0#64 := by decide
  rw [this, BitVec.or_zero]

theorem and7f_or (a : UInt64) : (a &&& 0xFFFFFFFFFFFFFF7F) ||| 0x80 = a ||| 0x80 := by
  apply UInt64.toBitVec_inj.mp
  simp only [UInt64.toBitVec_or, UInt64.toBitVec_and]
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [BitVec.getLsbD_or, BitVec.getLsbD_and]
  have : (0xFFFFFFFFFFFFFF7F : UInt64).toBitVec.getLsbD i = !((0x80 : UInt64).toBitVec.getLsbD i) := by
    revert i; decide
  rw [this]; cases a.toBitVec.getLsbD i <;> cases (0x80 : UInt64).toBitVec.getLsbD i <;> rfl

/-- **A later tick overrides an earlier one** (each sets `mip.MTI` from scratch). -/
theorem mipT_mipT (k : K) (mip a b : UInt64) : mipT k (mipT k mip a) b = mipT k mip b := by
  unfold mipT
  by_cases ha : k.hot.mtimecmp ≤ a <;> by_cases hb : k.hot.mtimecmp ≤ b <;>
    simp only [ha, hb, ite_true, ite_false, UInt64.or_assoc, UInt64.or_self, UInt64.and_assoc,
      UInt64.and_self, or80_and, and7f_or]

theorem adv_zero (k : K) (C : Ctr) : adv k 0 C = C := by simp [adv]

/-- The ticks of `s + 1` steps: those of `s` steps, and one more when step `s` starts with `cnt`. -/
theorem ticks_succ (s : Nat) (cn : Bool) :
    (s + 1 + (if cn then 1 else 0)) / 2 =
      (s + (if cn then 1 else 0)) / 2 + (if (if s % 2 = 0 then cn else !cn) then 1 else 0) := by
  cases cn <;> by_cases h : s % 2 = 0 <;> simp [h] <;> omega

theorem ofNat_succ (a : UInt64) (s : Nat) : a + UInt64.ofNat (s + 1) = a + UInt64.ofNat s + 1 := by
  rw [UInt64.ofNat_add, UInt64.add_assoc]; rfl

/-- **One more step is one more `Fast_Engine.fin`**: `adv k s C` is `s` updates of `fin` at once. -/
theorem adv_succ (k : K) (s : Nat) (C : Ctr) : finCtr k (adv k s C) = adv k (s + 1) C := by
  rcases C with ⟨mi, mc, mt, mp, mn, cn⟩
  have ht := ticks_succ s cn
  by_cases hs : s = 0
  · subst hs
    cases cn <;> simp [finCtr, adv, mipT, UInt64.add_zero] <;> rfl
  · have hs1 : s + 1 ≠ 0 := Nat.succ_ne_zero s
    have hc1 : (if (s + 1) % 2 = 0 then cn else !cn) = !(if s % 2 = 0 then cn else !cn) := by
      by_cases h : s % 2 = 0
      · have : ¬ (s + 1) % 2 = 0 := by omega
        simp [h, this]
      · have : (s + 1) % 2 = 0 := by omega
        simp [h, this]
    simp only [adv, hs, hs1, ite_false, finCtr]
    rw [hc1, ht]
    generalize (if s % 2 = 0 then cn else !cn) = cs
    generalize (s + if cn = true then 1 else 0) / 2 = t
    generalize k.hot.mincB = m4
    generalize k.hot.mcycB = m1
    have hmi : mi + UInt64.ofNat s + 1 = mi + UInt64.ofNat (s + 1) := (ofNat_succ mi s).symm
    have hmc : mc + UInt64.ofNat t + 1 = mc + UInt64.ofNat (t + 1) := (ofNat_succ mc t).symm
    have hmt : mt + UInt64.ofNat t + 1 = mt + UInt64.ofNat (t + 1) := (ofNat_succ mt t).symm
    have hmip : ∀ a, mipT k (if t = 0 then mp else mipT k mp (mt + UInt64.ofNat t)) a = mipT k mp a := by
      intro a
      split
      · rfl
      · exact mipT_mipT _ _ _ _
    cases cs
    · cases m4 <;> cases m1 <;> simp [hmi]
    · cases m4 <;> cases m1 <;> simp [hmi, hmc, hmt, hmip]

/-! ## The mtime bound -/

theorem and_mie_or80 {mip mie : UInt64} (h0 : mip &&& mie = 0) (h7 : mie &&& 0x80 = 0) :
    (mip ||| 0x80) &&& mie = 0 := by
  apply UInt64.toBitVec_inj.mp
  have e0 := congrArg UInt64.toBitVec h0
  have e7 := congrArg UInt64.toBitVec h7
  simp only [UInt64.toBitVec_or, UInt64.toBitVec_and] at e0 e7 ⊢
  rw [BitVec.and_or_distrib_right, e0, BitVec.and_comm (0x80 : UInt64).toBitVec, e7]
  decide

theorem and_mie_and7f {mip mie : UInt64} (h0 : mip &&& mie = 0) : (mip &&& 0xFFFFFFFFFFFFFF7F) &&& mie = 0 := by
  rw [UInt64.and_assoc, UInt64.and_comm 0xFFFFFFFFFFFFFF7F, ← UInt64.and_assoc, h0, UInt64.zero_and]

theorem mipT_and_mie {k : K} {mip t : UInt64} (h0 : mip &&& k.hot.mie = 0) (h7 : k.hot.mie &&& 0x80 = 0) :
    mipT k mip t &&& k.hot.mie = 0 := by
  unfold mipT
  split
  · exact and_mie_or80 h0 h7
  · exact and_mie_and7f h0

/-- **The mtime bound**: every step a run of blocks takes, below `irqBudget`, starts with `Fast_Engine`'s `noIrq`
true. Interrupts off in Machine mode: `noIrq` holds whatever `mip` is. Else no enabled interrupt is pending, a fast
step changes only `mip.MTI`, and either the timer's interrupt is masked, or step `s` starts after
`(s + [cnt]) / 2 ≤ mtimecmp - mtime - 1` ticks, so `mip.MTI` stays clear. -/
theorem irq_adv (k : K) (C : Ctr) (s : Nat) (h : s < (irqBudget C.mip C.mtime k).toNat) :
    noIrq (adv k s C).mip k.hot = true := by
  unfold irqBudget at h
  dsimp only at h
  unfold noIrq
  by_cases hm : k.hot.irqOff = true
  · simp [hm]
  · simp only [hm, Bool.false_eq_true, ite_false] at h
    apply Bool.or_eq_true_iff.mpr
    left
    apply beq_iff_eq.mpr
    split at h
    · simp at h
    · rename_i hp
      have h0 : C.mip &&& k.hot.mie = 0 := by simpa using hp
      split at h
      · rename_i h7'
        have h7 : k.hot.mie &&& 0x80 = 0 := by simpa using h7'
        unfold adv
        split
        · exact h0
        · simp only
          by_cases ht0 : (s + if C.cnt = true then 1 else 0) / 2 = 0
          · simp only [ht0, ↓reduceIte]; exact h0
          · simp only [ht0, ↓reduceIte]; exact mipT_and_mie h0 h7
      · split at h
        · rename_i hlt
          unfold adv
          split
          · exact h0
          · simp only
            by_cases ht0 : (s + if C.cnt = true then 1 else 0) / 2 = 0
            · simp only [ht0, ↓reduceIte]; exact h0
            · simp only [ht0, ↓reduceIte]
              unfold mipT
              rw [ite_eq_right_iff.mpr (fun hle => absurd hle ?_)]
              · exact and_mie_and7f h0
              · have hl := UInt64.lt_iff_toNat_lt.mp hlt
                have hd1 : (k.hot.mtimecmp - C.mtime).toNat = k.hot.mtimecmp.toNat - C.mtime.toNat :=
                  UInt64.toNat_sub_of_le _ _ (UInt64.le_iff_toNat_le.mpr (by omega))
                have h1 : (1 : UInt64).toNat = 1 := rfl
                have hd : (k.hot.mtimecmp - C.mtime - 1).toNat = k.hot.mtimecmp.toNat - C.mtime.toNat - 1 := by
                  rw [UInt64.toNat_sub_of_le _ _ (UInt64.le_iff_toNat_le.mpr (by rw [hd1, h1]; omega)), hd1, h1]
                have h2 : (0x20000000 : UInt64).toNat = 0x20000000 := rfl
                have h3 : cap.toNat = 0x40000000 := rfl
                have hs : (s + if C.cnt = true then 1 else 0) / 2 ≤ k.hot.mtimecmp.toNat - C.mtime.toNat - 1 := by
                  split at h
                  · rename_i hsm
                    have hsm' := UInt64.lt_iff_toNat_lt.mp hsm
                    rw [hd, h2] at hsm'
                    rw [UInt64.toNat_add, hd] at h
                    split <;> omega
                  · rename_i hsm
                    have hsm' := UInt64.le_iff_toNat_le.mp (UInt64.not_lt.mp hsm)
                    rw [hd, h2] at hsm'
                    rw [h3] at h
                    split <;> omega
                intro hle
                have hle' := UInt64.le_iff_toNat_le.mp hle
                rw [UInt64.toNat_add, UInt64.toNat_ofNat'] at hle'
                have hmt := C.mtime.toNat_lt
                have hk := k.hot.mtimecmp.toNat_lt
                omega
        · simp at h

theorem budget_le_irq (n : Nat) (mip mtime : UInt64) (k : K) :
    (budget n mip mtime k).toNat ≤ (irqBudget mip mtime k).toNat := by
  unfold budget
  simp only
  generalize (if n < 0x40000000 then UInt64.ofNat n else cap) = f
  by_cases hq : f ≤ irqBudget mip mtime k
  · simp only [hq, ↓reduceIte]; exact UInt64.le_iff_toNat_le.mp hq
  · simp only [hq, ↓reduceIte]; exact Nat.le_refl _

theorem budget_le (n : Nat) (mip mtime : UInt64) (k : K) : (budget n mip mtime k).toNat ≤ n := by
  unfold budget
  simp only
  have hf : (if n < 0x40000000 then UInt64.ofNat n else cap).toNat ≤ n := by
    by_cases hn : n < 0x40000000
    · simp only [hn, ↓reduceIte]; rw [UInt64.toNat_ofNat']; exact Nat.mod_le _ _
    · simp only [hn, ↓reduceIte]
      have : cap.toNat = 0x40000000 := rfl
      omega
  generalize (if n < 0x40000000 then UInt64.ofNat n else cap) = f at hf
  by_cases hq : f ≤ irqBudget mip mtime k
  · simp only [hq, ↓reduceIte]; exact hf
  · simp only [hq, ↓reduceIte]
    have := UInt64.lt_iff_toNat_lt.mp (UInt64.not_le.mp hq)
    omega

/-! ## One instruction in a block is the cache's arm -/

/-- The step of the cache dispatch an instruction's result in a block stands for: `cont` is `finC (pc + 4)`, `jump t`
is `finC t`, `exit` is `finC` with its state, `slow` the slow path. -/
def BI.res (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K) : BI code → RC code
  | .cont x' pages' => finC code (pc + 4) x' pages' c minstret mcycle mtime mip cnt k
  | .jump t x' => finC code t x' pages c minstret mcycle mtime mip cnt k
  | .exit pc' x' pages' c' => finC code pc' x' pages' c' minstret mcycle mtime mip cnt k
  | .slow => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)

theorem storeEnd_res (pc : UInt64) (x : Regs) (pages pages' : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (ea : UInt64) :
    (storeEnd code c (pc + 4) x pages' ea).res pc x pages c minstret mcycle mtime mip minc cnt k =
      finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k := by
  unfold storeEnd cinval
  dsimp only
  split <;> rfl

/-- **An instruction in a block is the cache's arm**: for an instruction the code knows, the cache dispatch's arm
(`execOf` with `stepC`'s ends of a step) is the step `execI`'s result stands for. -/
theorem execI_res (hcon : Contract code) (d : DecodedOf code) (pc : UInt64) (x : Regs) (pages : Pages)
    (c : DC code) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (miss : Unit → RC code)
    (hd : d ≠ unknownOf code) :
    execOf code d pc x pages k
        (fun _ => finC code (pc + 4) x pages c minstret mcycle mtime mip cnt k)
        (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (fun t => finC code t x pages c minstret mcycle mtime mip cnt k)
        (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
        (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)) miss =
      (execI code d pc x pages c k).res pc x pages c minstret mcycle mtime mip minc cnt k := by
  unfold execI
  rw [hcon.exec_result, hcon.exec_result]
  have hm : resultOf code d pc x pages k ≠ .miss := fun h => hd ((hcon.result_miss _ _ _ _ _).mp h)
  generalize resultOf code d pc x pages k = r at hm
  cases r <;> simp only [ExecResult.elim, BI.res] <;>
    first | rfl | exact (storeEnd_res ..).symm | exact absurd rfl hm

/-- The unknown instruction ends a block (`miss` is `slow` in a block). -/
theorem execI_unknown (hcon : Contract code) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (k : K) :
    execI code (unknownOf code) pc x pages c k = .slow := by
  unfold execI
  rw [hcon.exec_result, (hcon.result_miss _ _ _ _ _).mpr rfl]
  rfl

/-! ## The block reads the entry of its pc's translation -/

/-- **`BlockOK k c p e j pc`**: the virtual pc is 4-aligned, the end `e` is within a page, and while `j < e`, `j` is
the slot and `p` the page's array of a 4-aligned physical address `a` that, when it passes the fetch guard, is the
pc's translation for a fetch; so the entry the block reads is `cget code c a`, `stepC`'s entry. -/
def BlockOK (code : CodeKnob) (k : K) (c : DC code) (p : Array (DecodedOf code)) (e j : USize) (pc : UInt64) : Prop :=
  pc.toNat % 4 = 0 ∧ e.toNat ≤ 1024 ∧
    (j.toNat < e.toNat → ∃ a : UInt32, a.toNat % 4 = 0 ∧ slotIdx a = j ∧ pageOf code c (pageIdx a) = p ∧
      (ramOK k.hot a.toUInt64 3 = true → xlF4 k.hot pc = a.toUInt64))

theorem slot_of_slotIdx {a : UInt32} {j : USize} (h : slotIdx a = j) : j.toNat = a.toNat / 4 % 1024 := by
  rw [← h, slotIdx_toNat]

theorem pageIdx_eq_of {a b : UInt32} (h : a.toNat / 4096 = b.toNat / 4096) : pageIdx a = pageIdx b :=
  USize.toNat_inj.mp (by rw [pageIdx_toNat, pageIdx_toNat, h])

/-- The next slot of the page: `a + 4` at `pc + 4`, its translation (`xlF4_add4`). -/
theorem blockOK_cont {k : K} {c : DC code} {p : Array (DecodedOf code)} {e j : USize} {pc : UInt64} {a : UInt32}
    (hpc : pc.toNat % 4 = 0) (he : e.toNat ≤ 1024) (h : j < e) (ha4 : a.toNat % 4 = 0) (hs : slotIdx a = j)
    (hp : pageOf code c (pageIdx a) = p) (hx : xlF4 k.hot pc = a.toUInt64) (hr : ramOK k.hot a.toUInt64 3 = true) :
    BlockOK code k c p e (j + 1) (pc + 4) := by
  have hjn := USize.lt_iff_toNat_lt.mp h
  have hsz : 2 ^ 32 ≤ 2 ^ System.Platform.numBits := USize.le_size
  have hj1 : (j + 1).toNat = j.toNat + 1 := by
    rw [USize.toNat_add, USize.toNat_one]; apply Nat.mod_eq_of_lt; omega
  have hjs := slot_of_slotIdx hs
  have ha := a.toNat_lt
  have hpcl := pc.toNat_lt
  refine ⟨?_, he, fun h2 => ?_⟩
  · rw [UInt64.toNat_add, show (4 : UInt64).toNat = 4 from rfl]; omega
  · rw [hj1] at h2
    -- the physical address and the pc have the same offset, below the page's last slot
    have hne : xlF4 k.hot pc ≠ 0 := by rw [hx]; exact ramOK_ne _ _ _ hr
    have hoff := xlF4_off k.hot pc hne
    rw [hx, UInt32.toNat_toUInt64] at hoff
    have ha4' : (a + 4).toNat = a.toNat + 4 := by
      rw [UInt32.toNat_add, show (4 : UInt32).toNat = 4 from rfl]; exact Nat.mod_eq_of_lt (by omega)
    refine ⟨a + 4, by omega, USize.toNat_inj.mp (by rw [slotIdx_toNat, ha4', hj1]; omega), ?_, fun _ => ?_⟩
    · rw [pageIdx_eq_of (show (a + 4).toNat / 4096 = a.toNat / 4096 by omega), hp]
    · apply UInt64.toNat_inj.mp
      rw [xlF4_add4 k.hot pc hne (by omega), hx, UInt32.toNat_toUInt64, UInt32.toNat_toUInt64, ha4']

/-- A jump within the virtual page: the same page array, at the target's slot. -/
theorem blockOK_same {k : K} {c : DC code} {p : Array (DecodedOf code)} {e : USize} {pc t : UInt64} {a : UInt32}
    (he : e.toNat ≤ 1024) (ht : t &&& 3 = 0) (hpg : t >>> 12 = pc >>> 12) (hp : pageOf code c (pageIdx a) = p)
    (hx : xlF4 k.hot pc = a.toUInt64) (hr : ramOK k.hot a.toUInt64 3 = true) :
    BlockOK code k c p e (slotIdx t.toUInt32) t := by
  have ht4 := and3_mod4_64 t ht
  have ha := a.toNat_lt
  have hne : xlF4 k.hot pc ≠ 0 := by rw [hx]; exact ramOK_ne _ _ _ hr
  have hxt := xlF4_same_toNat k.hot pc t hpg hne
  rw [hx, UInt32.toNat_toUInt64] at hxt
  have hb : a.toNat / 4096 * 4096 + t.toNat % 4096 < 2 ^ 32 := by omega
  refine ⟨ht4, he, fun _ => ⟨UInt32.ofNat (a.toNat / 4096 * 4096 + t.toNat % 4096), ?_, ?_, ?_, fun _ => ?_⟩⟩
  · rw [UInt32.toNat_ofNat_of_lt' hb]; omega
  · apply USize.toNat_inj.mp
    rw [slotIdx_toNat, slotIdx_toNat, UInt32.toNat_ofNat_of_lt' hb, UInt64.toNat_toUInt32]
    omega
  · rw [pageIdx_eq_of (show (UInt32.ofNat (a.toNat / 4096 * 4096 + t.toNat % 4096)).toNat / 4096 = a.toNat / 4096 by
      rw [UInt32.toNat_ofNat_of_lt' hb]; omega), hp]
  · apply UInt64.toNat_inj.mp
    rw [hxt, UInt32.toNat_toUInt64, UInt32.toNat_ofNat_of_lt' hb]

/-- A block entered at `t` through its translation `xlF4 h t`, below 2^32, whose page has an array. -/
theorem blockOK_page {k : K} {c : DC code} {t : UInt64} (ht : t &&& 3 = 0) (hlt : xlF4 k.hot t < 0x100000000)
    (hi : pageIdx (xlF4 k.hot t).toUInt32 < c.usize) :
    BlockOK code k c (c.uget (pageIdx (xlF4 k.hot t).toUInt32) (ar_lt hi))
      (pageEnd (c.uget (pageIdx (xlF4 k.hot t).toUInt32) (ar_lt hi))) (slotIdx (xlF4 k.hot t).toUInt32) t := by
  have ht4 := and3_mod4_64 t ht
  have hl : (xlF4 k.hot t).toNat < 2 ^ 32 := UInt64.lt_iff_toNat_lt.mp hlt
  have h32 : (xlF4 k.hot t).toUInt32.toNat = (xlF4 k.hot t).toNat := by
    rw [UInt64.toNat_toUInt32]; exact Nat.mod_eq_of_lt hl
  refine ⟨ht4, ?_, fun _ => ⟨(xlF4 k.hot t).toUInt32, ?_, rfl, ?_, fun _ => ?_⟩⟩
  · have h1024 : (1024 : USize).toNat = 1024 := USize.toNat_ofNat_of_lt (Nat.lt_of_lt_of_le (by decide) USize.le_size)
    unfold pageEnd
    split
    · have := USize.le_iff_toNat_le.mp ‹_›
      omega
    · omega
  · rw [h32]; exact xlF4_mod4 k.hot t ht4
  · unfold pageOf
    simp only [hi, ↓reduceDIte]
  · apply UInt64.toNat_inj.mp
    rw [UInt32.toNat_toUInt64, h32]

/-! ## The simulation: a run of blocks is that many steps of the cache dispatch -/

/-- `Cache_Dispatch.loopC` from the counters `C`. -/
abbrev loopCC (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (C : Ctr) (k : K) (n : Nat) :
    M × Fast_Engine.Stop × Nat :=
  loopC code pc x pages c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k n

/-- `Cache_Dispatch.stepC` from the counters `C`. -/
abbrev stepCC (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (C : Ctr) (k : K) : RC code :=
  stepC code pc x pages c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k

/-- A fast step of the cache dispatch that ends in `finC` is one turn of `loopC`, the counters by `finCtr`. -/
theorem loopC_fin {pc : UInt64} {x : Regs} {pages : Pages} {c : DC code} {C : Ctr} {k : K}
    {pc' : UInt64} {x' : Regs} {pages' : Pages} {c' : DC code} (n : Nat)
    (h : stepCC code pc x pages c C k = finC code pc' x' pages' c' C.minstret C.mcycle C.mtime C.mip C.cnt k) :
    loopCC code pc x pages c C k (n + 1) = loopCC code pc' x' pages' c' (finCtr k C) k n := by
  simp only [loopCC, stepCC] at h ⊢
  rw [loopC, h, finC_eq]

theorem and3_of_mod4 {pc : UInt64} (h : pc.toNat % 4 = 0) : pc &&& 3 = 0 := by
  apply UInt64.toNat_inj.mp
  rw [UInt64.toNat_and, show (3 : UInt64).toNat = 2 ^ 2 - 1 from rfl, Nat.and_two_pow_sub_one_eq_mod]
  simpa using h

/-- **A hit with the guard true**: at a 4-aligned virtual pc whose entry, at a physical address `a` that is the pc's
translation when it passes the fetch guard, is `d` (a known instruction), with `noIrq` true, the cache dispatch's
step is the step `execI d`'s result stands for (`FetchOK` gives `ramOK`, so `a` is the translation). -/
theorem stepC_hit (hcon : Contract code) {pc : UInt64} {x : Regs} {pages : Pages} {c : DC code} {C : Ctr} {k : K}
    {d : DecodedOf code} {a : UInt32}
    (hc : FetchOK code c k) (hpc : pc.toNat % 4 = 0) (ha : a.toNat % 4 = 0) (hd : cget code c a = d)
    (hs : d ≠ unknownOf code) (hx : ramOK k.hot a.toUInt64 3 = true → xlF4 k.hot pc = a.toUInt64)
    (hi : noIrq C.mip k.hot = true) :
    stepCC code pc x pages c C k =
      (execI code d pc x pages c k).res pc x pages c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k := by
  have hr : ramOK k.hot a.toUInt64 3 = true := hc a ha (by rw [hd]; exact hs)
  have hxa := hx hr
  have hxa' : xlF k.hot pages pc = a.toUInt64 := by
    rw [xlF_of_xlF4 k.hot pages pc (by rw [hxa]; exact ramOK_ne _ _ _ hr), hxa]
  have hal := and3_of_mod4 hpc
  simp only [stepCC, stepC, hi, hal, hxa', hr, Bool.true_and, beq_self_eq_true, ↓reduceIte,
    UInt32.toUInt32_toUInt64, hd]
  exact execI_res hcon d _ _ _ _ _ _ _ _ _ _ _ _ hs

/-- The simulation's conclusion for a run of blocks from the budget `b`, the counters `adv k s C0` and `N` steps of
fuel, that ends in `r` having retired `i = b - r.b` instructions: the budget only went down, the cache keeps
`FetchOK`, and `loopC` from the start is `loopC` from `r`, with the counters of `s + i` steps and `i` steps less
fuel. -/
def SimR (code : CodeKnob) (k : K) (C0 : Ctr) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (b : UInt64)
    (s N : Nat) (r : SR code) : Prop :=
  r.b ≤ b ∧ FetchOK code r.c k ∧
    loopCC code pc x pages c (adv k s C0) k N =
      loopCC code r.pc r.x r.pages r.c (adv k (s + (b - r.b).toNat) C0) k (N - (b - r.b).toNat)

theorem simR_stay (k : K) (C0 : Ctr) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (b : UInt64)
    (s N : Nat) (hc : FetchOK code c k) : SimR code k C0 pc x pages c b s N ⟨pc, x, pages, c, b⟩ := by
  refine ⟨UInt64.le_refl b, hc, ?_⟩
  simp only [UInt64.sub_self, UInt64.toNat_zero, Nat.add_zero, Nat.sub_zero]

theorem simR_step {k : K} {C0 : Ctr} {pc : UInt64} {x : Regs} {pages : Pages} {c : DC code} {b : UInt64}
    {s N : Nat} {pc' : UInt64} {x' : Regs} {pages' : Pages} {c' : DC code} {r : SR code}
    (hb : ¬ b = 0) (hN : 1 ≤ N)
    (hstep : stepCC code pc x pages c (adv k s C0) k =
      finC code pc' x' pages' c' (adv k s C0).minstret (adv k s C0).mcycle (adv k s C0).mtime (adv k s C0).mip
        (adv k s C0).cnt k)
    (hr : SimR code k C0 pc' x' pages' c' (b - 1) (s + 1) (N - 1) r) :
    SimR code k C0 pc x pages c b s N r := by
  obtain ⟨hrb, hrc, hl⟩ := hr
  have hb0 : b.toNat ≠ 0 := fun e => hb (UInt64.toNat_inj.mp (by simpa using e))
  have h1 : (1 : UInt64).toNat = 1 := rfl
  have hb1 : (b - 1).toNat = b.toNat - 1 := by
    rw [UInt64.toNat_sub_of_le _ _ (UInt64.le_iff_toNat_le.mpr (by rw [h1]; omega)), h1]
  have hrb' := UInt64.le_iff_toNat_le.mp hrb
  rw [hb1] at hrb'
  have hrb2 : r.b ≤ b := UInt64.le_iff_toNat_le.mpr (by omega)
  have hi : (b - r.b).toNat = (b - 1 - r.b).toNat + 1 := by
    rw [UInt64.toNat_sub_of_le _ _ hrb2, UInt64.toNat_sub_of_le _ _ hrb, hb1]
    omega
  refine ⟨hrb2, hrc, ?_⟩
  cases N with
  | zero => omega
  | succ N' =>
    rw [loopC_fin N' hstep, adv_succ]
    simp only [Nat.add_sub_cancel] at hl
    rw [hl, hi, show s + ((b - 1 - r.b).toNat + 1) = s + 1 + (b - 1 - r.b).toNat by omega,
      show N' + 1 - ((b - 1 - r.b).toNat + 1) = N' - (b - 1 - r.b).toNat by omega]

/-- **`execBlock = stepC^[i]`**: from a state whose counters are `adv k s C0` and whose cache has `FetchOK`, with
the block reading its pc's entry (`BlockOK`), no interrupt takeable for the budget (`s + b ≤ Bud`) and enough fuel
(`b ≤ N`), a run of blocks that retires `i` instructions is `i` fast steps of the cache dispatch's loop: each
instruction is a hit of `stepC` whose guard holds (`irq_adv`'s premise, `FetchOK`, the translation within a page),
its arm the block's (`execI_res`), its counters one more `fin` (`adv_succ`). -/
theorem execBlock_sim (hcon : Contract code) (k : K) (C0 : Ctr) (Bud : Nat)
    (hB : ∀ s, s < Bud → noIrq (adv k s C0).mip k.hot = true) :
    ∀ (nb : Nat) (b : UInt64), b.toNat = nb → ∀ (c : DC code) (p : Array (DecodedOf code)) (e : USize)
      (he : e ≤ p.usize) (j : USize) (pc : UInt64) (x : Regs) (pages : Pages) (s N : Nat),
      FetchOK code c k → BlockOK code k c p e j pc → s + nb ≤ Bud → nb ≤ N →
      SimR code k C0 pc x pages c b s N (execBlock code k c p e he j pc x pages b) := by
  intro nb
  induction nb using Nat.strongRecOn with
  | ind nb ih =>
  intro b hbn c p e he j pc x pages s N hc hok hbud hN
  rw [execBlock]
  by_cases hb0 : b = 0
  · simp only [hb0, ↓reduceIte]
    exact simR_stay k C0 pc x pages c 0 s N hc
  · simp only [hb0, ↓reduceIte]
    have hbn1 : 1 ≤ nb := by
      have : b.toNat ≠ 0 := fun e => hb0 (UInt64.toNat_inj.mp (by simpa using e))
      omega
    have hlt : (b - 1).toNat < nb := hbn ▸ sub_one_lt hb0
    by_cases hje : j < e
    · simp only [hje, ↓reduceDIte]
      obtain ⟨hpc4, he1024, hj⟩ := hok
      obtain ⟨a, ha4, hsa, hpa, hxa⟩ := hj (USize.lt_iff_toNat_lt.mp hje)
      have hget : p.uget j (lt_of_lt_pageEnd hje he) = cget code c a := by
        rw [cget_eq, hpa, hsa]
        unfold slotOf
        simp only [USize.lt_of_lt_of_le hje he, ↓reduceDIte]
      generalize p.uget j (lt_of_lt_pageEnd hje he) = d at hget ⊢
      have hd : cget code c a = d := hget.symm
      have hirq : noIrq (adv k s C0).mip k.hot = true := hB s (by omega)
      cases hI : execI code d pc x pages c k with
      | cont x' pages' =>
        have hds : d ≠ unknownOf code := fun e => by rw [e, execI_unknown hcon] at hI; cases hI
        have hr : ramOK k.hot a.toUInt64 3 = true := hc a ha4 (by rw [hd]; exact hds)
        have hstep := stepC_hit hcon (x := x) (pages := pages) (C := adv k s C0) hc hpc4 ha4 hd hds hxa hirq
        rw [hI] at hstep
        exact simR_step hb0 (by omega) hstep
          (ih _ hlt (b - 1) rfl c p e he (j + 1) (pc + 4) x' pages' (s + 1) (N - 1) hc
            (blockOK_cont hpc4 he1024 hje ha4 hsa hpa (hxa hr) hr) (by omega) (by omega))
      | jump t x' =>
        have hds : d ≠ unknownOf code := fun e => by rw [e, execI_unknown hcon] at hI; cases hI
        have hr : ramOK k.hot a.toUInt64 3 = true := hc a ha4 (by rw [hd]; exact hds)
        have hstep := stepC_hit hcon (x := x) (pages := pages) (C := adv k s C0) hc hpc4 ha4 hd hds hxa hirq
        rw [hI] at hstep
        by_cases ht3 : (t &&& 3 == 0) = true
        · simp only [ht3, ↓reduceIte]
          have ht3' : t &&& 3 = 0 := beq_iff_eq.mp ht3
          by_cases hpg : (t >>> 12 == pc >>> 12) = true
          · simp only [hpg, ↓reduceIte]
            exact simR_step hb0 (by omega) hstep
              (ih _ hlt (b - 1) rfl c p e he (slotIdx t.toUInt32) t x' pages (s + 1) (N - 1) hc
                (blockOK_same he1024 ht3' (beq_iff_eq.mp hpg) hpa (hxa hr) hr) (by omega) (by omega))
          · simp only [hpg, Bool.false_eq_true, ↓reduceIte]
            by_cases h32 : xlF4 k.hot t < 0x100000000
            · simp only [h32, ↓reduceIte]
              unfold withPage
              by_cases hi : pageIdx (xlF4 k.hot t).toUInt32 < c.usize
              · simp only [hi, ↓reduceDIte]
                exact simR_step hb0 (by omega) hstep
                  (ih _ hlt (b - 1) rfl c _ _ _ (slotIdx (xlF4 k.hot t).toUInt32) t x' pages (s + 1) (N - 1) hc
                    (blockOK_page ht3' h32 hi) (by omega) (by omega))
              · simp only [hi, ↓reduceDIte]
                exact simR_step hb0 (by omega) hstep (simR_stay k C0 t x' pages c (b - 1) (s + 1) (N - 1) hc)
            · simp only [h32, ↓reduceIte]
              exact simR_step hb0 (by omega) hstep (simR_stay k C0 t x' pages c (b - 1) (s + 1) (N - 1) hc)
        · simp only [ht3, Bool.false_eq_true, ↓reduceIte]
          exact simR_step hb0 (by omega) hstep (simR_stay k C0 t x' pages c (b - 1) (s + 1) (N - 1) hc)
      | exit pc' x' pages' c' =>
        have hds : d ≠ unknownOf code := fun e => by rw [e, execI_unknown hcon] at hI; cases hI
        have hstep := stepC_hit hcon (x := x) (pages := pages) (C := adv k s C0) hc hpc4 ha4 hd hds hxa hirq
        rw [hI] at hstep
        have hfok : FetchOK code c' k := by
          have := stepC_fok hcon pc x pages c (adv k s C0).minstret (adv k s C0).mcycle (adv k s C0).mtime
            (adv k s C0).mip (adv k s C0).minc (adv k s C0).cnt k hc
          rw [show stepC code pc x pages c (adv k s C0).minstret (adv k s C0).mcycle (adv k s C0).mtime
            (adv k s C0).mip (adv k s C0).minc (adv k s C0).cnt k = stepCC code pc x pages c (adv k s C0) k from rfl,
            hstep] at this
          simpa only [BI.res, fok_finC] using this
        exact simR_step hb0 (by omega) hstep (simR_stay k C0 pc' x' pages' c' (b - 1) (s + 1) (N - 1) hfok)
      | slow => exact simR_stay k C0 pc x pages c b s N hc
    · simp only [hje, ↓reduceDIte]
      exact simR_stay k C0 pc x pages c b s N hc

/-- A run of blocks from the virtual `pc` (its alignment tested, its translation looked up) simulates the cache
dispatch's loop. -/
theorem enterBlock_sim (hcon : Contract code) (k : K) (C0 : Ctr) (Bud : Nat)
    (hB : ∀ s, s < Bud → noIrq (adv k s C0).mip k.hot = true)
    (c : DC code) (pc : UInt64) (x : Regs) (pages : Pages) (b : UInt64) (N : Nat)
    (hc : FetchOK code c k) (hbud : b.toNat ≤ Bud) (hN : b.toNat ≤ N) :
    SimR code k C0 pc x pages c b 0 N (enterBlock code k c pc x pages b) := by
  unfold enterBlock withPage
  by_cases ha : (pc &&& 3 == 0) = true
  · simp only [ha, ↓reduceIte]
    by_cases h32 : xlF4 k.hot pc < 0x100000000
    · simp only [h32, ↓reduceIte]
      by_cases hi : pageIdx (xlF4 k.hot pc).toUInt32 < c.usize
      · simp only [hi, ↓reduceDIte]
        exact execBlock_sim hcon k C0 Bud hB _ b rfl c _ _ _ _ pc x pages 0 N hc
          (blockOK_page (beq_iff_eq.mp ha) h32 hi) (by omega) hN
      · simp only [hi, ↓reduceDIte]
        exact simR_stay k C0 pc x pages c b 0 N hc
    · simp only [h32, ↓reduceIte]
      exact simR_stay k C0 pc x pages c b 0 N hc
  · simp only [ha, Bool.false_eq_true, ↓reduceIte]
    exact simR_stay k C0 pc x pages c b 0 N hc

/-! ## The run -/

/-- **The loop is the cache dispatch's loop**, from every state whose cache has `FetchOK`: a run of blocks is that
many steps of `loopC` (`enterBlock_sim`, with the budget below the fuel and `irqBudget`), and the step of the cache
dispatch after it is `loopC`'s next step. -/
theorem loopB_eq (hcon : Contract code) : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K), FetchOK code c k →
    loopB code pc x pages c minstret mcycle mtime mip minc cnt k n =
      loopC code pc x pages c minstret mcycle mtime mip minc cnt k n := by
  intro n
  induction n using Nat.strongRecOn with
  | ind n ih =>
  intro pc x pages c minstret mcycle mtime mip minc cnt k hc
  cases n with
  | zero => rw [loopB, loopC]
  | succ n =>
    rw [loopB]
    have hsim := enterBlock_sim hcon k ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ _
      (fun s h => irq_adv k ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ s h) c pc x pages
      (budget n mip mtime k) (n + 1) hc (budget_le_irq n mip mtime k)
      (by have := budget_le n mip mtime k; omega)
    have hBn := budget_le n mip mtime k
    generalize enterBlock code k c pc x pages (budget n mip mtime k) = r at hsim ⊢
    generalize budget n mip mtime k = B at hsim hBn ⊢
    obtain ⟨hrb, hrc, hl⟩ := hsim
    rw [adv_zero, Nat.zero_add] at hl
    have hi : (B - r.b).toNat ≤ n := by rw [UInt64.toNat_sub_of_le _ _ hrb]; omega
    show _ = loopCC code pc x pages c ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ k (n + 1)
    rw [hl, show n + 1 - (B - r.b).toNat = (n - (B - r.b).toNat) + 1 by omega]
    simp only [loopCC]
    rw [loopC]
    generalize adv k (B - r.b).toNat ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ = C
    have hfok := stepC_fok hcon r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k hrc
    generalize stepC code r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k = res at hfok ⊢
    cases res with
    | next pc' x' pages' c' minstret' mcycle' mtime' mip' minc' cnt' =>
      exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ hfok
    | slow r' =>
      cases r' with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.hot.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ (fetchOK_empty _)
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.hot.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ (fetchOK_empty _)

/-- **The block dispatch's run is the cache dispatch's run**, from every state (the empty cache has `FetchOK`), for
every code with the contract. -/
theorem run_eq_cache (hcon : Contract code) (m : M) (n : Nat) :
    Block_Dispatch.run code m n = Cache_Dispatch.run code m n := by
  unfold Block_Dispatch.run Cache_Dispatch.run
  split
  · rfl
  · exact loopB_eq hcon n _ _ _ _ _ _ _ _ _ _ _ (fetchOK_empty _)

/-- **The block dispatch's run is the step dispatch's run**, from every state with `Fast_Engine`'s invariant
(`Cache_Dispatch.run_eq`). -/
theorem run_eq (hcon : Contract code) (m : M) (h : Inv m) (n : Nat) :
    Block_Dispatch.run code m n = Step_Dispatch.run code m n :=
  (run_eq_cache hcon m n).trans (Cache_Dispatch.run_eq hcon m h n)

/-- The counting loop runs as the loop: the same state, stop reason and steps left. -/
theorem loopBStats_loopB : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (slow : Nat),
    ((loopBStats code pc x pages c minstret mcycle mtime mip minc cnt k slow n).1,
      (loopBStats code pc x pages c minstret mcycle mtime mip minc cnt k slow n).2.1,
      (loopBStats code pc x pages c minstret mcycle mtime mip minc cnt k slow n).2.2.1) =
      loopB code pc x pages c minstret mcycle mtime mip minc cnt k n := by
  intro n
  induction n using Nat.strongRecOn with
  | ind n ih =>
  intro pc x pages c minstret mcycle mtime mip minc cnt k slow
  cases n with
  | zero => rw [loopBStats, loopB]
  | succ n =>
    rw [loopBStats, loopB]
    generalize budget n mip mtime k = B
    generalize enterBlock code k c pc x pages B = r
    generalize adv k (B - r.b).toNat ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ = C
    generalize stepC code r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k = res
    cases res with
    | next pc' x' pages' c' minstret' mcycle' mtime' mip' minc' cnt' =>
      exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ _
    | slow r' =>
      cases r' with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.hot.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ _
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.hot.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ _

/-- The counting run runs as the run. -/
theorem runStats_run (m : M) (n : Nat) :
    ((Block_Dispatch.runStats code m n).1, (Block_Dispatch.runStats code m n).2.1,
      (Block_Dispatch.runStats code m n).2.2.1) = Block_Dispatch.run code m n := by
  unfold Block_Dispatch.runStats Block_Dispatch.run
  split
  · rfl
  · exact loopBStats_loopB n _ _ _ _ _ _ _ _ _ _ _ _

end LIFTRV64Sail.Block_Dispatch
