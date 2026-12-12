/-
`Check.RefMapWire` -- two checked implementations wired by one channel refine the wired product of
their specs (theory extension 2 of the AXI automated-abstraction plan, on certificates).

Design A's slot `jA` (channel `slA.chan` of A's spec) and design B's slot `jB` (channel `slB.chan` of
B's spec) are the two ends of one wire from A to B: the same valid/ready handshake, A presenting the
word (its slot's observed words) and B receiving it (its slot's response words). A run of the pair
is any two input sequences under which the two ends fire together and B's response words are A's
observed words (`hfire`, `hword`: what wiring the ports gives).

- `wireEvs`: one cycle of the product: A's slots before `jA`, B's slots before `jB`, the wire (when
  it fires), A's slots after `jA`, B's slots after `jB`. Each design's own slot order is kept, so a
  single wire needs no further order condition; several wires need the same order on both sides
  (not covered here).
- `wireExec`: the product run: the pair of the two maps' states, and those events.
- **`refmap_wire1`**: from the two refinement-map verdicts and the two spec facts (any route),
  every cycle's assumptions of both designs, `hfire` and `hword`, the product run refines
  `Theory.Spec.wire` of the two specs' channel specs, joined at the wire.
- `goodR_of_ag`: the two designs' assumptions at every cycle, from guarantees that need only
  earlier assumptions (`Theory.ag_induction`).
- `goodR_of_inConst`: an assumption made only of constant input lines (`in <input>=<v>`) holds at a
  cycle where the wired inputs carry the neighbour's outputs and those outputs are the constants.

