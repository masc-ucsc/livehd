/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `block`: its run is `cached`'s, so `Fast_Engine`'s (milestone M5c)

Kernel-only, gated in `LIFTRVSail/Audit.lean`.

**The fetch guard, hoisted to the fill: `FetchOK c k`.** Every pc with an entry in the cache passes
`Fast_Engine`'s fetch guard `ramOK k pc 3`: `cached`'s step fills an entry only after that guard held
(`missC`), and a store or a drop only removes entries (`stepC_fok`). The empty cache has it.

**The counters at once: `adv`.** `adv k s C` is `s` updates of `Fast_Engine.fin` (`adv_succ`: one more step
is one more `fin`, `finC_eq`), with the clock's ticks counted by parity and `mip.MTI` set by the
last tick (`mipT_mipT`: a later tick overrides an earlier one).

**The mtime bound: `irq_adv`.** Every step `s` below `irqBudget` starts with `Fast_Engine`'s `noIrq` true:
interrupts off in Machine mode; or no enabled interrupt pending and the timer's masked (a fast step
changes only `mip.MTI`); or, with MTIE on, `mtime` stays below `mtimecmp` (`(s + [cnt]) / 2` ticks,
at most `mtimecmp - mtime - 1`).

**One instruction in a block is `cached`'s arm** (`execI_res`): `execC d … = (execI d …).res …`.

**The simulation, `execBlock = stepC^[i]`** (`execBlock_sim`): from a state whose counters are
`adv k s C0`, a run of blocks that retires `i` instructions is `i` steps of `cache.loopC`, each a fast
step of `stepC` (a hit, with its guard true by `FetchOK` and `irq_adv`), ending in the state the run
of blocks gives with the counters `adv k (s + i) C0`. `BlockOK` says the page array and slot the block
reads are those of its pc, so the entry it runs is `cget c pc`.

**The run:** `loopB_eq` (by strong induction on the fuel: a run of blocks, then `cached`'s step as
`loopC` takes it), `run_eq_cache`: **`Block_Engine.run m n = Cached_Engine.run m n` for every state**, and with
`Cached_Engine.run_eq`, **`Block_Engine.run m n = Fast_Engine.run m n` under `Fast_Arch_Proof.Inv`** (`run_eq`); `runStats_run`.
-/
import LIFTRVSail.Block_Engine.Step
import LIFTRVSail.Cached_Engine.Sound

namespace LIFTRVSail.Block_Engine

open LIFT LIFTRV LIFTRVSail.Fast_Engine LIFTRVSail.Cached_Engine LIFTRVSail.Fast_Arch_Proof

/-! ## The fetch guard: every entry is at a pc that passes `ramOK` -/

/-- **`FetchOK c k`: every entry of the cache is at a pc that passes `Fast_Engine`'s fetch guard** (in RAM,
4-aligned, outside HTIF, for `k`). -/
def FetchOK (c : DC) (k : K) : Prop :=
  ∀ a : UInt32, a.toNat % 4 = 0 → cget c a ≠ .slow → ramOK k a 3 = true

theorem fetchOK_empty (k : K) : FetchOK #[] k := fun a _ h => absurd (cget_empty a) h

theorem fetchOK_cset {c : DC} {k : K} {pc : UInt32} (d : DI) (hc : FetchOK c k) (hr : ramOK k pc 3 = true) :
    FetchOK (cset c pc d) k := by
  intro b hb hs
  rcases cget_cset c pc d b with h | h | ⟨e1, e2, _⟩
  · exact absurd h hs
  · rw [h] at hs; exact hc b hb hs
  · have hw := word_of_key e1 e2
    have ha : pc.toNat % 4 = 0 := mod4_of_and3 (align_of_ramOK hr)
    have : b = pc := UInt32.toNat_inj.mp (by omega)
    rw [this]; exact hr

theorem fetchOK_cclear {c : DC} {k : K} (a : UInt32) (hc : FetchOK c k) : FetchOK (cclear c a) k := by
  intro b hb hs
  rw [cget_cclear] at hs
  split at hs
  · exact absurd rfl hs
  · exact hc b hb hs

theorem fetchOK_cinval {c : DC} {k : K} (a : UInt32) (hc : FetchOK c k) : FetchOK (cinval c a) k := by
  intro b hb hs
  rw [cget_cinval] at hs
  split at hs
  · exact absurd rfl hs
  · exact hc b hb hs

/-- After a fast step, the cache has `FetchOK` (after a slow step the loop drops it). -/
def fokR (k : K) : RC → Prop
  | .next _ _ _ c _ _ _ _ _ _ => FetchOK c k
  | .slow _ => True

