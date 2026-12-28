/-
The goals of `fifo16` (16 entries in a memory; token `items` with rule `order` and no `max`, so the
goals mode counts the tokens that entered and left and follows one, the `k`-th to enter), closed by
the invariant: `n` is the counters' difference, the write pointer is `n` past the read pointer, and
the followed token, while in flight, is in its slot (`Pyrope.Ring` for the masks and pointers). Then
what the counting goals give for every run (`Pyrope.Tracker.queue_eq`): the values that entered are
the values that left followed by the values still owed. Exported with `formal.lean.emit_cert=false`,
so the model of the memory is Mathlib-free.
-/
import fifo16_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.Ring
import Pyrope.Tracker

open fifo16_Lgraph Pyrope.Bits Pyrope.Ring

namespace Fifo16Proof

theorem mask32 (y : BitVec 33) :
    (sem_get_mask y (BitVec.ofInt 33 (Int.ofNat 4294967295)) : BitVec 32) = y.setWidth 32 :=
  get_mask_low y _ 32 (by decide) (by decide)

theorem mask4 (y : BitVec 5) :
    (sem_get_mask y (BitVec.ofInt 5 (Int.ofNat 15)) : BitVec 4) = y.setWidth 4 :=
  get_mask_low y _ 4 (by decide) (by decide)