What the statement fixes for every leaf verdict: the wire's two slots name the same handshake and
the same words (`hfire`, `hword`, read off the ports' names), each side keeps its own slot order,
and each side's `asm` is discharged by the neighbour's guarantees (`goodR_of_ag`, `goodR_of_inConst`).
Mathlib-free.
-/
import HDLProof.Check.RefMapRef
import HDLProof.Theory.Wire

open Projection
namespace HDLProof.Check
open HDLProof.Sym HDLProof.Kit Std.Tactic.BVDecide Projection.MemProjection Projection.Hw
  Projection.HwMem Compiler

/-- One wire from A to B: A's channel `cA` presents the words, B's channel `cB` takes them as its
response, unchanged. No wire from B to A. -/
def wiring1 (cA cB : Nat) :
    Theory.Wiring Nat (List Int) (List Int) Nat (List Int) (List Int) Unit Empty where
  aOut _ := cA
  bIn _ := cB
  ab _ o := o
  bOut e := nomatch e
  aIn e := nomatch e
  ba e := nomatch e

/-- A product event of one wire. -/
abbrev PEv1 := Theory.Ev (Theory.PCh Nat Nat Unit Empty) (List Int × List Int)

/-- The product's events of one cycle: A's slots before the wire, B's slots before it, the wire
(when it fires), A's slots after it, B's slots after it. -/
def wireEvs (lA lB : List SlotS) (jA jB : Nat) (slA : SlotS) (CA CB : Ports) : List PEv1 :=
  Theory.liftA [] (evsL CA (lA.take jA))
    ++ (Theory.liftB [] (evsL CB (lB.take jB))
    ++ ((if slA.kind.bit CA then [(.ab (), (respOf CA slA, []))] else [])
    ++ (Theory.liftA [] (evsL CA (lA.drop (jA + 1)))
    ++ Theory.liftB [] (evsL CB (lB.drop (jB + 1))))))

/-- The wired product's run: the pair of the two maps' states, the merged slot events. -/
noncomputable def wireExec (DA DB : DesignCert) (spA spB : RefMapSpec) (rA rB : RuntimeState)
    (insA insB : Nat → RuntimeInput) (jA jB : Nat) (slA : SlotS) :
    Theory.Exec (StateM × StateM) (Theory.PCh Nat Nat Unit Empty) (List Int × List Int) where
  R0 := spA.R0
  arch n := (alphaSt spA (refOut DA rA insA n), alphaSt spB (refOut DB rB insB n))
  evs n := wireEvs spA.slots spB.slots jA jB slA (portsR DA rA insA n) (portsR DB rB insB n)

/-- A design's run in `interpretDesign`'s semantics, as a run of its spec. -/
noncomputable def execR (DI : DesignCert) (sp : RefMapSpec) (r0 : RuntimeState)
    (ins : Nat → RuntimeInput) : Theory.Exec StateM Nat (List Int) where
  R0 := sp.R0
  arch n := alphaSt sp (refOut DI r0 ins n)
  evs n := evsL (portsR DI r0 ins n) sp.slots

/-! ## Slot lists -/

theorem evsL_append (C : Ports) : ∀ (l1 l2 : List SlotS), evsL C (l1 ++ l2) = evsL C l1 ++ evsL C l2
  | [], _ => rfl
  | sl :: l1, l2 => by simp only [List.cons_append, evsL, evsL_append C l1 l2, List.append_assoc]

theorem obsL_append (C : Ports) : ∀ (l1 l2 : List SlotS), obsL C (l1 ++ l2) = obsL C l1 ++ obsL C l2
  | [], _ => rfl
  | sl :: l1, l2 => by simp only [List.cons_append, obsL, obsL_append C l1 l2, List.append_assoc]

theorem evsL_obsL_length (C : Ports) : ∀ (l : List SlotS), (evsL C l).length = (obsL C l).length
  | [] => rfl
  | sl :: l => by
    simp only [evsL, obsL, List.length_append, evsL_obsL_length C l]
    split <;> rfl

theorem annot_length {S C O R : Type} (sp : Theory.Spec S C O R) :
    ∀ (s : S) (u : List (Theory.Ev C R)), (sp.annot s u).length = u.length
  | _, [] => rfl
  | s, (c, r) :: u => by simp only [Theory.Spec.annot, List.length_cons, annot_length sp _ u]

/-- A slot list split at slot `j`. -/
theorem slots_split {l : List SlotS} {j : Nat} {sl : SlotS} (h : l[j]? = some sl) :
    l = l.take j ++ sl :: l.drop (j + 1) := by
  have hj : j < l.length := by
    rcases Nat.lt_or_ge j l.length with hj | hj
    · exact hj
    · rw [List.getElem?_eq_none hj] at h; cases h
  have he : l[j] = sl := by rw [List.getElem?_eq_getElem hj] at h; exact Option.some.inj h
  conv => lhs; rw [← List.take_append_drop j l]
  rw [List.drop_eq_getElem_cons hj, he]

/-- **What the fired wire slot presents** is the spec's word at the point of the cycle's chain where
it fires: the cycle's annotation (`cycle_run`) read at slot `j`. -/
theorem obs_at_slot {S : Type} {sp : Theory.Spec S Nat (List Int) (List Int)} {C : Ports} {σ : S}
    {l : List SlotS} {j : Nat} {sl : SlotS} (h : l[j]? = some sl)
    (hann : sp.annot σ (evsL C l) = obsL C l) (hf : sl.kind.bit C = true) :
    obsOf C sl = sp.out (sp.run σ (evsL C (l.take j))) sl.chan := by
  rw [slots_split h, evsL_append, obsL_append, Theory.Spec.annot_append] at hann
  have hl : (sp.annot σ (evsL C (l.take j))).length = (obsL C (l.take j)).length := by
    rw [annot_length, evsL_obsL_length]
  obtain ⟨-, h2⟩ := List.append_inj hann hl
  simp only [evsL, obsL, hf, ite_true, List.singleton_append, Theory.Spec.annot,
    List.cons.injEq, Prod.mk.injEq] at h2
  exact h2.1.2.1.symm

/-! ## The merged cycle projects onto the two designs' cycles -/

/-- **One merged cycle projects onto the two designs' cycles**, when the wire's two ends fire
together and B's response words are what A presents at that point of its chain. -/
theorem proj_wireEvs {SA SB : Type} (spA : Theory.Spec SA Nat (List Int) (List Int))
    (spB : Theory.Spec SB Nat (List Int) (List Int)) {lA lB : List SlotS} {jA jB : Nat}
    {slA slB : SlotS} (hslA : lA[jA]? = some slA) (hslB : lB[jB]? = some slB) (CA CB : Ports)
    (σA : SA) (σB : SB) (hfire : slB.kind.bit CB = slA.kind.bit CA)
    (hword : slA.kind.bit CA = true →
      respOf CB slB = spA.out (spA.run σA (evsL CA (lA.take jA))) slA.chan) :
    Theory.proj spA spB (wiring1 slA.chan slB.chan) (σA, σB) (wireEvs lA lB jA jB slA CA CB)
      = (evsL CA lA, evsL CB lB) := by
  have e1 := Theory.proj_liftA spA spB (wiring1 slA.chan slB.chan) ([] : List Int)
    (evsL CA (lA.take jA)) (σA, σB)
  have e2 := Theory.proj_liftB spA spB (wiring1 slA.chan slB.chan) ([] : List Int)
    (evsL CB (lB.take jB)) (spA.run σA (evsL CA (lA.take jA)), σB)
  have eA : evsL CA lA = evsL CA (lA.take jA) ++ (evsL CA [slA] ++ evsL CA (lA.drop (jA + 1))) := by
    conv => lhs; rw [slots_split hslA]
    rw [evsL_append, show slA :: lA.drop (jA + 1) = [slA] ++ lA.drop (jA + 1) from rfl, evsL_append]
  have eB : evsL CB lB = evsL CB (lB.take jB) ++ (evsL CB [slB] ++ evsL CB (lB.drop (jB + 1))) := by
    conv => lhs; rw [slots_split hslB]
    rw [evsL_append, show slB :: lB.drop (jB + 1) = [slB] ++ lB.drop (jB + 1) from rfl, evsL_append]
  rw [eA, eB]
  unfold wireEvs
  rw [Theory.proj_append, e1.1, e1.2]
  dsimp only
  rw [Theory.proj_append, e2.1, e2.2]
  dsimp only
  rw [Theory.proj_append]
  by_cases hf : slA.kind.bit CA = true
  · have hfB : slB.kind.bit CB = true := by rw [hfire]; exact hf
    simp only [hf, ite_true, evsL, hfB, List.append_nil]
    have e3 := Theory.proj_liftA spA spB (wiring1 slA.chan slB.chan) ([] : List Int)
      (evsL CA (lA.drop (jA + 1))) ((Theory.Spec.wire spA spB (wiring1 slA.chan slB.chan)).run
        (spA.run σA (evsL CA (lA.take jA)), spB.run σB (evsL CB (lB.take jB)))
        [(Theory.PCh.ab (), (respOf CA slA, []))])
    rw [Theory.proj_append, e3.1, e3.2]
    rw [(Theory.proj_liftB spA spB (wiring1 slA.chan slB.chan) ([] : List Int)
      (evsL CB (lB.drop (jB + 1))) _).1]
    simp only [Theory.proj, wiring1, List.nil_append, List.append_nil,
      List.cons_append, hword hf]
  · have hfB : slB.kind.bit CB = false := by rw [hfire]; simpa using hf
    have hf' : slA.kind.bit CA = false := by simpa using hf
    simp only [hf', Bool.false_eq_true, ite_false, evsL, hfB, List.nil_append, List.append_nil]
    have e3 := Theory.proj_liftA spA spB (wiring1 slA.chan slB.chan) ([] : List Int)
      (evsL CA (lA.drop (jA + 1))) ((Theory.Spec.wire spA spB (wiring1 slA.chan slB.chan)).run
        (spA.run σA (evsL CA (lA.take jA)), spB.run σB (evsL CB (lB.take jB))) [])
    rw [Theory.proj_append, e3.1, e3.2]
    rw [(Theory.proj_liftB spA spB (wiring1 slA.chan slB.chan) ([] : List Int)
      (evsL CB (lB.drop (jB + 1))) _).1]
    simp only [Theory.proj, List.nil_append, List.append_nil]

/-! ## The wired product of two checked designs -/

/-- A checked design's run, `execOf`, is its run in `interpretDesign`'s semantics. -/
theorem execOf_eq_R {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {ins : Nat → RuntimeInput}
    (hden : ∀ n, outM DI s0 ins n = refOut DI (StateM.denote s0) ins n) :
    execOf DI sp s0 ins = execR DI sp (StateM.denote s0) ins := by
  have hp : ∀ n, portsAt DI s0 ins n = portsR DI (StateM.denote s0) ins n := portsAt_ref hden
  simp only [execOf, execR, hden, hp]

/-- A checked design (any route) with its spec's facts: its run refines the spec's channel spec, and
every cycle's annotation is what its slots show, when every cycle meets its assumptions. -/
theorem execR_refines {DI DS : DesignCert} {sp spF : RefMapSpec} {s0 : StateM}
    (hD : RefMapPasses DI DS sp s0) (hF : SpecFactsPass DS spF) (hs : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n) :
    (execR DI sp (StateM.denote s0) ins).Refines (specOf DS sp)
    ∧ ∀ n, sp.R0 ≤ n → (specOf DS sp).annot (alphaSt sp (refOut DI (StateM.denote s0) ins n))
        (evsL (portsR DI (StateM.denote s0) ins n) sp.slots) = obsL (portsR DI (StateM.denote s0) ins n) sp.slots := by
  obtain ⟨hAS, hFD, hd⟩ := passes_parts hD hins
  obtain ⟨hside, hSF⟩ := specFacts_pass hF hs
  obtain ⟨hX, hann⟩ := execOf_refines hAS hside hSF hFD (fun n => (good_ref hd n).mpr (hg n))
  rw [execOf_eq_R hd] at hX
  refine ⟨hX, fun n hn => ?_⟩
  have := hann n hn
  rw [hd n, portsAt_ref hd n] at this
  exact this

/-- `execR_refines` from the Moore-only spec facts (`SpecFactsMPass`: a spec that is not confluent,
such as a memory): the run refines the spec's channel spec, and every cycle's annotation is what its
slots show. -/
theorem execR_refines_m {DI DS : DesignCert} {sp spF : RefMapSpec} {s0 : StateM}
    (hD : RefMapPasses DI DS sp s0) (hF : SpecFactsMPass DS spF) (hs : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n) :
    (execR DI sp (StateM.denote s0) ins).Refines (specOf DS sp)
    ∧ ∀ n, sp.R0 ≤ n → (specOf DS sp).annot (alphaSt sp (refOut DI (StateM.denote s0) ins n))
        (evsL (portsR DI (StateM.denote s0) ins n) sp.slots) = obsL (portsR DI (StateM.denote s0) ins n) sp.slots := by
  obtain ⟨hAS, hFD, hd⟩ := passes_parts hD hins
  obtain ⟨hside, hSF⟩ := specFactsM_pass hF hs
  obtain ⟨hX, hann⟩ := execOf_refines_m hAS hside hSF hFD (fun n => (good_ref hd n).mpr (hg n))
  rw [execOf_eq_R hd] at hX
  refine ⟨hX, fun n hn => ?_⟩
  have := hann n hn
  rw [hd n, portsAt_ref hd n] at this
  exact this

/-- **Two checked designs wired by one channel refine the wired product of their specs.** Design A
refines spec certificate `DSA` (map `spA`) and B refines `DSB` (map `spB`), each verdict on any
route, each spec with its facts (on its own map `spFA`, `spFB`). The inputs `insA`, `insB` are a run
of the pair: every cycle meets both designs' assumptions, A's slot `jA` and B's slot `jB` fire
together (`hfire`), and when they fire B's response words are A's observed words (`hword`). Then
the product run (`wireExec`: the pair of the two maps' states, the slots merged around the wire)
refines `Theory.Spec.wire` of the two specs' channel specs, joined at the wire, on every cycle from
`R0` on. -/
theorem refmap_wire1 {DA DSA DB DSB : DesignCert} {spA spB spFA spFB : RefMapSpec} {s0A s0B : StateM}
    (hA : RefMapPasses DA DSA spA s0A) (hB : RefMapPasses DB DSB spB s0B)
    (hFA : SpecFactsPass DSA spFA) (hsA : SameSpec spFA spA)
    (hFB : SpecFactsPass DSB spFB) (hsB : SameSpec spFB spB)
    {insA insB : Nat → RuntimeInput}
    (hinsA : ∀ n, (insA n).toList.map BV.width = spA.inv.inW)
    (hinsB : ∀ n, (insB n).toList.map BV.width = spB.inv.inW)
    (hgA : ∀ n, GoodR DA spA (StateM.denote s0A) insA n)
    (hgB : ∀ n, GoodR DB spB (StateM.denote s0B) insB n)
    (hR0 : spB.R0 = spA.R0) {jA jB : Nat} {slA slB : SlotS}
    (hslA : spA.slots[jA]? = some slA) (hslB : spB.slots[jB]? = some slB)
    (hfire : ∀ n, spA.R0 ≤ n → slB.kind.bit (portsR DB (StateM.denote s0B) insB n)
      = slA.kind.bit (portsR DA (StateM.denote s0A) insA n))
    (hword : ∀ n, spA.R0 ≤ n → slA.kind.bit (portsR DA (StateM.denote s0A) insA n) = true →
      respOf (portsR DB (StateM.denote s0B) insB n) slB = obsOf (portsR DA (StateM.denote s0A) insA n) slA) :
    (wireExec DA DB spA spB (StateM.denote s0A) (StateM.denote s0B) insA insB jA jB slA).Refines
      (Theory.Spec.wire (specOf DSA spFA) (specOf DSB spFB) (wiring1 slA.chan slB.chan)) := by
  rw [specOf_same hsA, specOf_same hsB]
  obtain ⟨hXA, hannA⟩ := execR_refines hA hFA hsA hinsA hgA
  obtain ⟨hXB, -⟩ := execR_refines hB hFB hsB hinsB hgB
  refine Theory.Exec.wire_refines (XA := execR DA spA (StateM.denote s0A) insA)
    (XB := execR DB spB (StateM.denote s0B) insB) hXA hXB rfl hR0 (fun _ _ => rfl) ?_
  intro n hn
  refine proj_wireEvs _ _ hslA hslB _ _ _ _ (hfire n hn) (fun hf => ?_)
  rw [hword n hn hf]
  exact obs_at_slot hslA (hannA n hn) hf

/-! ## The assumptions, from the neighbours' guarantees -/

/-- **Both designs' assumptions at every cycle** (`GoodR`), by `Theory.ag_induction`: each design's
guarantee at cycle `n` needs its assumptions only before `n`, and each design's assumption at `n`
follows from its neighbour's guarantee at `n` and the outer environment's `EA n`, `EB n`. -/
theorem goodR_of_ag {DA DB : DesignCert} {spA spB : RefMapSpec} {rA rB : RuntimeState}
    {insA insB : Nat → RuntimeInput} {GA GB EA EB : Nat → Prop}
    (hgA : ∀ n, (∀ j, j < n → asmBit (refOut DA rA insA j) (insA j) spA.inv.asmOut spA.inv.asmIn = true) → GA n)
    (hgB : ∀ n, (∀ j, j < n → asmBit (refOut DB rB insB j) (insB j) spB.inv.asmOut spB.inv.asmIn = true) → GB n)
    (hwA : ∀ n, GB n → EA n → asmBit (refOut DA rA insA n) (insA n) spA.inv.asmOut spA.inv.asmIn = true)
    (hwB : ∀ n, GA n → EB n → asmBit (refOut DB rB insB n) (insB n) spB.inv.asmOut spB.inv.asmIn = true)
    (hE : ∀ n, EA n ∧ EB n) :
    (∀ n, GoodR DA spA rA insA n) ∧ ∀ n, GoodR DB spB rB insB n := by
  have h := Theory.ag_induction hgA hgB hwA hwB hE
  exact ⟨fun _ j _ => (h j).1, fun _ j _ => (h j).2⟩

/-- An assumption made only of constant input lines (`in <input>=<v>`, no `asm` output) holds at a
cycle where each constrained input carries a word whose value is the constant. -/
theorem asmBit_inConst {outs : Array BV} {i : RuntimeInput} {asmIn : List (Nat × Int)}
    (h : ∀ q ∈ asmIn, ∃ b, i[q.1]? = some b ∧ bv_uint b = q.2) : asmBit outs i none asmIn = true := by
  simp only [asmBit, inAsmOK, Bool.true_and, List.all_eq_true]
  intro q hq
  obtain ⟨b, hb, hv⟩ := h q hq
  rw [hb]
  simp [hv]

/-! ## Guarantees a verdict gives, and port words -/

/-- **A verdict's `active` output is a guarantee**: on every run that meets the assumptions, the
`active` line holds at every cycle from `R0` on. -/
theorem active_all {DI DS : DesignCert} {sp : RefMapSpec} {s0 : StateM}
    (hD : RefMapPasses DI DS sp s0) {ins : Nat → RuntimeInput}
    (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n) :
    ∀ n, sp.R0 ≤ n → ActiveAt sp (refOut DI (StateM.denote s0) ins n) := by
  obtain ⟨-, hFD, hd⟩ := passes_parts hD hins
  intro n hn
  have := (cycles_of hFD (fun n => (good_ref hd n).mpr (hg n)) (n - sp.R0)).1
  rw [show sp.R0 + (n - sp.R0) = n by omega, hd] at this
  exact this

/-- An output that a `!<output>` line says is zero carries the value 0. -/
theorem propBit_zero {outs : Array BV} {o : Nat} (h : propBit outs { out := o, nz := false } = true) :
    ∃ b, outs[o]? = some b ∧ bv_uint b = 0 := by
  unfold propBit at h
  cases hb : outs[o]? with
  | none => rw [hb] at h; cases h
  | some b =>
    rw [hb] at h
    refine ⟨b, rfl, ?_⟩
    simp only [bv_nonzero, beq_iff_eq] at h
    simpa using h

/-- A whole port, observed with no guard, reads its value when its width is the word's. -/
theorem obsW_whole {C : Ports} {p : PortW} {b : BV} (hp : p.val C = some b) :
    ObsW.val C { port := p, lo := 0, len := b.width, guard := none } = some (bv_uint b) := by
  simp only [ObsW.val, hp, Option.bind_eq_bind, Option.bind_some, sliceBits, Option.pure_def,
    Option.some.injEq]
  have h0 := bv_uint_nonneg' b
  have h1 := bv_uint_lt' b
  have hlt : (bv_uint b).toNat < 2 ^ b.width := by
    have : ((bv_uint b).toNat : Int) < ((2 ^ b.width : Nat) : Int) := by
      rw [Int.toNat_of_nonneg h0]; exact_mod_cast h1
    exact_mod_cast this
  simp only [BV.bits, BitVec.extractLsb'_toNat, BitVec.toNat_ofNat, Nat.shiftRight_zero,
    Nat.mod_eq_of_lt hlt]
  exact Int.toNat_of_nonneg h0

end HDLProof.Check
