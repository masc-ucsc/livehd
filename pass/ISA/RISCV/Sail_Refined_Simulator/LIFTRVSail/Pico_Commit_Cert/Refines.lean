/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# C_pico is the `pico` profile's commit spec (LIFT milestone M3c)

`refines : SpecRefines PicoCommit.spec (specOf cpDesignCert sp) (fun _ => True)`: every event of the
commit spec (`LIFT.Commit.spec PicoCommit.sem`) is one event of C_pico's certificate, from the encoded
state (`encode`) to the encoding of the spec's next state, presenting `Obs.ints` of what the spec
presents and taking the response word. With `S_en`, the certificate allows an event exactly when the
spec does (not halted). So on encoded states C_pico's channel spec IS the commit spec.

The chain: `F.correct` (`TV.lean`, translation validation: the reified step is `interpretDesign`'s);
`step_eq` (`Step.lean`, generated: the reified step on encoded states is the bit-vector model);
`wiresOK` (`Agree.lean`: the access and retirement wires are the profile's, by the decoder's cases);
`out_ok`, `out_words`, `next_fields` (`Out.lean`: the outputs and the next flops, phase by phase).

The two facts `specOf` needs of a certificate, `admitsWB` and `specSideOK`, are hypotheses, as in
pico_proofs' `SL.refines_S`: the spec facts' verdict of C_pico gives both (`specFacts_pass`).
Kernel-only.
-/
import LIFTRVSail.Pico_Commit_Cert.Agree
import HDLProof.Check.RefMapCompose
import HDLProof.Theory.Compose

set_option maxRecDepth 100000
set_option maxHeartbeats 0

namespace LIFTRVSail.PicoCP

open Compiler Projection Projection.MemProjection Projection.Hw Projection.HwMem OpSpec HDLProof
  HDLProof.Check HDLProof.Sym HDLProof.Kit LIFT LIFT.Commit LIFTRVSail.Pico LIFTRVSail.PicoCommit

/-- C_pico's certificate. -/
abbrev DS : DesignCert := cpDesignCert

/-- C_pico's channel `c`: no select; the response on input 1 (`rsp`); allowed when output 0 (`ok`) is
set; presents outputs 1..5 (`tag`, `o1`..`o4`). -/
def chC : ChanS where
  sel := []
  respIn := [1]
  allow := { out := 0, nz := true }
  obsOut := [1, 2, 3, 4, 5]
  rank := none

/-- The widths of C_pico's 35 flops. -/
def fws : List Nat := 2 :: List.replicate 34 32

/-- C_pico's channel, inputs and state shape, as its spec facts' verdict declares them (only these
three fields enter `specOf`: `SameSpec`). -/
def sp : RefMapSpec where
  inv := { conjs := [], hyps := [], split := [], asmOut := none, asmIn := [], fuel := 902, inW := [1, 32],
           L := { fws := fws, mds := [] } }
  R0 := 1
  active := none
  alpha := List.replicate 35 0
  init := List.replicate 35 .free
  chans := [chC]
  slots := []
  reqs := []
  groups := (List.range 35).map fun k => [k]
  hyps := []
  split := none
  fuelS := 902
  specInW := [1, 32]
  LS := { fws := fws, mds := [] }

/-- A commit spec event as C_pico's event: channel 0, the response word. -/
def dec (_s : St ArchSt 32 32) : Theory.Ev Unit (BitVec 32) → List (Theory.Ev Nat (List Int))
  | ((), r) => [(0, [(r.toNat : Int)])]

theorem specSt (s : St ArchSt 32 32) : SpecSt sp (encode s) := ⟨rfl, rfl⟩

theorem specIn_rv (rv : BitVec 32) : specIn sp.specInW chC [(rv.toNat : Int)] = input rv := rfl
theorem specIn_nil : specIn sp.specInW chC [] = input 0#32 := rfl

theorem outs_denote (r : StateM.ResultM) : r.outputs = r.denote.outputs := rfl
theorem flops_denote (r : StateM.ResultM) : r.nextState.flops = r.denote.nextState.flops := rfl

/-- The certificate's result on an encoded state, by the memory route, is the bit-vector model's. -/
theorem res (hA : admitsWB DS = true) (hside : specSideOK DS sp = true) (s : St ArchSt 32 32)
    (rs : List Int) (rv : BitVec 32) (hin : specIn sp.specInW chC rs = input rv) :
    (specRes DS sp (encode s) chC rs).outputs = outs s rv ∧
    (specRes DS sp (encode s) chC rs).nextState.flops = nexts s rv := by
  have h := (resM_spec hA (spec_runtime hside (specSt s) chC rs)).2.1
  have e : interpretDesign DS (edgesAll DS) (specIn sp.specInW chC rs) (StateM.denote (encode s))
      = { outputs := outs s rv, nextState := { flops := nexts s rv, mems := #[] } } := by
    rw [hin, ← F.correct]; exact step_eq s rv
  have h2 := h.trans e
  have hres : specRes DS sp (encode s) chC rs
      = resM DS (edgesAll DS) (specIn sp.specInW chC rs) (encode s) := rfl
  rw [hres, outs_denote, flops_denote, h2]
  exact ⟨rfl, rfl⟩

theorem en0 (D : DesignCert) (σ : StateM) :
    (specOf D sp).en σ 0 = propBit (specRes D sp σ chC []).outputs chC.allow := rfl
theorem δ0 (D : DesignCert) (σ : StateM) (rs : List Int) :
    (specOf D sp).δ σ 0 rs = normSt (specRes D sp σ chC rs).nextState 35 := rfl
theorem out0 (D : DesignCert) (σ : StateM) :
    (specOf D sp).out σ 0 = outVals (specRes D sp σ chC []).outputs chC.obsOut := rfl
theorem normSt_eq (σ : StateM) : normSt σ 35 = flopSt ((σ.flops.toList.take 35).map normBV) := rfl

theorem bv_nonzero_ofBool (b : Bool) : bv_nonzero (enc (BitVec.ofBool b)) = b := by
  cases b <;> rfl

theorem uint_enc {w : Nat} (x : BitVec w) : bv_uint (enc x) = (x.toNat : Int) := bv_uint_enc x

theorem normBV_enc {w : Nat} (x : BitVec w) : normBV (enc x) = enc x := by
  rw [normBV, bv_uint_enc]; rfl

/-- The certificate allows an event exactly when the commit spec does (it is not halted). -/
theorem S_en (hA : admitsWB DS = true) (hside : specSideOK DS sp = true) (s : St ArchSt 32 32) :
    (specOf DS sp).en (encode s) 0 = (PicoCommit.spec).en s () := by
  rw [en0, (res hA hside s [] 0#32 specIn_nil).1]
  show (bv_nonzero (enc (v515 s 0#32)) == true) = (s.ph != .halt)
  rw [out_ok, bv_nonzero_ofBool]; cases s.ph <;> rfl

theorem toNat_setWidth32 {w : Nat} (x : BitVec w) (h : w ≤ 32) : (x.setWidth 32).toNat = x.toNat := by
  rw [BitVec.toNat_setWidth]
  apply Nat.mod_eq_of_lt
  exact Nat.lt_of_lt_of_le x.isLt (Nat.pow_le_pow_right (by decide) h)

/-- What an allowed event presents: `Obs.ints` of the commit spec's observation. -/
theorem S_out (hA : admitsWB DS = true) (hside : specSideOK DS sp = true) (s : St ArchSt 32 32)
    (hw : WiresOK s 0#32) (h : s.ph ≠ .halt) :
    (specOf DS sp).out (encode s) 0 = ((PicoCommit.spec).out s ()).ints := by
  rw [out0, (res hA hside s [] 0#32 specIn_nil).1]
  obtain ⟨hf, hm, hx⟩ := out_words s 0#32 hw
  cases hp : s.ph with
  | halt => exact absurd hp h
  | fetch =>
    obtain ⟨h1, h2, h3, h4⟩ := hf hp
    simp [outVals, chC, outs, uint_enc, h1, h2, h3, h4, hp, phCode, PicoCommit.spec, LIFT.Commit.spec, Obs.ints, sem]
  | mem =>
    obtain ⟨h1, h2, h3, h4⟩ := hm hp
    simp [outVals, chC, outs, uint_enc, h1, h2, h3, h4, hp, phCode, PicoCommit.spec, LIFT.Commit.spec, Obs.ints]
    have := (sem.acc s.a s.insn).rmask.isLt
    have := (sem.acc s.a s.insn).wmask.isLt
    omega
  | wb =>
    obtain ⟨h1, h2, h3, h4⟩ := hx hp
    simp [outVals, chC, outs, uint_enc, h1, h2, h3, h4, hp, phCode, PicoCommit.spec, LIFT.Commit.spec,
      Obs.ints, toNat_setWidth32 _ (by decide : 5 ≤ 32), toNat_setWidth32 _ (by decide : 1 ≤ 32)]

/-- An allowed event with response `rv` steps the encoded state to the encoding of the commit spec's
next state. -/
theorem S_δ (hA : admitsWB DS = true) (hside : specSideOK DS sp = true) (s : St ArchSt 32 32)
    (rv : BitVec 32) (hw : WiresOK s rv) (h : s.ph ≠ .halt) :
    (specOf DS sp).δ (encode s) 0 [(rv.toNat : Int)] = encode ((PicoCommit.spec).δ s () rv) := by
  rw [δ0, normSt_eq, (res hA hside s [(rv.toNat : Int)] rv (specIn_rv rv)).2]
  obtain ⟨h1, h2, h3, h4, hx⟩ := next_fields s rv hw h
  simp only [nexts, Array.toList, List.take, List.map, normBV_enc, encode, flops, h1, h2, h3, h4]
  simp only [hx]

theorem run1 {S C O R : Type} (sp : HDLProof.Theory.Spec S C O R) (s : S) (c : C) (r : R) :
    sp.run s [(c, r)] = sp.δ s c r := rfl
theorem valid1 {S C O R : Type} (sp : HDLProof.Theory.Spec S C O R) (s : S) (c : C) (r : R)
    (h : sp.en s c = true) : sp.Valid s [(c, r)] := ⟨h, trivial⟩

/-- **C_pico refines the `pico` profile's commit spec** (milestone M3c), event by event: each commit
spec event with response `r` is C_pico's channel-0 event with response `r`, allowed when the spec
allows it, ending in the encoding of the spec's next state. Given the wires' agreement (`hw`,
`Agree.lean`'s `wiresOK`) and the certificate's two side facts. -/
def refines (hA : admitsWB DS = true) (hside : specSideOK DS sp = true) (hw : ∀ s rv, WiresOK s rv) :
    HDLProof.Theory.SpecRefines PicoCommit.spec (specOf DS sp) (fun _ => True) where
  π := encode
  dec := dec
  pres := fun _ _ _ _ _ => trivial
  step := fun s c r _ hen => by
    have hh : s.ph ≠ .halt := by
      intro hp; simp [PicoCommit.spec, LIFT.Commit.spec, hp] at hen
    refine ⟨valid1 _ _ _ _ ?_, ?_⟩
    · rw [S_en hA hside]; exact hen
    · rw [show dec s (c, r) = [(0, [(r.toNat : Int)])] from rfl, run1, S_δ hA hside s r (hw s r) hh]

/-- Each commit spec event is one C_pico event presenting `Obs.ints` of what it presents and taking
the response word (`rsInts`). -/
theorem oneToOne (hA : admitsWB DS = true) (hside : specSideOK DS sp = true) (hw : ∀ s rv, WiresOK s rv) :
    (refines hA hside hw).OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r) where
  dec _ _ _ _ _ := rfl
  out s c _ hen := by
    have hh : s.ph ≠ .halt := by
      intro hp; simp [PicoCommit.spec, LIFT.Commit.spec, hp] at hen
    exact S_out hA hside s (hw s 0#32) hh

/-- **C_pico is the `pico` profile's commit spec** (milestone M3c): `refines` with the wires' agreement
proved (`wiresOK`). -/
def refinesP (hA : admitsWB DS = true) (hside : specSideOK DS sp = true) :
    HDLProof.Theory.SpecRefines PicoCommit.spec (specOf DS sp) (fun _ => True) :=
  refines hA hside wiresOK

theorem oneToOneP (hA : admitsWB DS = true) (hside : specSideOK DS sp = true) :
    (refinesP hA hside).OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r) :=
  oneToOne hA hside wiresOK

/-- On every state that is not halted, C_pico's channel spec is the commit spec: the same events
allowed (`S_en`), the same words presented, the same next state. -/
theorem cert_eq_spec (hA : admitsWB DS = true) (hside : specSideOK DS sp = true) (s : St ArchSt 32 32)
    (h : s.ph ≠ .halt) :
    (specOf DS sp).en (encode s) 0 = (PicoCommit.spec).en s () ∧
    (specOf DS sp).out (encode s) 0 = ((PicoCommit.spec).out s ()).ints ∧
    ∀ rv : BitVec 32, (specOf DS sp).δ (encode s) 0 [(rv.toNat : Int)] = encode ((PicoCommit.spec).δ s () rv) :=
  ⟨S_en hA hside s, S_out hA hside s (wiresOK s 0#32) h, fun rv => S_δ hA hside s rv (wiresOK s rv) h⟩

end LIFTRVSail.PicoCP