theorem inc33 (a : BitVec 32) : ((bv_zext a : BitVec 33) + 1#33).setWidth 32 = a + 1#32 := by
  apply BitVec.eq_of_toNat_eq
  simp only [bv_zext, BitVec.toNat_setWidth, BitVec.toNat_add, BitVec.toNat_ofNat]
  have := a.isLt
  omega

theorem inc5 (a : BitVec 4) : ((bv_zext a : BitVec 5) + 1#5).setWidth 4 = a + 1#4 := by
  apply BitVec.eq_of_toNat_eq
  simp only [bv_zext, BitVec.toNat_setWidth, BitVec.toNat_add, BitVec.toNat_ofNat]
  have := a.isLt
  omega

/-- The model's cycle, for a cycle after reset: push and pop, and each register's next value. -/
theorem next_eq (x : fifo16_in) (s : fifo16_state) (hr : x.in_reset = 0#1) :
    let push := decide (x.in_offer = 1#1 ∧ s.st_n < 16#5)
    let pop := decide (x.in_take = 1#1 ∧ s.st_n ≠ 0#5)
    (fifo16_next x s).st_flop_16 = (if push then s.st_flop_16 + 1#32 else s.st_flop_16) ∧
    (fifo16_next x s).st_flop_20 = (if pop then s.st_flop_20 + 1#32 else s.st_flop_20) ∧
    (fifo16_next x s).st_flop_24 = s.st_flop_24 ∧
    (fifo16_next x s).st_flop_28 = (if push ∧ s.st_flop_24 = s.st_flop_16 then x.in_x else s.st_flop_28) ∧
    (fifo16_next x s).st_rd = (if pop then s.st_rd + 1#4 else s.st_rd) ∧
    (fifo16_next x s).st_wr = (if push then s.st_wr + 1#4 else s.st_wr) ∧
    (fifo16_next x s).st_mem_1.read = (if push then mem_write s.st_mem_1.read s.st_wr x.in_x else s.st_mem_1.read) := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  obtain ⟨acc, del, k, rec, rd, wr, n, mem⟩ := s
  simp only at hr ⊢
  subst hr
  simp only [fifo16_next, mask32, mask4]
  rcases bv1_cases offer with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    simp (config := { decide := true }) [flop_next, bool_to_bv1, bitvec_nonzero, LMem.writeIf, LMem.loadIf,
      LMem.read_write, inc33, inc5] <;>
    by_cases hn16 : n < 16#5 <;> by_cases hn0 : n = 0#5 <;> by_cases hk : k = acc <;>
    have hz : (0#5 = n) = (n = 0#5) := propext ⟨Eq.symm, Eq.symm⟩ <;>
    simp only [hn16, hn0, hk, hz, if_true, if_false, true_and, and_true, false_and, and_false,
      not_false_eq_true, not_true_eq_false] <;>
    simp [LMem.read_write]

theorem n_next (x : fifo16_in) (s : fifo16_state) (hr : x.in_reset = 0#1) (hn : s.st_n.toNat ≤ 16) :
    (fifo16_next x s).st_n.toNat =
      s.st_n.toNat + (if x.in_offer = 1#1 ∧ s.st_n.toNat < 16 then 1 else 0) -
        (if x.in_take = 1#1 ∧ s.st_n.toNat ≠ 0 then 1 else 0) := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  obtain ⟨acc, del, k, rec, rd, wr, n, mem⟩ := s
  simp only at hr hn ⊢
  subst hr
  simp only [fifo16_next]
  rcases bv1_cases offer with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    simp (config := { decide := true }) [flop_next, bool_to_bv1, bitvec_nonzero] <;>
    clear acc del k rec rd wr mem clk xx <;>
    obtain ⟨m, hm, rfl⟩ : ∃ m, m ≤ 16 ∧ n = BitVec.ofNat 5 m := ⟨n.toNat, hn, by simp⟩ <;>
    clear hn <;> revert m <;> decide

theorem len33 (a d : BitVec 32) : ((bv_zext a : BitVec 33) - bv_zext d).setWidth 32 = a - d := by
  apply BitVec.eq_of_toNat_eq
  simp only [bv_zext, BitVec.toNat_setWidth, BitVec.toNat_sub, BitVec.toNat_ofNat]
  have := a.isLt; have := d.isLt
  omega

/-- The comb outputs the goals read, for a cycle after reset. -/
theorem comb_eq (x : fifo16_in) (s : fifo16_state) (hr : x.in_reset = 0#1) :
    let len := s.st_flop_16 - s.st_flop_20
    let push := decide (x.in_offer = 1#1 ∧ s.st_n < 16#5)
    let pop := decide (x.in_take = 1#1 ∧ s.st_n ≠ 0#5)
    ((fifo16_comb x s).out_goal0 = 1#1 ↔ (x.in_offer = 1#1 ∨ s.st_n = 0#5 ∨ len ≠ 0#32) ∧
      ¬(pop = true ∧ len = 0#32 ∧ push = false)) ∧
    ((fifo16_comb x s).out_goal1 = 1#1 ↔ ¬(push = true ∧ pop = false ∧ len = 4294967295#32)) ∧
    ((fifo16_comb x s).out_goal2 = 1#1 ↔ s.st_n = 0#5 ∨ ¬(s.st_flop_24 = s.st_flop_20 ∨ len = 0#32) ∨
      (if len = 0#32 then x.in_x else s.st_flop_28) = s.st_mem_1.read s.st_rd) := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  obtain ⟨acc, del, k, rec, rd, wr, n, mem⟩ := s
  simp only at hr ⊢
  subst hr
  simp only [fifo16_comb, mask32, len33]
  rcases bv1_cases offer with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    simp (config := { decide := true }) [bool_to_bv1, bitvec_nonzero, mem_read] <;>
    by_cases hn16 : n < 16#5 <;> by_cases hn0 : n = 0#5 <;>
    have hz : (0#5 = n) = (n = 0#5) := propext ⟨Eq.symm, Eq.symm⟩ <;>
    simp only [hn16, hn0, hz, if_true, if_false] <;>
    by_cases h1 : acc - del = 0#32 <;> by_cases h2 : k = del <;> by_cases h3 : rec = mem.read rd <;>
    by_cases h4 : xx = mem.read rd <;>
    simp (config := { decide := true }) [h1, h2, h3, h4] <;> (try exact ⟨fun h e => h e.symm, fun h e => h e.symm⟩) <;> first | assumption | simp_all

/-- The plan's invariant: `n` is the count of the 32-bit counters (`acc = del + n`); the write
pointer is `n` past the read pointer; the followed token (`k`), while it is the `j`-th in flight, is
in slot `rd + j`. -/
def FInv (s : fifo16_state) : Prop :=
  s.st_flop_16 = s.st_flop_20 + BitVec.ofNat 32 s.st_n.toNat ∧ s.st_n.toNat ≤ 16 ∧
    s.st_wr = s.st_rd + BitVec.ofNat 4 s.st_n.toNat ∧
    ∀ j, j < s.st_n.toNat → s.st_flop_24 = s.st_flop_20 + BitVec.ofNat 32 j →
      s.st_mem_1.read (s.st_rd + BitVec.ofNat 4 j) = s.st_flop_28

theorem lt16 (n : BitVec 5) : (n < 16#5) = (n.toNat < 16) := by
  simp [BitVec.lt_def]

theorem ne0 (n : BitVec 5) : (n ≠ 0#5) = (n.toNat ≠ 0) := by
  apply propext; constructor
  · intro h h0; exact h (BitVec.eq_of_toNat_eq (by simp [h0]))
  · intro h h0; exact h (by simp [h0])

/-- The count's register moves with the counters. -/
theorem count_step {w : Nat} (del : BitVec w) (m : Nat) (P Q : Prop) [Decidable P] [Decidable Q]
    (hq : Q → m ≠ 0) :
    (if P then del + BitVec.ofNat w m + BitVec.ofNat w 1 else del + BitVec.ofNat w m) =
      (if Q then del + BitVec.ofNat w 1 else del) +
        BitVec.ofNat w (m + (if P then 1 else 0) - (if Q then 1 else 0)) := by
  by_cases hp : P <;> by_cases hQ : Q <;> simp only [hp, hQ, if_true, if_false]
  · rw [add_ofNat_add, add_ofNat_add]; congr 2; omega
  · rw [add_ofNat_add]; rfl
  · rw [add_ofNat_add]; congr 2; have := hq hQ; omega
  · rfl

/-- The followed token's slot after the cycle. -/
theorem slot_step (mem : LMem 4 4) (rd : BitVec 4) (del k : BitVec 32) (rec xx : BitVec 4) (m : Nat)
    (P Q : Prop) [Decidable P] [Decidable Q] (hm : m ≤ 16) (hp : P → m < 16) (hq : Q → m ≠ 0)
    (hD : ∀ j, j < m → k = del + BitVec.ofNat 32 j → mem.read (rd + BitVec.ofNat 4 j) = rec) :
    ∀ j, j < m + (if P then 1 else 0) - (if Q then 1 else 0) →
      k = (if Q then del + BitVec.ofNat 32 1 else del) + BitVec.ofNat 32 j →
      (if P then mem_write mem.read (rd + BitVec.ofNat 4 m) xx else mem.read)
          ((if Q then rd + BitVec.ofNat 4 1 else rd) + BitVec.ofNat 4 j) =
        (if P ∧ k = del + BitVec.ofNat 32 m then xx else rec) := by
  intro j hj hk
  -- the followed token was the `j + pop`-th in flight before the cycle
  have hjb : j ≤ 17 := by split at hj <;> split at hj <;> omega
  have hk' : k = del + BitVec.ofNat 32 (j + if Q then 1 else 0) := by
    by_cases hQ : Q <;> simp only [hQ, if_true, if_false, Nat.add_zero] at hk ⊢
    · rw [hk, add_ofNat_add, Nat.add_comm]
    · exact hk
  have hidx : (if Q then rd + BitVec.ofNat 4 1 else rd) + BitVec.ofNat 4 j =
      rd + BitVec.ofNat 4 (j + if Q then 1 else 0) := by
    by_cases hQ : Q <;> simp only [hQ, if_true, if_false, Nat.add_zero]
    rw [add_ofNat_add, Nat.add_comm]
  rw [hidx]
  by_cases hka : k = del + BitVec.ofNat 32 m
  · -- the followed token is the one at the tail
    have hjm : j + (if Q then 1 else 0) = m := by
      rw [hk'] at hka
      exact add_ofNat_inj del _ _ (by split <;> omega) (by omega) hka
    by_cases hP : P
    · simp only [hP, hka, if_true, and_self, mem_write, hjm]
    · simp only [hP, if_false, false_and] at hj ⊢
      by_cases hQ : Q <;> simp only [hQ, if_true, if_false] at hj hjm <;> omega
  · have hlt : j + (if Q then 1 else 0) < m := by
      have hle : j + (if Q then 1 else 0) ≤ m := by split <;> split at hj <;> omega
      rcases Nat.lt_or_eq_of_le hle with h | h
      · exact h
      · exact absurd (by rw [hk', h]) hka
    have := hD _ hlt hk'
    by_cases hP : P
    · have hne : rd + BitVec.ofNat 4 (j + if Q then 1 else 0) ≠ rd + BitVec.ofNat 4 m := by
        intro he
        have := add_ofNat_inj rd _ _ (by have := hp hP; omega) (by have := hp hP; omega) he
        omega
      simp only [hP, if_true, hka, and_false, if_false, mem_write, hne]
      exact this
    · simp only [hP, if_false, false_and]
      exact this

theorem step (x : fifo16_in) (s : fifo16_state) (hr : x.in_reset = 0#1) (h : FInv s) :
    FInv (fifo16_next x s) := by
  have en := n_next x s hr h.2.1
  obtain ⟨e16, e20, e24, e28, erd, ewr, emem⟩ := next_eq x s hr
  unfold FInv
  rw [e16, e20, e24, e28, erd, ewr, emem, en]
  obtain ⟨hA, hB, hC, hD⟩ := h
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  obtain ⟨acc, del, k, rec, rd, wr, n, mem⟩ := s
  simp only [lt16, ne0, decide_eq_true_eq] at hA hB hC hD ⊢
  generalize n.toNat = m at *
  subst hA hC
  have h1 : (1#32) = BitVec.ofNat 32 1 := rfl
  have h1' : (1#4) = BitVec.ofNat 4 1 := rfl
  rw [h1, h1']
  refine ⟨count_step del m _ _ (fun h => h.2), ?_, count_step rd m _ _ (fun h => h.2), ?_⟩
  · split <;> split <;> omega
  · exact slot_step mem rd del k rec xx m _ _ hB (fun h => h.2) (fun h => h.2) hD

theorem init (x : fifo16_in) (s : fifo16_state) (hr : x.in_reset = 1#1) : FInv (fifo16_next x s) := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  simp only at hr
  subst hr
  simp [FInv, fifo16_next, flop_next, bitvec_nonzero]

theorem bits (x : fifo16_in) (s : fifo16_state) (hr : x.in_reset = 0#1) (h : FInv s) :
    (fifo16_comb x s).out_goal0 = 1 ∧ (fifo16_comb x s).out_goal1 = 1 ∧
      (fifo16_comb x s).out_goal2 = 1 := by
  obtain ⟨c0, c1, c2⟩ := comb_eq x s hr
  obtain ⟨hA, hB, hC, hD⟩ := h
  have hlen : s.st_flop_16 - s.st_flop_20 = BitVec.ofNat 32 s.st_n.toNat := by
    rw [hA, BitVec.add_comm, BitVec.add_sub_cancel]
  have hz : (BitVec.ofNat 32 s.st_n.toNat = 0#32) ↔ s.st_n = 0#5 := by
    constructor
    · intro h0
      have := congrArg BitVec.toNat h0
      simp only [BitVec.toNat_ofNat] at this
      exact BitVec.eq_of_toNat_eq (by simp; omega)
    · intro h0; simp [h0]
  have hmax : BitVec.ofNat 32 s.st_n.toNat ≠ 4294967295#32 := by
    intro h0
    have := congrArg BitVec.toNat h0
    simp only [BitVec.toNat_ofNat] at this
    omega
  rw [hlen] at c0 c1 c2
  refine ⟨c0.mpr ?_, c1.mpr ?_, c2.mpr ?_⟩
  · refine ⟨?_, ?_⟩
    · by_cases h0 : s.st_n = 0#5
      · exact Or.inr (Or.inl h0)
      · exact Or.inr (Or.inr (fun e => h0 (hz.mp e)))
    · rintro ⟨hp, hl, -⟩
      simp only [decide_eq_true_eq] at hp
      exact hp.2 (hz.mp hl)
  · rintro ⟨-, -, hl⟩
    exact hmax hl
  · by_cases h0 : s.st_n = 0#5
    · exact Or.inl h0
    · right
      by_cases hk : s.st_flop_24 = s.st_flop_20
      · right
        have hl : ¬ BitVec.ofNat 32 s.st_n.toNat = 0#32 := fun e => h0 (hz.mp e)
        simp only [hl, if_false]
        have := hD 0 (by
          rcases Nat.eq_zero_or_pos s.st_n.toNat with e | e
          · exact absurd (BitVec.eq_of_toNat_eq (by simp [e])) h0
          · exact e) (by simp [hk])
        simpa using this.symm
      · left
        rintro (e | e)
        · exact hk e
        · exact h0 (hz.mp e)

def M : Pyrope.Model fifo16_in fifo16_state fifo16_out := ⟨fifo16_next, fifo16_comb⟩

/-- What the design does in a cycle, as `Tracker` reads it: the value pushed at `enq`, and the head
`deq` shows when it pops. -/
def cyc (x : fifo16_in) (s : fifo16_state) : Pyrope.Tracker.Cycle (BitVec 4) (BitVec 4) where
  enter := if x.in_offer = 1#1 ∧ s.st_n < 16#5 then some x.in_x else none
  leave := if x.in_take = 1#1 ∧ s.st_n ≠ 0#5 then some (s.st_mem_1.read s.st_rd) else none

/-- The run's cycles from reset on (none during reset). -/
def runC (i : Nat → fifo16_in) (s : fifo16_state) (R : Nat) (n : Nat) :
    Pyrope.Tracker.Cycle (BitVec 4) (BitVec 4) :=
  if R ≤ n then cyc (i n) (M.after i s n) else ⟨none, none⟩

/-- The design's registers (every register but the followed index and its recorded value). -/
def design (s : fifo16_state) := (s.st_flop_16, s.st_flop_20, s.st_rd, s.st_wr, s.st_n, s.st_mem_1)

theorem design_next (x : fifo16_in) (s s' : fifo16_state) (h : design s = design s') :
    design (fifo16_next x s) = design (fifo16_next x s') := by
  obtain ⟨acc, del, k, rec, rd, wr, n, mem⟩ := s
  obtain ⟨acc', del', k', rec', rd', wr', n', mem'⟩ := s'
  simp only [design, Prod.mk.injEq] at h
  obtain ⟨rfl, rfl, rfl, rfl, rfl, rfl⟩ := h
  simp only [design, fifo16_next]

/-- The followed index `k` changes nothing the design shows. -/
theorem design_after (i : Nat → fifo16_in) (s s' : fifo16_state) (h : design s = design s') :
    ∀ n, design (M.after i s n) = design (M.after i s' n)
  | 0 => h
  | n + 1 => design_next (i n) _ _ (design_after i s s' h n)

theorem cyc_design (x : fifo16_in) (s s' : fifo16_state) (h : design s = design s') :
    cyc x s = cyc x s' := by
  obtain ⟨acc, del, k, rec, rd, wr, n, mem⟩ := s
  obtain ⟨acc', del', k', rec', rd', wr', n', mem'⟩ := s'
  simp only [design, Prod.mk.injEq] at h
  obtain ⟨rfl, rfl, rfl, rfl, rfl, rfl⟩ := h
  rfl

theorem k_next (x : fifo16_in) (s : fifo16_state) : (fifo16_next x s).st_flop_24 = s.st_flop_24 := by
  simp [fifo16_next, flop_next]

theorem reset_eq (x : fifo16_in) (s : fifo16_state) (hr : x.in_reset = 1#1) :
    (fifo16_next x s).st_flop_16 = 0#32 ∧ (fifo16_next x s).st_flop_20 = 0#32 ∧
      (fifo16_next x s).st_n = 0#5 := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  simp only at hr
  subst hr
  simp [fifo16_next, flop_next, bitvec_nonzero]

open Pyrope.Tracker in
/-- **The run against the counts.** From reset on, on the run from a state whose followed index
holds `k`: the invariant holds, the counters are the counts of the tokens that entered and left (as
32-bit values), `n` is their difference, and once the `k`-th token entered (and fewer than 2^32 more
did), the recorded value is the one it carried. -/
theorem run_inv (i : Nat → fifo16_in) (s : fifo16_state) {R : Nat} (hR : 0 < R)
    (hon : ∀ m, m < R → (i m).in_reset = 1#1) (hoff : ∀ m, R ≤ m → (i m).in_reset = 0#1)
    (k : Nat) (hk : s.st_flop_24 = BitVec.ofNat 32 k) :
    ∀ n, R ≤ n →
      FInv (M.after i s n) ∧
      (M.after i s n).st_flop_16 = BitVec.ofNat 32 (entered (runC i s R) n).length ∧
      (M.after i s n).st_flop_20 = BitVec.ofNat 32 (left (runC i s R) n).length ∧
      (M.after i s n).st_n.toNat + (left (runC i s R) n).length = (entered (runC i s R) n).length ∧
      (M.after i s n).st_flop_24 = BitVec.ofNat 32 k ∧
      (k < (entered (runC i s R) n).length → (entered (runC i s R) n).length < k + 2 ^ 32 →
        (entered (runC i s R) n)[k]? = some (M.after i s n).st_flop_28) := by
  have hkk : ∀ n, (M.after i s n).st_flop_24 = BitVec.ofNat 32 k := by
    intro n; induction n with
    | zero => exact hk
    | succ n ih => exact (k_next _ _).trans ih
  have hpre : ∀ n, n ≤ R → entered (runC i s R) n = [] ∧ left (runC i s R) n = [] := by
    intro n hn; induction n with
    | zero => exact ⟨rfl, rfl⟩
    | succ n ih =>
      obtain ⟨h1, h2⟩ := ih (by omega)
      simp [entered, left, h1, h2, runC, show ¬ R ≤ n by omega]
  intro n hn
  induction n with
  | zero => omega
  | succ n ih =>
    rcases Nat.lt_or_ge n R with h | h
    · -- the first cycle after reset
      have hRn : R = n + 1 := by omega
      subst hRn
      obtain ⟨e1, e2⟩ := hpre (n + 1) (Nat.le_refl _)
      obtain ⟨r16, r20, rn⟩ := reset_eq (i n) (M.after i s n) (hon n (by omega))
      have e : M.after i s (n + 1) = fifo16_next (i n) (M.after i s n) := rfl
      rw [e1, e2, e]
      refine ⟨init _ _ (hon n (by omega)), by rw [r16]; rfl, by rw [r20]; rfl, by rw [rn]; rfl,
        (k_next _ _).trans (hkk n), fun h => absurd h (by simp)⟩
    · obtain ⟨hI, hA, hD, hN, hK, hRec⟩ := ih h
      have hr := hoff n h
      have ec : runC i s R n = cyc (i n) (M.after i s n) := by simp [runC, h]
      have hE : entered (runC i s R) (n + 1) = entered (runC i s R) n ++
          (if (i n).in_offer = 1#1 ∧ (M.after i s n).st_n < 16#5 then [(i n).in_x] else []) := by
        simp only [entered, ec, cyc]; split <;> simp
      have hL : left (runC i s R) (n + 1) = left (runC i s R) n ++
          (if (i n).in_take = 1#1 ∧ (M.after i s n).st_n ≠ 0#5 then
            [(M.after i s n).st_mem_1.read (M.after i s n).st_rd] else []) := by
        simp only [left, ec, cyc]; split <;> simp
      obtain ⟨e16, e20, e24, e28, -, -, -⟩ := next_eq (i n) (M.after i s n) hr
      have en := n_next (i n) (M.after i s n) hr hI.2.1
      simp only [decide_eq_true_eq] at e16 e20 e28
      rw [M.after_succ, hE, hL]
      generalize hS : M.after i s n = S at *
      generalize hEl : entered (runC i s R) n = El at *
      generalize hLl : left (runC i s R) n = Ll at *
      simp only [M] at en e16 e20 e24 e28 ⊢
      have hnb := hI.2.1
      simp only [lt16, ne0] at en e16 e20 e28 ⊢
      refine ⟨step _ _ hr hI, ?_, ?_, ?_, by rw [e24]; exact hK, ?_⟩
      · rw [e16, hA]; split <;> simp [BitVec.ofNat_add]
      · rw [e20, hD]; split <;> simp [BitVec.ofNat_add]
      · rw [en]; split <;> split <;> simp <;> omega
      · intro hk1 hk2
        rw [e28]
        have hb : El.length ≤ Ll.length + 16 := by omega
        by_cases hpush : (i n).in_offer = 1#1 ∧ S.st_n.toNat < 16
        · rw [if_pos hpush] at hk1 hk2 ⊢
          rw [List.length_append, List.length_singleton] at hk1 hk2
          by_cases hke : k = El.length
          · subst hke
            have : S.st_flop_24 = S.st_flop_16 := by rw [hK, hA]
            rw [if_pos ⟨hpush, this⟩]
            simp
          · have hne : ¬ S.st_flop_24 = S.st_flop_16 := by
              rw [hK, hA]
              intro he
              have := congrArg BitVec.toNat he
              simp only [BitVec.toNat_ofNat] at this
              have : k < El.length := by omega
              omega
            rw [if_neg (fun h => hne h.2)]
            rw [List.getElem?_append_left (by omega)]
            exact hRec (by omega) (by omega)
        · rw [if_neg hpush] at hk1 hk2 ⊢
          rw [List.append_nil] at hk1 hk2 ⊢
          have hpush' : ¬((i n).in_offer = 1#1 ∧ S.st_n.toNat < 16 ∧ S.st_flop_24 = S.st_flop_16) :=
            fun h => hpush ⟨h.1, h.2.1⟩
          rw [if_neg (fun h => hpush h.1)]
          exact hRec hk1 hk2

open Pyrope.Tracker in
/-- **The FIFO in a memory delivers what it accepted, in order** (`Tracker.queue_eq`): on every run
from reset, the values that entered at `enq` are the values that left `deq` followed by the values
still owed. The claim `ensures[items](head == x)`, judged for the followed token, holds for every
value of the followed index (a run from a start state with that index shows the same cycles), and
that gives `Follow` for every `k`. -/
theorem queue (i : Nat → fifo16_in) (s : fifo16_state) {R : Nat} (hR : 0 < R)
    (hon : ∀ m, m < R → (i m).in_reset = 1#1) (hoff : ∀ m, R ≤ m → (i m).in_reset = 0#1) (n : Nat) :
    entered (runC i s R) n =
      left (runC i s R) n ++ (entered (runC i s R) n).drop (left (runC i s R) n).length := by
  have hsame : ∀ k, runC i { s with st_flop_24 := BitVec.ofNat 32 k } R = runC i s R := by
    intro k; funext m; simp only [runC]; split
    · exact cyc_design _ _ _ (design_after i { s with st_flop_24 := BitVec.ofNat 32 k } s rfl m)
    · rfl
  have hleave : ∀ (s' : fifo16_state) m v, (runC i s' R m).leave = some v →
      R ≤ m ∧ (M.after i s' m).st_n ≠ 0#5 ∧ v = (M.after i s' m).st_mem_1.read (M.after i s' m).st_rd := by
    intro s' m v hv
    by_cases hm : R ≤ m
    · simp only [runC, hm, if_true, cyc] at hv
      split at hv
      · rename_i hp; exact ⟨hm, hp.2, (Option.some.inj hv).symm⟩
      · cases hv
    · simp [runC, hm] at hv
  apply queue_eq
  · intro m v hv
    obtain ⟨hm, h0, -⟩ := hleave s m v hv
    obtain ⟨-, -, -, hN, -, -⟩ := run_inv i s hR hon hoff s.st_flop_24.toNat (by simp) m hm
    have : (M.after i s m).st_n.toNat ≠ 0 := by rw [← ne0]; exact h0
    simp only [entered, List.length_append]
    omega
  · intro k m v hv hl
    rw [← hsame k] at hv hl ⊢
    obtain ⟨hm, h0, hvv⟩ := hleave _ m v hv
    obtain ⟨hI, -, hD, hN, hK, hRec⟩ := run_inv i { s with st_flop_24 := BitVec.ofNat 32 k } hR hon hoff k rfl m hm
    have h0' : (M.after i { s with st_flop_24 := BitVec.ofNat 32 k } m).st_n.toNat ≠ 0 := by
      rw [← ne0]; exact h0
    have hb := hI.2.1
    rw [hl] at hD hN
    have hrec := hRec (by omega) (by omega)
    have hslot := hI.2.2.2 0 (by omega) (by rw [hK, hD]; simp)
    refine ⟨_, ?_, rfl⟩
    simp only [entered]
    rw [List.getElem?_append_left (by omega), hrec, hvv]
    simpa using hslot.symm

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : fifo16_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → FInv s → bit (fifo16_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) FInv hR hon hoff init
    step hb

end Fifo16Proof

open Fifo16Proof in
theorem «fifo16».«token».«items».«order» : Goals.«fifo16».«token».«items».«order» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open Fifo16Proof in
theorem «fifo16».«token».«items».«capacity» : Goals.«fifo16».«token».«items».«capacity» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.1)

open Fifo16Proof in
theorem «fifo16».«ensures».«data» : Goals.«fifo16».«ensures».«data» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2)
