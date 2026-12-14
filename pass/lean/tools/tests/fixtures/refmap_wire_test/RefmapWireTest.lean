/- The wire toy (tests/refmap_wire_test.sh): the producer wireA and the consumer wireB, wired by one
registered channel (A's v, d_lo, d_hi drive B's in_v, in_dlo, in_dhi; B's in_rdy drives A's rdy),
refine the wired product of their specs (`Check.refmap_wire1`), from the four verdicts sym_refmap
emitted: the two specs' facts and the two designs' refinements, F1 axioms on Lean literals.

What the statement asks of the leaf verdicts, and how this toy meets it:
- wire names in slots: A's `put` slot (`out:v&in:rdy`, presenting `out:d_lo,out:d_hi`) and B's `in`
  slot (`in:in_v&out:in_rdy`, taking `in:in_dlo,in:in_dhi`) name the two ends of the same wires
  (`slA_eq`, `slB_eq`, and `Wired`);
- slot order within a cycle: one wire, so each design's own order is kept (`wireEvs`);
- `asm` = the neighbour's guarantees: B's assumption `in in_dhi=0` is A's guarantee `active !d_hi`
  (A's map), carried by the wire (`hgB` below); A has no assumption.
-/
import SpecFA
import SpecFB
import WireA
import WireB
import HDLProof.Check.RefMapWire
open HDLProof HDLProof.Check HDLProof.Kit HDLProof.Sym Compiler Projection Projection.MemProjection

namespace RefmapWireTest
open RefMapF1

/-- A's start, B's start: the all-zero states the verdicts are about. -/
abbrev rA : RuntimeState := StateM.denote WireA.s0
abbrev rB : RuntimeState := StateM.denote WireB.s0

/-- The wire's end in A: the `put` slot (`out:v&in:rdy`, presenting `out:d_lo,out:d_hi`); outputs
v = 6, d_lo = 2, d_hi = 1 and input rdy = 1 in `wireA_io.json`. -/
def slA : SlotS :=
  { chan := 0, kind := .and (.nz (.out 6 false)) (.nz (.inp 1)), resp := [],
    obs := [{ port := .out 2 false, lo := 0, len := 3, guard := none },
            { port := .out 1 false, lo := 0, len := 1, guard := none }] }

/-- The wire's end in B: the `in` slot (`in:in_v&out:in_rdy`, taking `in:in_dlo,in:in_dhi`); inputs
in_v = 3, in_dlo = 2, in_dhi = 1 and output in_rdy = 0 in `wireB_io.json`. -/
def slB : SlotS :=
  { chan := 0, kind := .and (.nz (.inp 3)) (.nz (.out 0 false)), resp := [.inp 2, .inp 1], obs := [] }

theorem slA_eq : WireA.spec.slots[0]? = some slA := rfl
theorem slB_eq : WireB.spec.slots[0]? = some slB := rfl

/-- **The wiring of a run of the pair**, at every cycle: B's in_v, in_dlo, in_dhi carry A's v, d_lo,
d_hi, and A's rdy carries B's in_rdy (both registered outputs: a Moore boundary). -/
def Wired (insA insB : Nat → RuntimeInput) : Prop :=
  ∀ n, (insB n)[3]? = (refOut WireA.DI rA insA n)[6]?
    ∧ (insB n)[2]? = (refOut WireA.DI rA insA n)[2]?
    ∧ (insB n)[1]? = (refOut WireA.DI rA insA n)[1]?
    ∧ (insA n)[1]? = (refOut WireB.DI rB insB n)[0]?

theorem width_at {i : RuntimeInput} {ws : List Nat} (h : i.toList.map BV.width = ws) {k : Nat}
    {b : BV} (hb : i[k]? = some b) : ws[k]? = some b.width := by
  rw [← h, List.getElem?_map, Array.getElem?_toList, hb]
  rfl

/-- **The toy's wired product refines the wired product of its specs**, on every run of the pair
whose inputs have the declared widths and are wired as `Wired` says. No assumption is left: B's is
discharged by A's guarantee. -/
theorem toy_wired {insA insB : Nat → RuntimeInput}
    (hinsA : ∀ n, (insA n).toList.map BV.width = WireA.spec.inv.inW)
    (hinsB : ∀ n, (insB n).toList.map BV.width = WireB.spec.inv.inW)
    (hw : Wired insA insB) :
    (wireExec WireA.DI WireB.DI WireA.spec WireB.spec rA rB insA insB 0 0 slA).Refines
      (Theory.Spec.wire (specOf SpecFA.DS SpecFA.spec) (specOf SpecFB.DS SpecFB.spec) (wiring1 0 0)) := by
  -- A has no assumption
  have hgA : ∀ n, GoodR WireA.DI WireA.spec rA insA n := fun _ _ _ => rfl
  -- A's guarantee (its map's `active !d_hi`): output d_hi is 0 at every cycle
  have hact := active_all WireA.checked.passes hinsA hgA
  -- B's assumption `in in_dhi=0`: A's d_hi, through the wire
  have hgB : ∀ n, GoodR WireB.DI WireB.spec rB insB n := by
    intro n j _
    show asmBit _ _ none [(1, 0)] = true
    obtain ⟨b, hb, hv⟩ := propBit_zero (hact j (Nat.zero_le _))
    apply asmBit_inConst
    intro q hq
    simp only [List.mem_singleton] at hq
    subst hq
    exact ⟨b, by rw [(hw j).2.2.1, hb], hv⟩
  refine refmap_wire1 WireA.checked.passes WireB.checked.passes SpecFA.checked.passes ⟨rfl, rfl, rfl⟩
    SpecFB.checked.passes ⟨rfl, rfl, rfl⟩ hinsA hinsB hgA hgB rfl slA_eq slB_eq ?_ ?_
  · -- the two ends fire together: the same valid and ready
    intro n _
    obtain ⟨h1, -, -, h4⟩ := hw n
    simp only [slA, slB, BitE.bit, PortW.val, portsR]
    rw [h1, h4]
  · -- B's response words are A's observed words: the same wires, of the same widths
    intro n _ _
    obtain ⟨-, h2, h3, -⟩ := hw n
    have word : ∀ (k o len : Nat), (insB n)[k]? = (refOut WireA.DI rA insA n)[o]? →
        WireB.spec.inv.inW[k]? = some len →
        (((PortW.inp k).val (portsR WireB.DI rB insB n)).map bv_uint).getD 0
          = (ObsW.val (portsR WireA.DI rA insA n)
              { port := .out o false, lo := 0, len := len, guard := none }).getD 0 := by
      intro k o len hk hlen
      simp only [PortW.val, portsR]
      cases hb : (insB n)[k]? with
      | none =>
        rw [hb] at hk
        simp only [Option.map_none, Option.getD_none, ObsW.val, PortW.val, ← hk, Option.bind_eq_bind,
          Option.bind_none]
      | some b =>
        rw [hb] at hk
        have hwd := width_at (hinsB n) hb
        rw [hlen] at hwd
        cases Option.some.inj hwd
        have ho := obsW_whole (b := b) (p := .out o false)
          (C := { outs := refOut WireA.DI rA insA n, outsNext := refOut WireA.DI rA insA (n + 1),
                  ins := insA n }) (by simp only [PortW.val]; exact hk.symm)
        rw [ho]
        rfl
    have e2 := word 2 2 3 h2 rfl
    have e1 := word 1 1 1 h3 rfl
    simp only [respOf, portVals, obsOf, slA, slB, List.map_cons, List.map_nil]
    rw [e2, e1]

end RefmapWireTest

#print axioms RefmapWireTest.toy_wired