theorem fok_finC (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (cnt : Bool) (k : K) :
    fokR k (finC pc x pages c minstret mcycle mtime mip cnt k) = FetchOK c k := by
  cases cnt <;> rfl

theorem fok_slow (k : K) (r : R) : fokR k (RC.slow r) = True := rfl

theorem execC_fok (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (miss : Unit → RC)
    (hc : FetchOK c k) (hm : d = .slow → fokR k (miss ())) :
    fokR k (execC d pc x pages c minstret mcycle mtime mip minc cnt k miss) := by
  cases d <;> simp only [execC] <;> (repeat' split) <;> (try simp only [fok_finC, fok_slow]) <;>
    first
    | with_reducible exact hc
    | exact True.intro
    | with_reducible exact hm rfl
    | exact fetchOK_cinval _ hc

theorem missC_fok (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) (hc : FetchOK c k) (hr : ramOK k pc 3 = true) :
    fokR k (missC pc x pages c minstret mcycle mtime mip minc cnt k) := by
  unfold missC
  exact execC_fok _ _ _ _ _ _ _ _ _ _ _ _ _ (fetchOK_cset _ hc hr) fun _ => trivial

/-- **Every fast step of `cached` keeps `FetchOK`**: a miss fills its pc after the fetch guard held; a
store only drops an entry. -/
theorem stepC_fok (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) (hc : FetchOK c k) :
    fokR k (stepC pc x pages c minstret mcycle mtime mip minc cnt k) := by
  unfold stepC
  split
  · rename_i hg
    have hr : ramOK k pc 3 = true := by simp only [Bool.and_eq_true] at hg; exact hg.2
    by_cases hs : cget c pc = .slow
    · rw [hs]; exact missC_fok _ _ _ _ _ _ _ _ _ _ _ hc hr
    · exact execC_fok _ _ _ _ _ _ _ _ _ _ _ _ _ hc fun h => absurd h hs
  · trivial

/-! ## The counters at once -/

/-- `Fast_Engine.fin`'s update of the counters (`minc` is recomputed from `k`). -/
def finCtr (k : K) (C : Ctr) : Ctr :=
  let minc := k.mcountinhibit &&& 4 == 0
  let minstret := if minc then C.minstret + 1 else C.minstret
  if C.cnt then
    let mcycle := if k.mcountinhibit &&& 1 == 0 then C.mcycle + 1 else C.mcycle
    let mtime := C.mtime + 1
    ⟨minstret, mcycle, mtime, mipT k C.mip mtime, minc, false⟩
  else ⟨minstret, C.mcycle, C.mtime, C.mip, minc, true⟩

/-- `cached`'s end of a fast step is `finCtr` on the counters. -/
theorem finC_eq (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (C : Ctr) (k : K) :
    finC pc x pages c C.minstret C.mcycle C.mtime C.mip C.cnt k =
      .next pc x pages c (finCtr k C).minstret (finCtr k C).mcycle (finCtr k C).mtime (finCtr k C).mip
        (finCtr k C).minc (finCtr k C).cnt := by
  rcases C with ⟨a, b, t, m, i, n⟩
  cases n <;> rfl

theorem or80_and (a : UInt32) : (a ||| 0x80) &&& 0xFFFFFF7F = a &&& 0xFFFFFF7F := by
  apply UInt32.toBitVec_inj.mp
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_and, BitVec.and_or_distrib_right]
  have : (0x80 : UInt32).toBitVec &&& (0xFFFFFF7F : UInt32).toBitVec = 0#32 := by decide
  rw [this, BitVec.or_zero]

theorem and7f_or (a : UInt32) : (a &&& 0xFFFFFF7F) ||| 0x80 = a ||| 0x80 := by
  apply UInt32.toBitVec_inj.mp
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_and]
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [BitVec.getLsbD_or, BitVec.getLsbD_and]
  have : (0xFFFFFF7F : UInt32).toBitVec.getLsbD i = !((0x80 : UInt32).toBitVec.getLsbD i) := by
    revert i; decide
  rw [this]; cases a.toBitVec.getLsbD i <;> cases (0x80 : UInt32).toBitVec.getLsbD i <;> rfl

/-- **A later tick overrides an earlier one** (each sets `mip.MTI` from scratch). -/
theorem mipT_mipT (k : K) (mip : UInt32) (a b : UInt64) : mipT k (mipT k mip a) b = mipT k mip b := by
  unfold mipT
  by_cases ha : k.mtimecmp ≤ a <;> by_cases hb : k.mtimecmp ≤ b <;>
    simp only [ha, hb, ite_true, ite_false, UInt32.or_assoc, UInt32.or_self, UInt32.and_assoc,
      UInt32.and_self, or80_and, and7f_or]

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
    generalize (k.mcountinhibit &&& 4 == 0) = m4
    generalize (k.mcountinhibit &&& 1 == 0) = m1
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

theorem and_mie_or80 {mip mie : UInt32} (h0 : mip &&& mie = 0) (h7 : mie &&& 0x80 = 0) :
    (mip ||| 0x80) &&& mie = 0 := by
  apply UInt32.toBitVec_inj.mp
  have e0 := congrArg UInt32.toBitVec h0
  have e7 := congrArg UInt32.toBitVec h7
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_and] at e0 e7 ⊢
  rw [BitVec.and_or_distrib_right, e0, BitVec.and_comm (0x80 : UInt32).toBitVec, e7]
  decide

theorem and_mie_and7f {mip mie : UInt32} (h0 : mip &&& mie = 0) : (mip &&& 0xFFFFFF7F) &&& mie = 0 := by
  rw [UInt32.and_assoc, UInt32.and_comm 0xFFFFFF7F, ← UInt32.and_assoc, h0, UInt32.zero_and]

theorem mipT_and_mie {k : K} {mip : UInt32} {t : UInt64} (h0 : mip &&& k.mie = 0) (h7 : k.mie &&& 0x80 = 0) :
    mipT k mip t &&& k.mie = 0 := by
  unfold mipT
  split
  · exact and_mie_or80 h0 h7
  · exact and_mie_and7f h0

theorem noIrq_of_and {mip : UInt32} {k : K} (h : mip &&& k.mie = 0) : noIrq mip k = true := by
  simp [noIrq, h]

/-- Interrupts off in Machine mode (`noIrq`'s second case). -/
def mOff (k : K) : Bool := match k.priv with | .machine => k.mstatus &&& 8 == 0 | _ => false

theorem noIrq_eq (mip : UInt32) (k : K) : noIrq mip k = (mip &&& k.mie == 0 || mOff k) := by
  cases h : k.priv <;> simp only [noIrq, mOff, h]

theorem irqBudget_eq (mip : UInt32) (mtime : UInt64) (k : K) :
    irqBudget mip mtime k =
      if mOff k then cap
      else if mip &&& k.mie != 0 then 0
      else if k.mie &&& 0x80 == 0 then cap
      else if mtime < k.mtimecmp then
        (if k.mtimecmp - mtime - 1 < 0x20000000 then (k.mtimecmp - mtime - 1) + (k.mtimecmp - mtime - 1) else cap)
      else 0 := by
  cases h : k.priv <;> simp only [irqBudget, mOff, h]

/-- **The mtime bound**: every step a run of blocks takes, below `irqBudget`, starts with `Fast_Engine`'s
`noIrq` true. Interrupts off in Machine mode: `noIrq` holds whatever `mip` is. Else no enabled
interrupt is pending, a fast step changes only `mip.MTI`, and either the timer's interrupt is masked,
or step `s` starts after `(s + [cnt]) / 2 ≤ mtimecmp - mtime - 1` ticks, so `mip.MTI` stays clear. -/
theorem irq_adv (k : K) (C : Ctr) (s : Nat) (h : s < (irqBudget C.mip C.mtime k).toNat) :
    noIrq (adv k s C).mip k = true := by
  rw [irqBudget_eq] at h
  rw [noIrq_eq]
  by_cases hm : mOff k = true
  · simp [hm]
  · simp only [hm, Bool.false_eq_true, ite_false] at h
    apply Bool.or_eq_true_iff.mpr
    left
    apply beq_iff_eq.mpr
    split at h
    · simp at h
    · rename_i hp
      have h0 : C.mip &&& k.mie = 0 := by simpa using hp
      split at h
      · rename_i h7'
        have h7 : k.mie &&& 0x80 = 0 := by simpa using h7'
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
                have hd1 : (k.mtimecmp - C.mtime).toNat = k.mtimecmp.toNat - C.mtime.toNat :=
                  UInt64.toNat_sub_of_le _ _ (UInt64.le_iff_toNat_le.mpr (by omega))
                have h1 : (1 : UInt64).toNat = 1 := rfl
                have hd : (k.mtimecmp - C.mtime - 1).toNat = k.mtimecmp.toNat - C.mtime.toNat - 1 := by
                  rw [UInt64.toNat_sub_of_le _ _ (UInt64.le_iff_toNat_le.mpr (by rw [hd1, h1]; omega)), hd1, h1]
                have h2 : (0x20000000 : UInt64).toNat = 0x20000000 := rfl
                have h3 : cap.toNat = 0x40000000 := rfl
                have hs : (s + if C.cnt = true then 1 else 0) / 2 ≤ k.mtimecmp.toNat - C.mtime.toNat - 1 := by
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
                have hk := k.mtimecmp.toNat_lt
                omega
        · simp at h

theorem budget_le_irq (n : Nat) (mip : UInt32) (mtime : UInt64) (k : K) :
    (budget n mip mtime k).toNat ≤ (irqBudget mip mtime k).toNat := by
  unfold budget
  simp only
  generalize (if n < 0x40000000 then UInt64.ofNat n else cap) = f
  by_cases hq : f ≤ irqBudget mip mtime k
  · simp only [hq, ↓reduceIte]; exact UInt64.le_iff_toNat_le.mp hq
  · simp only [hq, ↓reduceIte]; exact Nat.le_refl _

theorem budget_le (n : Nat) (mip : UInt32) (mtime : UInt64) (k : K) : (budget n mip mtime k).toNat ≤ n := by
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

/-! ## One instruction in a block is `cached`'s arm -/

/-- The step of `cached` an instruction's result in a block stands for: `cont` is `finC (pc + 4)`,
`jump t` is `finC t`, `exit` is `finC` with its state, `slow` the slow path. -/
def BI.res (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : BI → RC
  | .cont x' pages' => finC (pc + 4) x' pages' c minstret mcycle mtime mip cnt k
  | .jump t x' => finC t x' pages c minstret mcycle mtime mip cnt k
  | .exit pc' x' pages' c' => finC pc' x' pages' c' minstret mcycle mtime mip cnt k
  | .slow => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)

theorem storeEnd_res (pc : UInt32) (x : Array UInt32) (pages pages' : Pages) (c : DC)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (ea : UInt32) :
    (storeEnd c (pc + 4) x pages' ea).res pc x pages c minstret mcycle mtime mip minc cnt k =
      finC (pc + 4) x pages' (cinval c ea) minstret mcycle mtime mip cnt k := by
  unfold storeEnd cinval
  by_cases h : cget c ea = .slow
  · simp only [h]; rfl
  · split
    · contradiction
    · split
      · contradiction
      · rfl

/-- **An instruction in a block is `cached`'s arm**: for an instruction the fast path knows,
`Cached_Engine.execC` is the step `execI`'s result stands for. -/
theorem execI_res (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (miss : Unit → RC)
    (hd : d ≠ .slow) :
    execC d pc x pages c minstret mcycle mtime mip minc cnt k miss =
      (execI d pc x pages c k).res pc x pages c minstret mcycle mtime mip minc cnt k := by
  cases d <;>
    simp only [execC, execI, apply_ite (BI.res pc x pages c minstret mcycle mtime mip minc cnt k), storeEnd_res] <;>
    simp only [BI.res]
  exact absurd rfl hd

/-! ## The block reads the entry of its pc -/

/-- **`BlockOK c p e j pc`**: the pc is 4-aligned, the end `e` is within a page, and while `j < e`,
`j` is the pc's slot and `p` the array of its page; so the entry the block reads is `cget c pc`. -/
def BlockOK (c : DC) (p : Array DI) (e j : USize) (pc : UInt32) : Prop :=
  pc.toNat % 4 = 0 ∧ e.toNat ≤ 1024 ∧
    (j.toNat < e.toNat → j.toNat = pc.toNat / 4 % 1024 ∧ pageOf c (pageIdx pc) = p)

theorem blockOK_get {c : DC} {p : Array DI} {e j : USize} {pc : UInt32} (hb : BlockOK c p e j pc)
    (h : j < e) (he : e ≤ p.usize) : p.uget j (lt_of_lt_pageEnd h he) = cget c pc := by
  obtain ⟨_, _, hj⟩ := hb
  obtain ⟨hj1, hp⟩ := hj (USize.lt_iff_toNat_lt.mp h)
  have hs : slotIdx pc = j := USize.toNat_inj.mp (by rw [slotIdx_toNat]; exact hj1.symm)
  rw [cget_eq, hp, hs]
  unfold slotOf
  simp only [USize.lt_of_lt_of_le h he, ↓reduceDIte]

theorem blockOK_cont {c : DC} {p : Array DI} {e j : USize} {pc : UInt32} (hb : BlockOK c p e j pc)
    (h : j < e) : BlockOK c p e (j + 1) (pc + 4) := by
  obtain ⟨ha, he, hj⟩ := hb
  have hjn := USize.lt_iff_toNat_lt.mp h
  obtain ⟨hj1, hp⟩ := hj hjn
  have hsz : 2 ^ 32 ≤ 2 ^ System.Platform.numBits := USize.le_size
  have hj1' : (j + 1).toNat = j.toNat + 1 := by
    rw [USize.toNat_add, USize.toNat_one]; apply Nat.mod_eq_of_lt; omega
  have hpc := pc.toNat_lt
  refine ⟨?_, he, fun h2 => ?_⟩
  · rw [UInt32.toNat_add]
    have : (4 : UInt32).toNat = 4 := rfl
    omega
  · rw [hj1'] at h2
    have hpc4 : (pc + 4).toNat = pc.toNat + 4 := by
      rw [UInt32.toNat_add]
      have : (4 : UInt32).toNat = 4 := rfl
      omega
    refine ⟨by rw [hj1', hpc4]; omega, ?_⟩
    rw [← hp]
    congr 1
    apply USize.toNat_inj.mp
    rw [pageIdx_toNat, pageIdx_toNat, hpc4]
    omega

theorem blockOK_same {c : DC} {p : Array DI} {e j : USize} {pc t : UInt32} (hb : BlockOK c p e j pc)
    (h : j < e) (ht : t &&& 3 = 0) (hpg : t >>> 12 = pc >>> 12) : BlockOK c p e (slotIdx t) t := by
  obtain ⟨_, he, hj⟩ := hb
  obtain ⟨_, hp⟩ := hj (USize.lt_iff_toNat_lt.mp h)
  refine ⟨mod4_of_and3 ht, he, fun _ => ⟨slotIdx_toNat t, ?_⟩⟩
  have : pageIdx t = pageIdx pc := by unfold pageIdx; rw [hpg]
  rw [this, hp]

theorem blockOK_page {c : DC} {t : UInt32} (ht : t.toNat % 4 = 0) (hi : pageIdx t < c.usize) :
    BlockOK c (c.uget (pageIdx t) (ar_lt hi)) (pageEnd (c.uget (pageIdx t) (ar_lt hi))) (slotIdx t) t := by
  refine ⟨ht, ?_, fun _ => ⟨slotIdx_toNat t, ?_⟩⟩
  · have h1024 : (1024 : USize).toNat = 1024 := USize.toNat_ofNat_of_lt (Nat.lt_of_lt_of_le (by decide) USize.le_size)
    unfold pageEnd
    split
    · have := USize.le_iff_toNat_le.mp ‹_›
      omega
    · omega
  · unfold pageOf
    simp only [hi, ↓reduceDIte]
/-! ## The simulation: a run of blocks is that many steps of `cached` -/

/-- `Cached_Engine.loopC` from the counters `C`. -/
abbrev loopCC (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (C : Ctr) (k : K) (n : Nat) :
    M × Fast_Engine.Stop × Nat :=
  loopC pc x pages c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k n

/-- `Cached_Engine.stepC` from the counters `C`. -/
abbrev stepCC (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (C : Ctr) (k : K) : RC :=
  stepC pc x pages c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k

/-- A fast step of `cached` that ends in `finC` is one turn of `loopC`, the counters by `finCtr`. -/
theorem loopC_fin {pc : UInt32} {x : Array UInt32} {pages : Pages} {c : DC} {C : Ctr} {k : K}
    {pc' : UInt32} {x' : Array UInt32} {pages' : Pages} {c' : DC} (n : Nat)
    (h : stepCC pc x pages c C k = finC pc' x' pages' c' C.minstret C.mcycle C.mtime C.mip C.cnt k) :
    loopCC pc x pages c C k (n + 1) = loopCC pc' x' pages' c' (finCtr k C) k n := by
  simp only [loopCC, stepCC] at h ⊢
  rw [loopC, h, finC_eq]

/-- **A hit with the guard true**: at a 4-aligned pc whose entry is `d` (a known instruction), with
`noIrq` true, `cached`'s step is the step `execI d`'s result stands for (`FetchOK` gives `ramOK`). -/
theorem stepC_hit {pc : UInt32} {x : Array UInt32} {pages : Pages} {c : DC} {C : Ctr} {k : K} {d : DI}
    (hc : FetchOK c k) (ha : pc.toNat % 4 = 0) (hd : cget c pc = d) (hs : d ≠ .slow)
    (hi : noIrq C.mip k = true) :
    stepCC pc x pages c C k =
      (execI d pc x pages c k).res pc x pages c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k := by
  have hr : ramOK k pc 3 = true := hc pc ha (by rw [hd]; exact hs)
  simp only [stepCC, stepC, hi, hr, Bool.and_self, ↓reduceIte, hd]
  exact execI_res d _ _ _ _ _ _ _ _ _ _ _ _ hs

/-- The simulation's conclusion for a run of blocks from the budget `b`, the counters `adv k s C0` and
`N` steps of fuel, that ends in `r` having retired `i = b - r.b` instructions: the budget only went
down, the cache keeps `FetchOK`, and `loopC` from the start is `loopC` from `r`, with the counters of
`s + i` steps and `i` steps less fuel. -/
def SimR (k : K) (C0 : Ctr) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (b : UInt64)
    (s N : Nat) (r : SR) : Prop :=
  r.b ≤ b ∧ FetchOK r.c k ∧
    loopCC pc x pages c (adv k s C0) k N =
      loopCC r.pc r.x r.pages r.c (adv k (s + (b - r.b).toNat) C0) k (N - (b - r.b).toNat)

theorem simR_stay (k : K) (C0 : Ctr) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (b : UInt64)
    (s N : Nat) (hc : FetchOK c k) : SimR k C0 pc x pages c b s N ⟨pc, x, pages, c, b⟩ := by
  refine ⟨UInt64.le_refl b, hc, ?_⟩
  simp only [UInt64.sub_self, UInt64.toNat_zero, Nat.add_zero, Nat.sub_zero]

theorem simR_step {k : K} {C0 : Ctr} {pc : UInt32} {x : Array UInt32} {pages : Pages} {c : DC} {b : UInt64}
    {s N : Nat} {pc' : UInt32} {x' : Array UInt32} {pages' : Pages} {c' : DC} {r : SR}
    (hb : ¬ b = 0) (hN : 1 ≤ N)
    (hstep : stepCC pc x pages c (adv k s C0) k =
      finC pc' x' pages' c' (adv k s C0).minstret (adv k s C0).mcycle (adv k s C0).mtime (adv k s C0).mip
        (adv k s C0).cnt k)
    (hr : SimR k C0 pc' x' pages' c' (b - 1) (s + 1) (N - 1) r) :
    SimR k C0 pc x pages c b s N r := by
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

/-- **`execBlock = stepC^[i]`**: from a state whose counters are `adv k s C0` and whose cache has
`FetchOK`, with the block reading its pc's entry (`BlockOK`), no interrupt takeable for the budget
(`s + b ≤ Bud`) and enough fuel (`b ≤ N`), a run of blocks that retires `i` instructions is `i` fast
steps of `cached`'s loop: each instruction is a hit of `stepC` whose guard holds (`irq_adv`'s premise,
`FetchOK`), its arm the block's (`execI_res`), its counters one more `fin` (`adv_succ`). -/
theorem execBlock_sim (k : K) (C0 : Ctr) (Bud : Nat) (hB : ∀ s, s < Bud → noIrq (adv k s C0).mip k = true) :
    ∀ (nb : Nat) (b : UInt64), b.toNat = nb → ∀ (c : DC) (p : Array DI) (e : USize) (he : e ≤ p.usize)
      (j : USize) (pc : UInt32) (x : Array UInt32) (pages : Pages) (s N : Nat),
      FetchOK c k → BlockOK c p e j pc → s + nb ≤ Bud → nb ≤ N →
      SimR k C0 pc x pages c b s N (execBlock k c p e he j pc x pages b) := by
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
    have h1 : (1 : UInt64).toNat = 1 := rfl
    have hb1 : (b - 1).toNat = nb - 1 := by
      rw [UInt64.toNat_sub_of_le _ _ (UInt64.le_iff_toNat_le.mpr (by rw [h1]; omega)), h1, hbn]
    by_cases hje : j < e
    · simp only [hje, ↓reduceDIte]
      have hget := blockOK_get hok hje he
      generalize p.uget j (lt_of_lt_pageEnd hje he) = d at hget ⊢
      have hd : cget c pc = d := hget.symm
      have hirq : noIrq (adv k s C0).mip k = true := hB s (by omega)
      have hpa : pc.toNat % 4 = 0 := hok.1
      cases hI : execI d pc x pages c k with
      | cont x' pages' =>
        have hds : d ≠ .slow := by rintro rfl; simp [execI] at hI
        have hstep := stepC_hit (x := x) (pages := pages) (C := adv k s C0) hc hpa hd hds hirq
        rw [hI] at hstep
        exact simR_step hb0 (by omega) hstep
          (ih _ hlt (b - 1) rfl c p e he (j + 1) (pc + 4) x' pages' (s + 1) (N - 1) hc (blockOK_cont hok hje)
            (by omega) (by omega))
      | jump t x' =>
        have hds : d ≠ .slow := by rintro rfl; simp [execI] at hI
        have hstep := stepC_hit (x := x) (pages := pages) (C := adv k s C0) hc hpa hd hds hirq
        rw [hI] at hstep
        by_cases ht3 : (t &&& 3 == 0) = true
        · simp only [ht3, ↓reduceIte]
          have ht3' : t &&& 3 = 0 := beq_iff_eq.mp ht3
          by_cases hpg : (t >>> 12 == pc >>> 12) = true
          · simp only [hpg, ↓reduceIte]
            exact simR_step hb0 (by omega) hstep
              (ih _ hlt (b - 1) rfl c p e he (slotIdx t) t x' pages (s + 1) (N - 1) hc
                (blockOK_same hok hje ht3' (beq_iff_eq.mp hpg)) (by omega) (by omega))
          · simp only [hpg, Bool.false_eq_true, ↓reduceIte]
            unfold withPage
            by_cases hi : pageIdx t < c.usize
            · simp only [hi, ↓reduceDIte]
              exact simR_step hb0 (by omega) hstep
                (ih _ hlt (b - 1) rfl c _ _ _ (slotIdx t) t x' pages (s + 1) (N - 1) hc
                  (blockOK_page (mod4_of_and3 ht3') hi) (by omega) (by omega))
            · simp only [hi, ↓reduceDIte]
              exact simR_step hb0 (by omega) hstep (simR_stay k C0 t x' pages c (b - 1) (s + 1) (N - 1) hc)
        · simp only [ht3, Bool.false_eq_true, ↓reduceIte]
          exact simR_step hb0 (by omega) hstep (simR_stay k C0 t x' pages c (b - 1) (s + 1) (N - 1) hc)
      | exit pc' x' pages' c' =>
        have hds : d ≠ .slow := by rintro rfl; simp [execI] at hI
        have hstep := stepC_hit (x := x) (pages := pages) (C := adv k s C0) hc hpa hd hds hirq
        rw [hI] at hstep
        have hfok : FetchOK c' k := by
          have := stepC_fok pc x pages c (adv k s C0).minstret (adv k s C0).mcycle (adv k s C0).mtime
            (adv k s C0).mip (adv k s C0).minc (adv k s C0).cnt k hc
          rw [show stepC pc x pages c (adv k s C0).minstret (adv k s C0).mcycle (adv k s C0).mtime
            (adv k s C0).mip (adv k s C0).minc (adv k s C0).cnt k = stepCC pc x pages c (adv k s C0) k from rfl,
            hstep] at this
          simpa only [BI.res, fok_finC] using this
        exact simR_step hb0 (by omega) hstep (simR_stay k C0 pc' x' pages' c' (b - 1) (s + 1) (N - 1) hfok)
      | slow => exact simR_stay k C0 pc x pages c b s N hc
    · simp only [hje, ↓reduceDIte]
      exact simR_stay k C0 pc x pages c b s N hc

/-- A run of blocks from `pc` (its entry tested, its page looked up) simulates `cached`'s loop. -/
theorem enterBlock_sim (k : K) (C0 : Ctr) (Bud : Nat) (hB : ∀ s, s < Bud → noIrq (adv k s C0).mip k = true)
    (c : DC) (pc : UInt32) (x : Array UInt32) (pages : Pages) (b : UInt64) (N : Nat)
    (hc : FetchOK c k) (hbud : b.toNat ≤ Bud) (hN : b.toNat ≤ N) :
    SimR k C0 pc x pages c b 0 N (enterBlock k c pc x pages b) := by
  unfold enterBlock withPage
  by_cases ha : (pc &&& 3 == 0) = true
  · simp only [ha, ↓reduceIte]
    by_cases hi : pageIdx pc < c.usize
    · simp only [hi, ↓reduceDIte]
      exact execBlock_sim k C0 Bud hB _ b rfl c _ _ _ (slotIdx pc) pc x pages 0 N hc
        (blockOK_page (mod4_of_and3 (beq_iff_eq.mp ha)) hi) (by omega) hN
    · simp only [hi, ↓reduceDIte]
      exact simR_stay k C0 pc x pages c b 0 N hc
  · simp only [ha, Bool.false_eq_true, ↓reduceIte]
    exact simR_stay k C0 pc x pages c b 0 N hc

/-! ## The run -/

/-- **The loop is `cached`'s loop**, from every state whose cache has `FetchOK`: a run of blocks is
that many steps of `loopC` (`enterBlock_sim`, with the budget below the fuel and `irqBudget`), and the
step of `cached` after it is `loopC`'s next step. -/
theorem loopB_eq : ∀ (n : Nat) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K), FetchOK c k →
    loopB pc x pages c minstret mcycle mtime mip minc cnt k n =
      loopC pc x pages c minstret mcycle mtime mip minc cnt k n := by
  intro n
  induction n using Nat.strongRecOn with
  | ind n ih =>
  intro pc x pages c minstret mcycle mtime mip minc cnt k hc
  cases n with
  | zero => rw [loopB, loopC]
  | succ n =>
    rw [loopB]
    have hsim := enterBlock_sim k ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ _
      (fun s h => irq_adv k ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ s h) c pc x pages
      (budget n mip mtime k) (n + 1) hc (budget_le_irq n mip mtime k)
      (by have := budget_le n mip mtime k; omega)
    have hBn := budget_le n mip mtime k
    generalize enterBlock k c pc x pages (budget n mip mtime k) = r at hsim ⊢
    generalize budget n mip mtime k = B at hsim hBn ⊢
    obtain ⟨hrb, hrc, hl⟩ := hsim
    rw [adv_zero, Nat.zero_add] at hl
    have hi : (B - r.b).toNat ≤ n := by rw [UInt64.toNat_sub_of_le _ _ hrb]; omega
    show _ = loopCC pc x pages c ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ k (n + 1)
    rw [hl, show n + 1 - (B - r.b).toNat = (n - (B - r.b).toNat) + 1 by omega]
    simp only [loopCC]
    rw [loopC]
    generalize adv k (B - r.b).toNat ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ = C
    have hfok := stepC_fok r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k hrc
    generalize stepC r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k = res at hfok ⊢
    cases res with
    | next pc' x' pages' c' minstret' mcycle' mtime' mip' minc' cnt' =>
      exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ hfok
    | slow r' =>
      cases r' with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.htif.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ (fetchOK_empty _)
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.htif.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ (fetchOK_empty _)
      | stop pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' => rfl

/-- **`block`'s run is `cached`'s run**, from every state (the empty cache has `FetchOK`). -/
theorem run_eq_cache (m : M) (n : Nat) : Block_Engine.run m n = Cached_Engine.run m n := by
  unfold Block_Engine.run Cached_Engine.run
  split
  · rfl
  · exact loopB_eq n _ _ _ _ _ _ _ _ _ _ _ (fetchOK_empty _)

/-- **`block`'s run is `Fast_Engine`'s run**, from every state with `Fast_Engine`'s invariant (`Cached_Engine.run_eq`). -/
theorem run_eq (m : M) (h : Inv m) (n : Nat) : Block_Engine.run m n = Fast_Engine.run m n :=
  (run_eq_cache m n).trans (Cached_Engine.run_eq m h n)

/-- The counting loop runs as the loop: the same state, stop reason and steps left. -/
theorem loopBStats_loopB : ∀ (n : Nat) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (slow : Nat),
    ((loopBStats pc x pages c minstret mcycle mtime mip minc cnt k slow n).1,
      (loopBStats pc x pages c minstret mcycle mtime mip minc cnt k slow n).2.1,
      (loopBStats pc x pages c minstret mcycle mtime mip minc cnt k slow n).2.2.1) =
      loopB pc x pages c minstret mcycle mtime mip minc cnt k n := by
  intro n
  induction n using Nat.strongRecOn with
  | ind n ih =>
  intro pc x pages c minstret mcycle mtime mip minc cnt k slow
  cases n with
  | zero => rw [loopBStats, loopB]
  | succ n =>
    rw [loopBStats, loopB]
    generalize budget n mip mtime k = B
    generalize enterBlock k c pc x pages B = r
    generalize adv k (B - r.b).toNat ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ = C
    generalize stepC r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k = res
    cases res with
    | next pc' x' pages' c' minstret' mcycle' mtime' mip' minc' cnt' =>
      exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ _
    | slow r' =>
      cases r' with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.htif.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ _
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.htif.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ _
      | stop pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' => rfl

/-- `Block_Engine.runStats` runs as `Block_Engine.run`. -/
theorem runStats_run (m : M) (n : Nat) :
    ((Block_Engine.runStats m n).1, (Block_Engine.runStats m n).2.1, (Block_Engine.runStats m n).2.2.1) = Block_Engine.run m n := by
  unfold Block_Engine.runStats Block_Engine.run
  split
  · rfl
  · exact loopBStats_loopB n _ _ _ _ _ _ _ _ _ _ _ _

end LIFTRVSail.Block_Engine
