/-
`Check.RefMapCausal` -- a verdict's assumption and guarantees, read over ports, in causal form.

A map with a causal part (`asm_port`, `guar` lines; `RefMapSpec.cz`) says what its assumption output
means over the design's ports, and what the design guarantees over its ports, both at every cycle
from the assumptions up to the cycle before (`runRefMapOf_sound_c`, `RefMapFactsC`). Here, in
`interpretDesign`'s semantics and for verdicts of any route (`RefMapPasses`):
- `portsPR`: the ports of cycle `n` and of the cycle before (at cycle 0, the cycle's own);
- `good_of_port`: when every cycle's input constants hold and the assumption's port formula holds
  at every cycle, every cycle meets the assumptions (`GoodR`), so every result about the verdict
  applies;
- `guar_causal`: at cycle `n`, every guarantee holds when the input constants held at the cycles up
  to `n` and the assumption's port formula at the cycles before `n` only. This is the form the
  circular assume-guarantee induction takes (`Theory.ag_induction`: "assume up to cycle n-1").

Mathlib-free.
-/
import HDLProof.Check.RefMapRef

open Projection
namespace HDLProof.Check
open HDLProof.Sym HDLProof.Kit Std.Tactic.BVDecide Projection.MemProjection Projection.Hw
  Projection.HwMem Compiler

/-- The ports of cycle `n` and of the cycle before, in `interpretDesign`'s semantics (at cycle 0,
the cycle's own). -/
def portsPR (DI : DesignCert) (r0 : RuntimeState) (ins : Nat → RuntimeInput) : Nat → PortsP
  | 0 => ⟨ins 0, refOut DI r0 ins 0, ins 0, refOut DI r0 ins 0⟩
  | n + 1 => ⟨ins (n + 1), refOut DI r0 ins (n + 1), ins n, refOut DI r0 ins n⟩

/-- A port read through `portsPR`: an input or output at the cycle, or at the one before (at cycle
0, the cycle itself: `0 - 1 = 0`). -/
theorem portsPR_inp (D : DesignCert) (r0 : RuntimeState) (ins : Nat → RuntimeInput) (n k : Nat)
    (b : Bool) : (PortP.inp k b).val (portsPR D r0 ins n) = (ins (if b then n - 1 else n))[k]? := by
  cases n <;> cases b <;> rfl

theorem portsPR_out (D : DesignCert) (r0 : RuntimeState) (ins : Nat → RuntimeInput) (n o : Nat)
    (b : Bool) : (PortP.out o b).val (portsPR D r0 ins n) = (refOut D r0 ins (if b then n - 1 else n))[o]? := by
  cases n <;> cases b <;> rfl

theorem portsPAt_ref {DI : DesignCert} {s0 : StateM} {ins : Nat → RuntimeInput}
    (hden : ∀ n, outM DI s0 ins n = refOut DI (StateM.denote s0) ins n) :
    ∀ n, portsPAt DI s0 ins n = portsPR DI (StateM.denote s0) ins n
  | 0 => by simp only [portsPAt, portsPR, hden]
  | n + 1 => by simp only [portsPAt, portsPR, hden]

/-- A causal map refines from cycle 0. -/
theorem causal_R0 {DI DS : DesignCert} {RI RS : Stepper} {sp : RefMapSpec} {s0 : StateM}
    {pfIB pfB : ByteArray} {pfIS pfS : List (List ByteArray)}
    (hchk : runRefMapOf DI DS RI RS sp s0 pfIB pfIS pfB pfS = true) {c : CausalS}
    (hcz : sp.cz = some c) : sp.R0 = 0 := by
  have h := (rm_parts hchk).2.1
  unfold sideRM at h
  simp only [Bool.and_eq_true, hcz, Option.isNone_some, Bool.false_or, beq_iff_eq] at h
  exact h.2

/-- The parts of a passed causal map: its facts, its causal facts, its reference trace, and `R0 = 0`. -/
theorem passesC_parts {DI DS : DesignCert} {sp : RefMapSpec} {s0 : StateM}
    (h : RefMapPasses DI DS sp s0) {c : CausalS} (hcz : sp.cz = some c) {ins : Nat → RuntimeInput}
    (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW) :
    RefMapFacts DI DS sp s0 ins ∧ RefMapFactsC DI sp s0 ins c
      ∧ (∀ n, outM DI s0 ins n = refOut DI (StateM.denote s0) ins n) ∧ sp.R0 = 0 := by
  obtain ⟨RI, RS, _, _, _, _, hrI, hAI, hrS, hAS, hc⟩ := h
  exact ⟨runRefMapOf_sound hrI hAI hrS hAS hc hins, runRefMapOf_sound_c hrI hAI hrS hAS hc hins hcz,
    rm_denote hrI hAI hc hins, causal_R0 hc hcz⟩

theorem asmBit_split (outs : Array BV) (i : RuntimeInput) (sp : RefMapSpec) :
    asmBit outs i sp.inv.asmOut sp.inv.asmIn = (asmOutBit outs sp.inv.asmOut && inAsmOK i sp.inv.asmIn) := by
  cases h : sp.inv.asmOut <;> simp [asmBit, asmOutBit]

section
variable {DI DS : DesignCert} {sp : RefMapSpec} {s0 : StateM} {c : CausalS}
  {ins : Nat → RuntimeInput}

/-- Up to cycle `m`: the input constants and the assumption's port formula at every cycle up to `m`
give the assumptions up to `m` and the active output at `m`. -/
theorem good_upto (hF : RefMapFacts DI DS sp s0 ins) (hC : RefMapFactsC DI sp s0 ins c)
    (hR0 : sp.R0 = 0) :
    ∀ m, (∀ j, j ≤ m → InOK sp (ins j)) → (∀ j, j ≤ m → c.asmF.bit (portsPAt DI s0 ins j) = true) →
      Good DI sp s0 ins m ∧ ActiveAt sp (outM DI s0 ins m) := by
  intro m
  induction m with
  | zero =>
    intro hin ha
    have hg0 : Good DI sp s0 ins 0 := by
      intro j hj
      have hj0 : j = 0 := by omega
      subst hj0
      rw [asmBit_split, (hC.zero (hin 0 (Nat.le_refl _))).1, ha 0 (Nat.le_refl _)]
      exact hin 0 (Nat.le_refl _)
    refine ⟨hg0, ?_⟩
    have := (hF.base (by rw [hR0]; exact hg0)).2.1
    rwa [hR0] at this
  | succ m ih =>
    intro hin ha
    obtain ⟨hg, hact⟩ := ih (fun j hj => hin j (by omega)) (fun j hj => ha j (by omega))
    have hs := hC.step m hg (hin (m + 1) (Nat.le_refl _)) hact
    have hg1 : Good DI sp s0 ins (m + 1) := by
      intro j hj
      rcases Nat.lt_or_ge j (m + 1) with h | h
      · exact hg j (by omega)
      · have : j = m + 1 := by omega
        subst this
        rw [asmBit_split, hs.1, ha (m + 1) (Nat.le_refl _)]
        exact hin (m + 1) (Nat.le_refl _)
    exact ⟨hg1, (hF.step m (by omega) hg1 hact).2.1⟩

end

/-- **A causal verdict's assumption, over ports.** When every cycle's input constants hold and the
assumption's port formula holds at every cycle, every cycle meets the map's assumptions. -/
theorem good_of_port {DI DS : DesignCert} {sp : RefMapSpec} {s0 : StateM} {c : CausalS}
    (hD : RefMapPasses DI DS sp s0) (hcz : sp.cz = some c) {ins : Nat → RuntimeInput}
    (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hin : ∀ n, InOK sp (ins n))
    (hA : ∀ n, c.asmF.bit (portsPR DI (StateM.denote s0) ins n) = true) :
    ∀ n, GoodR DI sp (StateM.denote s0) ins n := by
  obtain ⟨hF, hC, hd, hR0⟩ := passesC_parts hD hcz hins
  intro n
  have := (good_upto hF hC hR0 n (fun j _ => hin j)
    (fun j _ => by rw [portsPAt_ref hd]; exact hA j)).1
  exact (good_ref hd n).mp this

/-- **A causal verdict's guarantees, in causal form.** At cycle `n`, every guarantee holds when the
input constants held at the cycles up to `n` and the assumption's port formula at the cycles before
`n`. -/
theorem guar_causal {DI DS : DesignCert} {sp : RefMapSpec} {s0 : StateM} {c : CausalS}
    (hD : RefMapPasses DI DS sp s0) (hcz : sp.cz = some c) {ins : Nat → RuntimeInput}
    (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW) :
    ∀ n, (∀ j, j ≤ n → InOK sp (ins j)) →
      (∀ j, j < n → c.asmF.bit (portsPR DI (StateM.denote s0) ins j) = true) →
      ∀ g ∈ c.guarF, g.bit (portsPR DI (StateM.denote s0) ins n) = true := by
  obtain ⟨hF, hC, hd, hR0⟩ := passesC_parts hD hcz hins
  intro n hin ha g hg
  rw [← portsPAt_ref hd]
  cases n with
  | zero => exact (hC.zero (hin 0 (Nat.le_refl _))).2 g hg
  | succ m =>
    obtain ⟨hgm, hact⟩ := good_upto hF hC hR0 m (fun j hj => hin j (by omega))
      (fun j hj => by rw [portsPAt_ref hd]; exact ha j (by omega))
    exact (hC.step m hgm (hin (m + 1) (Nat.le_refl _)) hact).2 g hg

end HDLProof.Check
