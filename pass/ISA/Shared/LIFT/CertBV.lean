/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# A certificate's reified step read as bit vectors (LIFT milestone M3c)

The base of a certificate's bit-vector model, the scheme of pico_proofs' S.B (LIFT M3b, R1-L2: S's
`SB/Base.lean`, by the same authors, here made generic). A certificate's step reified by LiveHD's
reifier (`reify_design_chunked`, `prove_reified_chunked`: `F.correct : F e i st = interpretDesign D e i
st`) runs compiled bindings over a slot environment (`runBindings`). This module reads that
environment as bit vectors: slot `r` holds `φ r`, and every binding's value is `enc` of a bit-vector
expression of the slots it reads (its operator's `OpSpec` meaning).

- `Ag φ c n`: the environment `c` holds `φ 0 .. φ (n-1)`.
- `BindOK φ n b`: binding `b`, evaluated in any environment that holds `φ` below `n`, gives `φ n`.
- `SegOK φ n bs`: every binding of `bs` is `BindOK` at its slot; `ag_run` then runs them.
- `bind_*`: one lemma per operator form: from the operands' bit vectors, the binding's value.
- `ag_src`, `ag_pre`, `src_*`, `flopNextV_fire`: the sources, the reifier's segments, the flops.

`commit_cert/certgen.py` writes, for a certificate it writes, the model (one definition per node),
one `BindOK` fact per binding and the step theorem from these. Needs Mathlib (the reifier): built
by lake, by name.
-/
import LeanSemanticPrimitives.Compiler.ReifyProof
import LeanSemanticPrimitives.Translation.OpSpec
import HDLProof.Sym.Trace
import LIFT.CertBVDefs

namespace LIFT.CertBV
open Compiler Compiler.Residual OpSpec

/-- The environment `c` holds `φ 0 .. φ (n-1)`. -/
def Ag (φ : Nat → CertVal) (c : SlotEnv) (n : Nat) : Prop :=
  c.size = n ∧ ∀ r, r < n → getElem? c r = some (φ r)

theorem ag_push {φ : Nat → CertVal} {c : SlotEnv} {n : Nat} {v : CertVal} (h : Ag φ c n)
    (hv : v = φ n) : Ag φ (c.push v) (n + 1) := by
  obtain ⟨hs, hr⟩ := h
  refine ⟨by simp [hs], fun r hr' => ?_⟩
  rw [Array.getElem?_push]
  by_cases hrn : r = n
  · subst hrn; simp [hs, hv]
  · have : r < n := by omega
    simp [hs, hrn, hr r this]

theorem ag_ref {φ : Nat → CertVal} {c : SlotEnv} {n r : Nat} (h : Ag φ c n) (hr : r < n) :
    refBV c r = (φ r).asBV := by
  unfold refBV denoteRef
  rw [h.2 r hr]; rfl

/-- Binding `b` gives `φ n` in every environment that holds `φ` below `n`. -/
def BindOK (φ : Nat → CertVal) (n : Nat) (b : ResidualBinding) : Prop :=
  ∀ e, Ag φ e n → denoteExpr e b.rhs = φ n

def SegOK (φ : Nat → CertVal) : Nat → List ResidualBinding → Prop
  | _, [] => True
  | n, b :: bs => BindOK φ n b ∧ SegOK φ (n + 1) bs

theorem ag_run {φ : Nat → CertVal} :
    ∀ (bs : List ResidualBinding) (c : SlotEnv) (n : Nat), Ag φ c n → SegOK φ n bs →
      Ag φ (runBindings bs c) (n + bs.length)
  | [], _, _, h, _ => h
  | b :: bs, c, n, h, ⟨hb, hbs⟩ => by
    have h1 := ag_push h (hb c h)
    have := ag_run bs _ _ h1 hbs
    simp only [runBindings, List.length_cons]
    rw [show n + (bs.length + 1) = n + 1 + bs.length by omega]
    exact this

/-- The sources: a list whose `k`-th entry is `φ (n + k)`. -/
def SrcOK (φ : Nat → CertVal) : Nat → List CertVal → Prop
  | _, [] => True
  | n, v :: vs => v = φ n ∧ SrcOK φ (n + 1) vs

theorem ag_ofList {φ : Nat → CertVal} :
    ∀ (l : List CertVal) (pre : Array CertVal), Ag φ pre pre.size → SrcOK φ pre.size l →
      Ag φ (pre ++ l.toArray) (pre.size + l.length)
  | [], pre, h, _ => by simpa using h
  | v :: vs, pre, h, ⟨hv, hvs⟩ => by
    have h1 := ag_push h hv
    have hsz : (pre.push v).size = pre.size + 1 := by simp
    have := ag_ofList vs (pre.push v) (hsz ▸ h1) (hsz ▸ hvs)
    rw [hsz] at this
    have e : pre ++ (v :: vs).toArray = pre.push v ++ vs.toArray := by
      apply Array.ext'; simp
    rw [e, List.length_cons, show pre.size + (vs.length + 1) = pre.size + 1 + vs.length by omega]
    exact this

theorem ag_sources {φ : Nat → CertVal} (l : List CertVal) (h : SrcOK φ 0 l) :
    Ag φ l.toArray l.length := by
  have := ag_ofList (φ := φ) l #[] ⟨rfl, fun r hr => absurd hr (Nat.not_lt_zero r)⟩ h
  simpa using this

/-! ## One lemma per operator form

Each takes the operand slots (below `n`), the bit vectors `φ` holds there (`hA` ...), and the
bit vector `φ n` holds (`hn`), which must be the operator's `OpSpec` meaning. -/

section
variable {φ : Nat → CertVal} {n : Nat}

theorem refBVs_two {e : SlotEnv} {a b : Nat} (he : Ag φ e n) (ha : a < n) (hb : b < n) :
    refBVs e #[a, b] = [(φ a).asBV, (φ b).asBV] := by
  simp [refBVs, ag_ref he ha, ag_ref he hb]

theorem refBVs_list {e : SlotEnv} (he : Ag φ e n) :
    ∀ (xs : List Nat), (∀ a ∈ xs, a < n) → xs.map (refBV e) = xs.map (fun a => (φ a).asBV)
  | [], _ => rfl
  | a :: xs, h => by
    simp only [List.map_cons]
    rw [ag_ref he (h a (List.mem_cons_self ..)), refBVs_list he xs (fun x hx => h x (List.mem_cons_of_mem _ hx))]

/-- The operands of an n-ary operator, as `(width, bit vector)` pairs. -/
theorem refBVs_sigma {e : SlotEnv} (he : Ag φ e n) {xs : Array Nat}
    {args : List (Σ k, BitVec k)} (hlt : xs.toList.all (· < n) = true)
    (hargs : xs.toList.map φ = args.map (fun p => CertVal.bv (encS p))) :
    refBVs e xs = args.map encS := by
  unfold refBVs
  rw [refBVs_list he xs.toList (fun a ha => by simpa using List.all_eq_true.mp hlt a ha)]
  have : xs.toList.map (fun a => (φ a).asBV) = (xs.toList.map φ).map CertVal.asBV := by simp
  rw [this, hargs]; simp [CertVal.asBV]

theorem bind_redor {w wa : Nat} {a : Nat} {A : BitVec wa} (ha : a < n) (hA : φ a = .bv (enc A))
    (hn : φ n = .bv (enc ((BitVec.ofBool (decide (A ≠ 0#wa))).setWidth w))) :
    BindOK φ n ⟨.bv w, .rredOr w #[a]⟩ := by
  intro e he
  have h1 : refBVs e #[a] = [⟨wa, A⟩].map encS := by
    simp [refBVs, ag_ref he ha, hA, CertVal.asBV, encS]
  simp only [denoteExpr, h1, rredOrV_correct, eval_op_spec, ror_spec, hn]
  simp

theorem bind_eq {w k : Nat} {a b : Nat} {A B : BitVec k} (ha : a < n) (hb : b < n)
    (hA : φ a = .bv (enc A)) (hB : φ b = .bv (enc B))
    (hn : φ n = .bv (enc ((BitVec.ofBool (decide (A = B))).setWidth w))) :
    BindOK φ n ⟨.bv w, .req w #[a, b]⟩ := by
  intro e he
  simp only [denoteExpr, refBVs_two he ha hb, hA, hB, CertVal.asBV, reqV_correct, eval_op_spec,
    eq2_spec (cw := k) w A B (Nat.le_refl _) (Nat.le_refl _), BitVec.setWidth_eq, hn]

theorem bind_and {w : Nat} {xs : Array Nat} {args : List (Σ k, BitVec k)} (a0 : Σ k, BitVec k)
    (hlt : xs.toList.all (· < n) = true)
    (hargs : xs.toList.map φ = (a0 :: args).map (fun p => CertVal.bv (encS p)))
    (hn : φ n = .bv (enc (andAll w a0 args))) :
    BindOK φ n ⟨.bv w, .rand w xs⟩ := by
  intro e he
  simp only [denoteExpr, refBVs_sigma he hlt hargs, randV_correct, eval_op_spec, and_spec, hn, andAll]

theorem bind_or {w : Nat} {xs : Array Nat} {args : List (Σ k, BitVec k)}
    (hlt : xs.toList.all (· < n) = true)
    (hargs : xs.toList.map φ = args.map (fun p => CertVal.bv (encS p)))
    (hn : φ n = .bv (enc (orAll w args))) :
    BindOK φ n ⟨.bv w, .rorBits w xs⟩ := by
  intro e he
  simp only [denoteExpr, refBVs_sigma he hlt hargs, rorBitsV_correct, eval_op_spec, or_spec, hn, orAll]

theorem bind_xor2 {w wa wb : Nat} {a b : Nat} {A : BitVec wa} {B : BitVec wb} (ha : a < n)
    (hb : b < n) (hA : φ a = .bv (enc A)) (hB : φ b = .bv (enc B))
    (hn : φ n = .bv (enc (A.setWidth w ^^^ B.setWidth w))) :
    BindOK φ n ⟨.bv w, .rxor w #[a, b]⟩ := by
  intro e he
  simp only [denoteExpr, refBVs_two he ha hb, hA, hB, CertVal.asBV, rxorV_correct, eval_op_spec,
    xor2_spec, hn]

theorem bind_not {w wa : Nat} {a : Nat} {A : BitVec wa} (ha : a < n) (hA : φ a = .bv (enc A))
    (hn : φ n = .bv (enc (~~~(A.setWidth w)))) : BindOK φ n ⟨.bv w, .rnot w a⟩ := by
  intro e he
  simp only [denoteExpr, ag_ref he ha, hA, CertVal.asBV, rnotV_correct, eval_op_spec, not_spec, hn]

theorem bind_mux {w ws wf wt : Nat} {s f t : Nat} {Sv : BitVec ws} {Fv : BitVec wf} {Tv : BitVec wt}
    (hs : s < n) (hf : f < n) (ht : t < n) (hS : φ s = .bv (enc Sv)) (hF : φ f = .bv (enc Fv))
    (hT : φ t = .bv (enc Tv))
    (hn : φ n = .bv (enc (if Sv ≠ 0#ws then Tv.setWidth w else Fv.setWidth w))) :
    BindOK φ n ⟨.bv w, .rmux w s f t⟩ := by
  intro e he
  simp only [denoteExpr, ag_ref he hs, ag_ref he hf, ag_ref he ht, hS, hF, hT, CertVal.asBV,
    rmuxV_correct, eval_op_spec, muxbool_spec, hn]

theorem bind_shl {w wa wb : Nat} {a b : Nat} {A : BitVec wa} {B : BitVec wb} (ha : a < n)
    (hb : b < n) (hA : φ a = .bv (enc A)) (hB : φ b = .bv (enc B))
    (hn : φ n = .bv (enc (A.setWidth w <<< B.toNat))) :
    BindOK φ n ⟨.bv w, .rshl w #[a, b]⟩ := by
  intro e he
  simp only [denoteExpr, refBVs_two he ha hb, hA, hB, CertVal.asBV, rshlV_correct, eval_op_spec,
    shl1_spec, hn]

theorem bind_add {w wa wb : Nat} {a b : Nat} {A : BitVec wa} {B : BitVec wb} (ha : a < n)
    (hb : b < n) (hA : φ a = .bv (enc A)) (hB : φ b = .bv (enc B))
    (hn : φ n = .bv (enc (A.setWidth w + B.setWidth w))) :
    BindOK φ n ⟨.bv w, .rsum w 2 #[a, b]⟩ := by
  intro e he
  simp only [denoteExpr, refBVs_two he ha hb, hA, hB, CertVal.asBV, rsumV_correct, eval_op_spec,
    sum2_spec, hn]

theorem bind_sub {w wa wb : Nat} {a b : Nat} {A : BitVec wa} {B : BitVec wb} (ha : a < n)
    (hb : b < n) (hA : φ a = .bv (enc A)) (hB : φ b = .bv (enc B))
    (hn : φ n = .bv (enc (A.setWidth w - B.setWidth w))) :
    BindOK φ n ⟨.bv w, .rsum w 1 #[a, b]⟩ := by
  intro e he
  simp only [denoteExpr, refBVs_two he ha hb, hA, hB, CertVal.asBV, rsumV_correct, eval_op_spec,
    sum1_spec, hn]

theorem bind_ult {w wa wb cw : Nat} {a b : Nat} {A : BitVec wa} {B : BitVec wb} (ha : a < n)
    (hb : b < n) (hA : φ a = .bv (enc A)) (hB : φ b = .bv (enc B)) (hca : wa ≤ cw) (hcb : wb ≤ cw)
    (hn : φ n = .bv (enc ((BitVec.ofBool ((A.setWidth cw).ult (B.setWidth cw))).setWidth w))) :
    BindOK φ n ⟨.bv w, .rult w a b⟩ := by
  intro e he
  simp only [denoteExpr, ag_ref he ha, ag_ref he hb, hA, hB, CertVal.asBV, rultV_correct,
    eval_op_spec, ult_spec w A B hca hcb, hn]

theorem bind_slt {w wa wb cw : Nat} {a b : Nat} {A : BitVec wa} {B : BitVec wb} (ha : a < n)
    (hb : b < n) (hA : φ a = .bv (enc A)) (hB : φ b = .bv (enc B)) (hca : wa ≤ cw) (hcb : wb ≤ cw)
    (hn : φ n = .bv (enc ((BitVec.ofBool ((A.signExtend cw).slt (B.signExtend cw))).setWidth w))) :
    BindOK φ n ⟨.bv w, .rslt w a b⟩ := by
  intro e he
  simp only [denoteExpr, ag_ref he ha, ag_ref he hb, hA, hB, CertVal.asBV, rsltV_correct,
    eval_op_spec, slt_spec w A B hca hcb, hn]

theorem bind_sra {w wa wb : Nat} {a b : Nat} {A : BitVec wa} {B : BitVec wb} (ha : a < n)
    (hb : b < n) (hA : φ a = .bv (enc A)) (hB : φ b = .bv (enc B))
    (hn : φ n = .bv (enc ((A.sshiftRight B.toNat).signExtend w))) :
    BindOK φ n ⟨.bv w, .rsra w a b⟩ := by
  intro e he
  simp only [denoteExpr, ag_ref he ha, ag_ref he hb, hA, hB, CertVal.asBV, rsraV_correct,
    eval_op_spec, sra_spec, hn]

theorem bind_sext {w wa wb : Nat} {a b : Nat} {A : BitVec wa} {B : BitVec wb} (ha : a < n)
    (hb : b < n) (hA : φ a = .bv (enc A)) (hB : φ b = .bv (enc B))
    (hn : φ n = .bv (enc ((A.setWidth B.toNat).signExtend w))) :
    BindOK φ n ⟨.bv w, .rsext w a b⟩ := by
  intro e he
  simp only [denoteExpr, ag_ref he ha, ag_ref he hb, hA, hB, CertVal.asBV, rsextV_correct,
    eval_op_spec, sext_spec, hn]

/-- GetMask with a mask whose set bits are `[lo, lo + len)` (checked on the constant by `decide`). -/
theorem getmask_range {wa wm lo len : Nat} (w : Nat) (a : BitVec wa) (m : BitVec wm)
    (hm : mask_indices m = List.range' lo len) :
    denote_op LGraphOp.Op_GetMask w [enc a, enc m] = enc ((a.extractLsb' lo len).setWidth w) := by
  rw [getmask_spec]
  congr 1
  apply BitVec.eq_of_getLsbD_eq
  intro j hj
  rw [sem_get_mask_getLsbD, hm, range'_getElem?, BitVec.getLsbD_setWidth,
    BitVec.getLsbD_extractLsb']
  by_cases hjl : j < len <;> simp [hj, hjl]

theorem bind_getmask {w wa wm lo len : Nat} {a m : Nat} {A : BitVec wa} {M : BitVec wm}
    (ha : a < n) (hm : m < n) (hA : φ a = .bv (enc A)) (hM : φ m = .bv (enc M))
    (hidx : mask_indices M = List.range' lo len)
    (hn : φ n = .bv (enc ((A.extractLsb' lo len).setWidth w))) :
    BindOK φ n ⟨.bv w, .rgetMask w a m⟩ := by
  intro e he
  simp only [denoteExpr, ag_ref he ha, ag_ref he hm, hA, hM, CertVal.asBV, rgetMaskV_correct,
    eval_op_spec, getmask_range w A M hidx, hn]

end


/-! ## The sources, the segments, the flops -/

theorem ag_src {φ : Nat → CertVal} {srcs : Array SourceDesc} {i : RuntimeInput} {st : RuntimeState}
    (h : SrcOK φ 0 (srcs.toList.map (sourceValue i st))) : Ag φ (sourceEnvArr srcs i st) srcs.size := by
  have := ag_sources _ h
  have e : sourceEnvArr srcs i st = (srcs.toList.map (sourceValue i st)).toArray := by
    apply Array.ext'; simp [sourceEnvArr]
  rw [e]; simpa using this

theorem runBindings_app : ∀ (l1 l2 : List ResidualBinding) (env : SlotEnv),
    runBindings (l1 ++ l2) env = runBindings l2 (runBindings l1 env)
  | [], _, _ => rfl
  | b :: l1, l2, env => by
    simp only [List.cons_append, runBindings]
    exact runBindings_app l1 l2 _

/-- One segment more: from the bindings before it to the bindings after it. -/
theorem ag_pre {φ : Nat → CertVal} {pre pre' : Array ResidualBinding} {seg : List ResidualBinding}
    {c : SlotEnv} {n n' : Nat} (hL : pre'.toList = pre.toList ++ seg)
    (h : Ag φ (runBindings pre.toList c) n) (hs : SegOK φ n seg) (hn : n + seg.length = n') :
    Ag φ (runBindings pre'.toList c) n' := by
  rw [hL, runBindings_app, ← hn]; exact ag_run _ _ _ h hs

theorem src_flop {i : RuntimeInput} {st : RuntimeState} {j w : Nat} {a : BitVec w}
    (h : getElem? st.flops j = some (enc a)) : sourceValue i st (.flopQ j w) = .bv (enc a) := by
  simp only [sourceValue, h, Option.getD_some, bv_resize_enc, BitVec.setWidth_eq]

theorem src_input {i : RuntimeInput} {st : RuntimeState} {idx w : Nat} {a : BitVec w}
    (h : getElem? i idx = some (enc a)) : sourceValue i st (.input idx w) = .bv (enc a) := by
  simp only [sourceValue, h, Option.getD_some, bv_resize_enc, BitVec.setWidth_eq]

theorem src_const {i : RuntimeInput} {st : RuntimeState} {w : Nat} {v : Int} {a : BitVec w}
    (h : mk_bv w v = enc a) : sourceValue i st (.const w v) = .bv (enc a) := by
  simp only [sourceValue, h]

/-- A flop without reset or enable, on a firing clock, takes its input. -/
theorem flopNextV_fire (w : Nat) (din : BV) (rv : Int) (ral : Bool) (old : Option BV) (ar : Bool) :
    flopNextV w din none none rv ral old true ar = bv_resize w din := by
  simp [flopNextV]

end LIFT.CertBV
