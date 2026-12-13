import HDLProof.Check.ProdRefWire
import LeanSemanticPrimitives.Compiler.StateSpec

/-!
# A reset cycle returns every flop to its reset value

A design whose every flop resets asynchronously, active low, on one input, and that has no memory,
is in its reset state after any cycle in which that input is 0, whatever its state and its other
inputs were (`resetAll_next`). A run that holds the reset at cycle `r` therefore continues from
cycle `r + 1` as a run from the reset state on the shifted inputs (`refState_after_reset`,
`refOut_after_reset`): every theorem about runs from the reset state applies to what follows a
reset in the middle of a run. `resetAllB` is a decided check of the certificate.

Used by the AXI proof of concept (X2b: reset in the middle of a transaction).
-/

namespace HDLProof.Check

open Compiler Compiler.StateSpec

/-- The value a reset pin's dependency takes when input `k` is 0: input `k` itself (1 bit) or a
constant; anything else (another input, a flop, a node) has none. -/
def pinDep (D : DesignCert) (k d : Nat) : Option CertVal :=
  if d < D.sources.size then
    match D.sources[d]? with
    | some (.input k' w) => if k' == k && w == 1 then some (.bv (bv_resize 1 (mk_bv 1 0))) else none
    | some (.const w v) => some (.bv (mk_bv w v))
    | _ => none
  else none

/-- **Reset pin `r` is 0 whenever input `k` is 0**: `r` is the 1-bit input `k`, or a node whose
dependencies are input `k` and constants and whose value, computed with input `k` at 0, is 0 (lhd
drives the reset pins by a 1-bit sign extension of `rst_ni`). -/
def pinLowB (D : DesignCert) (k r : Nat) : Bool :=
  if r < D.sources.size then
    match D.sources[r]? with
    | some (.input k' w) => k' == k && w == 1
    | _ => false
  else
    match D.nodeAt? r with
    | some c =>
      match c.deps.toList.mapM (pinDep D k) with
      | some vs => !bv_nonzero (NodeSemantics.interpOp c.op c.width vs : CertVal).asBV
      | none => false
    | none => false

/-- **Every flop of `D` resets asynchronously, active low, on input `k`, and `D` has no memory**:
each flop has the asynchronous flag and an active-low reset whose pin is 0 whenever input `k` is
(`pinLowB`). A decided check of the certificate. -/
def resetAllB (D : DesignCert) (k : Nat) : Bool :=
  D.memories.size == 0 && D.flops.toList.all fun f =>
    f.asyncReset && f.resetActiveLow &&
    (match f.resetPin with
     | some r => pinLowB D k r
     | none => false)

/-- Every flop's reset value is 0. -/
def resetZeroB (D : DesignCert) : Bool := D.flops.toList.all fun f => f.resetValue == 0

/-- The state every flop resets to (no memory). -/
def resetState (D : DesignCert) : RuntimeState :=
  { flops := D.flops.map fun f => mk_bv f.width f.resetValue, mems := #[] }

theorem resetAllB_mems {D : DesignCert} {k : Nat} (h : resetAllB D k = true) : D.memories = #[] := by
  unfold resetAllB at h
  simp only [Bool.and_eq_true, beq_iff_eq] at h
  exact Array.eq_empty_of_size_eq_zero h.1

theorem resetAllB_flop {D : DesignCert} {k : Nat} (h : resetAllB D k = true) {f : FlopDesc}
    (hf : f ∈ D.flops) : f.asyncReset = true ∧ f.resetActiveLow = true ∧ ∃ r, f.resetPin = some r
      ∧ pinLowB D k r = true := by
  unfold resetAllB at h
  simp only [Bool.and_eq_true, List.all_eq_true] at h
  obtain ⟨⟨ha, hl⟩, hp⟩ := h.2 f (Array.mem_toList_iff.mpr hf)
  refine ⟨ha, hl, ?_⟩
  cases hr : f.resetPin with
  | none => rw [hr] at hp; cases hp
  | some r => rw [hr] at hp; exact ⟨r, rfl, hp⟩

/-- The traversal's value at a node whose dependencies no node writes: the node's operator on the
starting environment's values of its dependencies. -/
theorem evalGraphG_src_node {V : Type} [NodeSemantics V] {G : GraphCert} {r : Nat} {c : NodeCert}
    (hc : G.nodes r = some c) :
    ∀ (ns : List Nat) (rho : Nat → V), ns.Nodup → r ∈ ns → (∀ d ∈ c.deps, d ∉ ns) →
      evalGraphG ns G rho r = NodeSemantics.interpOp c.op c.width (c.deps.map rho)
  | [], _, _, h, _ => by cases h
  | n :: ns, rho, hnd, hr, hd => by
    simp only [List.nodup_cons] at hnd
    simp only [evalGraphG]
    by_cases hrn : r = n
    · subst hrn
      rw [evalGraphG_notin ns _ r hnd.1]
      simp [envSetG, evalNodeG, hc]
    · have hr' : r ∈ ns := by
        rcases List.mem_cons.mp hr with h | h
        · exact absurd h hrn
        · exact h
      rw [evalGraphG_src_node hc ns _ hnd.2 hr' (fun d hdm hdn => hd d hdm (List.mem_cons_of_mem _ hdn))]
      congr 1
      apply List.map_congr_left
      intro d hdm
      have hdn : d ≠ n := fun h => hd d hdm (h ▸ List.mem_cons_self ..)
      simp [envSetG, hdn]

theorem pinDep_val {D : DesignCert} {k d : Nat} {v : CertVal} (h : pinDep D k d = some v)
    {i : RuntimeInput} (hi : i[k]? = some (mk_bv 1 0)) (s : RuntimeState) :
    d < D.sources.size ∧ srcEnv D i s d = v := by
  unfold pinDep at h
  split at h
  · rename_i hlt
    refine ⟨hlt, ?_⟩
    cases hsd : D.sources[d]? with
    | none => rw [hsd] at h; cases h
    | some sd =>
      rw [hsd] at h
      cases sd with
      | input k' w =>
        simp only at h
        split at h
        · rename_i hkw
          simp only [Bool.and_eq_true, beq_iff_eq] at hkw
          obtain ⟨rfl, rfl⟩ := hkw
          simp only [Option.some.injEq] at h
          subst h
          simp [srcEnv, hsd, sourceValue, hi]
        · cases h
      | const w v' =>
        simp only [Option.some.injEq] at h
        subst h
        simp [srcEnv, hsd, sourceValue]
      | _ => simp at h
  · cases h

theorem mapM_pinDep {D : DesignCert} {k : Nat} {i : RuntimeInput} (hi : i[k]? = some (mk_bv 1 0))
    (s : RuntimeState) : ∀ (ds : List Nat) (vs : List CertVal), ds.mapM (pinDep D k) = some vs →
      (∀ d ∈ ds, d < D.sources.size) ∧ ds.map (srcEnv D i s) = vs
  | [], vs, h => by simp at h; subst h; simp
  | d :: ds, vs, h => by
    simp only [List.mapM_cons] at h
    cases hd : pinDep D k d with
    | none => rw [hd] at h; cases h
    | some v =>
      rw [hd] at h
      cases hds : ds.mapM (pinDep D k) with
      | none => rw [hds] at h; cases h
      | some vs' =>
        rw [hds] at h
        have h' : vs = v :: vs' := by simpa using h.symm
        subst h'
        obtain ⟨h1, h2⟩ := pinDep_val hd hi s
        obtain ⟨h3, h4⟩ := mapM_pinDep hi s ds vs' hds
        refine ⟨fun d' hd' => ?_, by simp [h2, h4]⟩
        rcases List.mem_cons.mp hd' with h | h
        · exact h ▸ h1
        · exact h3 d' h

/-- **What `pinLowB` gives**: in every step with input `k` at 0, the pin reads 0. -/
theorem pinLow_sound {D : DesignCert} {k r : Nat} (h : pinLowB D k r = true) {i : RuntimeInput}
    (hi : i[k]? = some (mk_bv 1 0)) (s : RuntimeState) : bv_nonzero (stepEnv D i s r).asBV = false := by
  unfold pinLowB at h
  split at h
  · rename_i hlt
    cases hsd : D.sources[r]? with
    | none => rw [hsd] at h; cases h
    | some sd =>
      rw [hsd] at h
      cases sd with
      | input k' w =>
        simp only [Bool.and_eq_true, beq_iff_eq] at h
        obtain ⟨rfl, rfl⟩ := h
        simp only [stepEnv]
        rw [show D.toGraphCert.topo = D.topo from rfl, evalGraphG_notin _ _ _ (DesignCert.source_not_mem_topo hlt)]
        simp only [srcEnv, hsd, sourceValue, hi, Option.getD_some, CertVal.asBV]
        decide
      | _ => simp at h
  · rename_i hge
    cases hn : D.nodeAt? r with
    | none => rw [hn] at h; cases h
    | some c =>
      simp only [hn] at h
      cases hm : c.deps.toList.mapM (pinDep D k) with
      | none => rw [hm] at h; cases h
      | some vs =>
        rw [hm] at h
        simp only [Bool.not_eq_eq_eq_not, Bool.not_true] at h
        obtain ⟨hlt, hmap⟩ := mapM_pinDep hi s _ vs hm
        have hgn : D.toGraphCert.nodes r = some { nid := r, op := c.op, width := c.width, deps := c.deps.toList } := by
          simp [DesignCert.toGraphCert, hn]
        have hrt : r ∈ D.topo := by
          rw [DesignCert.mem_topo_iff]
          refine ⟨by simp only [DesignCert.numSources]; omega, ?_⟩
          unfold DesignCert.nodeAt? at hn
          simp only [hge, ↓reduceIte] at hn
          have := (Array.getElem?_eq_some_iff.mp hn).1
          simp only [DesignCert.numSlots]; omega
        simp only [stepEnv]
        rw [evalGraphG_src_node hgn D.toGraphCert.topo _ DesignCert.topo_nodup hrt
          (fun d hd => DesignCert.source_not_mem_topo (hlt d hd))]
        rw [hmap]
        exact h

/-- **A reset cycle**: with input `k` 0, every flop of a design that `resetAllB` accepts takes its
reset value, whatever the state, the other inputs and the clock edges. -/
theorem resetAll_next {D : DesignCert} {k : Nat} (h : resetAllB D k = true) (e : ClockEdges)
    {i : RuntimeInput} (hi : i[k]? = some (mk_bv 1 0)) (s : RuntimeState) :
    (interpretDesign D e i s).nextState = resetState D := by
  have hm := resetAllB_mems h
  simp only [interpretDesign, resetState, hm]
  congr 1
  apply Array.ext
  · simp
  · intro j h1 h2
    simp only [Array.getElem_mapIdx, Array.getElem_map]
    have hf : D.flops[j]'(by simpa using h1) ∈ D.flops := Array.getElem_mem _
    obtain ⟨ha, hl, r, hr, hp⟩ := resetAllB_flop h hf
    apply flop_async_reset _ ha
    simp only [resetOn, hr, hl]
    have := pinLow_sound hp hi s
    simp only [stepEnv] at this
    rw [this]; rfl

/-- The reset state is the all-zero state when every reset value is 0. -/
theorem resetState_zero {D : DesignCert} (h : resetZeroB D = true) :
    resetState D = { flops := D.flops.map fun f => mk_bv f.width 0, mems := #[] } := by
  unfold resetZeroB at h
  simp only [List.all_eq_true, beq_iff_eq] at h
  simp only [resetState, RuntimeState.mk.injEq, and_true]
  apply Array.ext
  · simp
  · intro j h1 h2
    simp only [Array.getElem_map]
    rw [h _ (Array.mem_toList_iff.mpr (Array.getElem_mem _))]

/-- A run continues as a run from the state it reached, on the shifted inputs. -/
theorem refState_add (D : DesignCert) (r0 : RuntimeState) (ins : Nat → RuntimeInput) (m : Nat) :
    ∀ n, HDLProof.Sym.refState D r0 ins (m + n)
      = HDLProof.Sym.refState D (HDLProof.Sym.refState D r0 ins m) (fun j => ins (m + j)) n
  | 0 => rfl
  | n + 1 => by
    rw [show m + (n + 1) = (m + n) + 1 by omega]
    simp only [HDLProof.Sym.refState]
    rw [refState_add D r0 ins m n]

/-- **After a reset cycle, a run is a run from the reset state**: when input `k` is 0 at cycle
`r`, the state at cycle `r + 1 + n` is the state at cycle `n` of the run from `resetState D` on the
inputs shifted by `r + 1`. -/
theorem refState_after_reset {D : DesignCert} {k : Nat} (h : resetAllB D k = true)
    {r0 : RuntimeState} {ins : Nat → RuntimeInput} {r : Nat} (hi : (ins r)[k]? = some (mk_bv 1 0)) (n : Nat) :
    HDLProof.Sym.refState D r0 ins (r + 1 + n)
      = HDLProof.Sym.refState D (resetState D) (fun j => ins (r + 1 + j)) n := by
  rw [refState_add D r0 ins (r + 1) n]
  congr 1
  simp only [HDLProof.Sym.refState]
  exact resetAll_next h _ hi _

/-- The outputs after a reset cycle: those of the run from the reset state on the shifted inputs. -/
theorem refOut_after_reset {D : DesignCert} {k : Nat} (h : resetAllB D k = true)
    {r0 : RuntimeState} {ins : Nat → RuntimeInput} {r : Nat} (hi : (ins r)[k]? = some (mk_bv 1 0)) (n : Nat) :
    HDLProof.Sym.refOut D r0 ins (r + 1 + n)
      = HDLProof.Sym.refOut D (resetState D) (fun j => ins (r + 1 + j)) n := by
  simp only [HDLProof.Sym.refOut]
  rw [refState_after_reset h hi n]


/-! ## Flops without a reset

A design may keep some flops without a reset (a memory word, a datapath register): a reset cycle
returns every other flop to its reset value, and those keep whatever the cycle gives them. After a
reset cycle the state is then a start of the power-on state with those flops free
(`Sym.StartIn (initStateOf D) free`), the start a verdict from `runRefMapOfS` covers
(`refState_after_reset_free`). -/

/-- **Every flop of `D` outside `free` resets asynchronously, active low, on input `k`, and `D` has
no memory** (`resetAllB` for the flops outside `free`); a flop in `free` may have no reset. A decided
check of the certificate. -/
def resetFreeB (D : DesignCert) (k : Nat) (free : List Nat) : Bool :=
  D.memories.size == 0 && (List.range D.flops.size).all fun j =>
    free.contains j ||
      (match D.flops[j]? with
       | some f => f.asyncReset && f.resetActiveLow &&
           (match f.resetPin with
            | some r => pinLowB D k r
            | none => false)
       | none => false)

theorem resetFreeB_mems {D : DesignCert} {k : Nat} {free : List Nat} (h : resetFreeB D k free = true) :
    D.memories = #[] := by
  unfold resetFreeB at h
  simp only [Bool.and_eq_true, beq_iff_eq] at h
  exact Array.eq_empty_of_size_eq_zero h.1

theorem resetFreeB_flop {D : DesignCert} {k : Nat} {free : List Nat} (h : resetFreeB D k free = true)
    {j : Nat} (hj : j < D.flops.size) (hf : j ∉ free) :
    D.flops[j].asyncReset = true ∧ D.flops[j].resetActiveLow = true ∧ ∃ r, D.flops[j].resetPin = some r
      ∧ pinLowB D k r = true := by
  unfold resetFreeB at h
  simp only [Bool.and_eq_true, List.all_eq_true, List.mem_range] at h
  have hj' := h.2 j hj
  have hc : free.contains j = false := by simpa using hf
  rw [hc, Bool.false_or, Array.getElem?_eq_getElem hj] at hj'
  simp only [Bool.and_eq_true] at hj'
  obtain ⟨⟨ha, hl⟩, hp⟩ := hj'
  refine ⟨ha, hl, ?_⟩
  cases hr : D.flops[j].resetPin with
  | none => rw [hr] at hp; cases hp
  | some r => rw [hr] at hp; exact ⟨r, rfl, hp⟩

/-- **A reset cycle, the flops outside `free`**: with input `k` 0, each takes its reset value. -/
theorem resetFree_next {D : DesignCert} {k : Nat} {free : List Nat} (h : resetFreeB D k free = true)
    (e : ClockEdges) {i : RuntimeInput} (hi : i[k]? = some (mk_bv 1 0)) (s : RuntimeState)
    {j : Nat} (hj : j < D.flops.size) (hf : j ∉ free) :
    (interpretDesign D e i s).nextState.flops[j]? = some (mk_bv D.flops[j].width D.flops[j].resetValue) := by
  obtain ⟨ha, hl, r, hr, hp⟩ := resetFreeB_flop h hj hf
  simp only [interpretDesign, Array.getElem?_mapIdx, Array.getElem?_eq_getElem hj, Option.map_some,
    Option.some.injEq]
  apply flop_async_reset _ ha
  simp only [resetOn, hr, hl]
  have := pinLow_sound hp hi s
  simp only [stepEnv] at this
  rw [this]; rfl

/-- A state whose flops have the widths `D` declares. -/
def FlopsW (D : DesignCert) (s : RuntimeState) : Prop :=
  s.flops.toList.map BV.width = D.flops.toList.map FlopDesc.width

/-- A step keeps the declared flop widths: a reset or a capture writes a value of the flop's width,
a hold keeps the stored one. -/
theorem next_flopsW {D : DesignCert} {s : RuntimeState} (hw : FlopsW D s) (e : ClockEdges)
    (i : RuntimeInput) : FlopsW D (interpretDesign D e i s).nextState := by
  unfold FlopsW at hw ⊢
  have hsz : s.flops.size = D.flops.size := by
    have := congrArg List.length hw; simpa using this
  apply List.ext_getElem
  · simp [interpretDesign]
  · intro j h1 h2
    have hjD : j < D.flops.size := by simpa [interpretDesign] using h1
    have hjs : j < s.flops.size := by omega
    simp only [interpretDesign, List.getElem_map, Array.getElem_toList, Array.getElem_mapIdx]
    rw [srcFlopNext_eq]
    split
    · simp [mk_bv]
    · split
      · simp [bv_resize]
      · have hwj : s.flops[j].width = D.flops[j].width := by
          have := congrArg (fun l => l[j]?) hw
          simpa [List.getElem?_map, Array.getElem?_eq_getElem hjs, Array.getElem?_eq_getElem hjD] using this
        simp only [flopHeld, Array.getElem?_eq_getElem hjs, Option.getD_some]
        exact hwj

theorem refState_flopsW {D : DesignCert} {r0 : RuntimeState} (hw : FlopsW D r0)
    (ins : Nat → RuntimeInput) : ∀ n, FlopsW D (HDLProof.Sym.refState D r0 ins n)
  | 0 => hw
  | n + 1 => next_flopsW (refState_flopsW hw ins n) _ _

/-- **A reset cycle on a design with flops without a reset**: with input `k` 0, the next state (as
a memory-free `StateM`) is a start of the power-on state `initStateOf D` with the flops `free` free,
and it denotes the next state. -/
theorem reset_next_startIn {D : DesignCert} {k : Nat} {free : List Nat} (h : resetFreeB D k free = true)
    (e : ClockEdges) {i : RuntimeInput} (hi : i[k]? = some (mk_bv 1 0)) {s : RuntimeState}
    (hw : FlopsW D s) :
    HDLProof.Sym.StartIn (Projection.HwMem.initStateOf D) free
        ⟨(interpretDesign D e i s).nextState.flops, #[]⟩
      ∧ Projection.StateM.denote ⟨(interpretDesign D e i s).nextState.flops, #[]⟩
          = (interpretDesign D e i s).nextState := by
  have hm := resetFreeB_mems h
  have hwns := next_flopsW hw e i
  refine ⟨⟨?_, ?_, ?_⟩, ?_⟩
  · simp [Projection.HwMem.initStateOf, Projection.HwMem.initMemsOf, hm]
  · unfold FlopsW at hwns
    simp only at hwns ⊢
    rw [hwns]
    simp [Projection.HwMem.initStateOf, Projection.HwMem.initFlopsOf, Array.toList_map, List.map_map]
  · intro j b hb hf
    have hj : j < D.flops.size := by
      have := Compiler.StateSpec.lt_size_of_getElem? hb
      simpa [Projection.HwMem.initStateOf, Projection.HwMem.initFlopsOf] using this
    have hb' : b = mk_bv D.flops[j].width D.flops[j].resetValue := by
      simp [Projection.HwMem.initStateOf, Projection.HwMem.initFlopsOf, Array.getElem?_map,
        Array.getElem?_eq_getElem hj] at hb
      exact hb.symm
    exact ⟨mk_bv D.flops[j].width D.flops[j].resetValue, resetFree_next h e hi s hj hf, by rw [hb']⟩
  · simp [Projection.StateM.denote, interpretDesign, hm]

/-- **After a reset cycle, a design with flops without a reset is at a start of its power-on state
with those flops free**: when input `k` is 0 at cycle `r`, the state at `r + 1` (as a memory-free
`StateM`) is a start of `initStateOf D` with the flops `free` free, and the run continues from it on
the inputs shifted by `r + 1`. -/
theorem refState_after_reset_free {D : DesignCert} {k : Nat} {free : List Nat}
    (h : resetFreeB D k free = true) {r0 : RuntimeState} (hw : FlopsW D r0)
    {ins : Nat → RuntimeInput} {r : Nat} (hi : (ins r)[k]? = some (mk_bv 1 0)) :
    ∃ s0 : Projection.StateM,
      HDLProof.Sym.StartIn (Projection.HwMem.initStateOf D) free s0
      ∧ Projection.StateM.denote s0 = HDLProof.Sym.refState D r0 ins (r + 1)
      ∧ ∀ n, HDLProof.Sym.refState D r0 ins (r + 1 + n)
          = HDLProof.Sym.refState D (Projection.StateM.denote s0) (fun j => ins (r + 1 + j)) n := by
  obtain ⟨h1, h2⟩ := reset_next_startIn h (HDLProof.Sym.edgesAll D) hi (refState_flopsW hw ins r)
  refine ⟨_, h1, h2, fun n => ?_⟩
  rw [refState_add D r0 ins (r + 1) n, h2]
  rfl

end HDLProof.Check
