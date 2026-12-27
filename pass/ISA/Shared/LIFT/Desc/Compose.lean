/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: composing a module keeps the base's step

**The theorem** (`compose_step`): for a well-formed base `d` and a module `m` with no interrupt hook,
the composed machine's step from any state is the base's step, whenever the instruction at the pc
is not one the module adds (no pattern or illegal encoding of `m` matches its word, `Module.claims`).
`compose_run`: the same for runs, while no step meets a word the module claims.

The module may add anything else (state, effects, helpers, configuration entries, causes, kinds):
the composed description finds every base name first (`compose` appends), and a well-formed base's
terms name only what the base declares (`IsaDesc.Closed`, from the `undeclared` and `patternNoKind`
checks). So the reference interfaces of the two descriptions agree on every name a base term uses
(`Agree`), and a term run on interfaces that agree on its names runs the same (`PExpr.eval_agree`,
`PStmt.exec_agree`). The trap causes a base body can end with are its own or a fault cause of the
base (`PStmt.exec_cause`), all declared, so trap entry is the same too.

The module's clash check (`Module.faults`) is not needed here: the theorem holds for every module
without hooks, on the words it does not claim.
-/
import LIFT.Desc.WF
import LIFT.Desc.Meaning

namespace LIFT.Desc

open LIFT.ISem (Ty)

/-! ## Interfaces that agree on names -/

/-- Two interfaces agree on the state's operations, and on the configuration entries, files,
helpers and effects that `ok` accepts. -/
structure Agree {C σ : Type} (I J : PIface C σ) (ok : Ref → Bool) : Prop where
  pc    : ∀ s, I.pc s = J.pc s
  npc   : ∀ s, I.npc s = J.npc s
  setPc : ∀ s v, I.setPc s v = J.setPc s v
  rdS   : ∀ s n, I.rdS s n = J.rdS s n
  wrS   : ∀ s n v, I.wrS s n v = J.wrS s n v
  load  : ∀ s sp acc n a, I.load s sp acc n a = J.load s sp acc n a
  store : ∀ s sp acc n a v, I.store s sp acc n a v = J.store s sp acc n a v
  param : ∀ n, ok (.param n) = true → I.param n = J.param n
  rdR   : ∀ f, ok (.file f) = true → ∀ s i, I.rdR s f i = J.rdR s f i
  wrR   : ∀ f, ok (.file f) = true → ∀ s i v, I.wrR s f i v = J.wrR s f i v
  call  : ∀ f, ok (.fn f) = true → ∀ s as, I.call s f as = J.call s f as
  eff   : ∀ e, ok (.eff e) = true → ∀ s as, I.eff s e as = J.eff s e as

section agree
variable {C σ : Type} {I J : PIface C σ} {ok : Ref → Bool}

/-- **An expression has the same value on interfaces that agree on its names.** -/
theorem PExpr.eval_agree (h : Agree I J ok) (F : List (String × Val)) (env : List Val) (s : σ) (e : PExpr) :
    (∀ r ∈ e.refs, ok r = true) → e.eval I F env s = e.eval J F env s := by
  induction e using PExpr.rec
    (motive_2 := fun as => (∀ r ∈ as.refs, ok r = true) → PArgs.eval I F env s as = PArgs.eval J F env s as) with
  | var | fld | lit | blit => intro _; rfl
  | param n => intro hr; simp only [PExpr.eval]; exact h.param n (hr _ (by simp [PExpr.refs]))
  | pc => intro _; simp only [PExpr.eval, h.pc]
  | npc => intro _; simp only [PExpr.eval, h.npc]
  | sreg n => intro _; simp only [PExpr.eval, h.rdS]
  | reg f i ih =>
    intro hr
    simp only [PExpr.refs, List.mem_cons, forall_eq_or_imp] at hr
    simp only [PExpr.eval, ih hr.2]
    exact h.rdR f hr.1 _ _
  | bin _ a b iha ihb | sh _ a b iha ihb | cmp _ a b iha ihb | concat a b iha ihb | log _ a b iha ihb =>
    intro hr
    simp only [PExpr.refs, List.mem_append, or_imp, forall_and] at hr
    simp only [PExpr.eval, iha hr.1, ihb hr.2]
  | not a ih | zext _ a ih | sext _ a ih | extract _ _ a ih | ofBool a ih | bit _ a ih | bnot a ih =>
    intro hr
    simp only [PExpr.refs] at hr
    simp only [PExpr.eval, ih hr]
  | ite c a b ihc iha ihb =>
    intro hr
    simp only [PExpr.refs, List.mem_append, or_imp, forall_and] at hr
    simp only [PExpr.eval, ihc hr.1.1, iha hr.1.2, ihb hr.2]
  | call n as ih =>
    intro hr
    simp only [PExpr.refs, List.mem_cons, forall_eq_or_imp] at hr
    simp only [PExpr.eval, ih hr.2]
    exact h.call n hr.1 _ _
  | nil => rfl
  | cons a as iha ihas =>
    rename_i hr
    simp only [PArgs.refs, List.mem_append, or_imp, forall_and] at hr
    simp only [PArgs.eval, iha hr.1, ihas hr.2]

theorem PArgs.eval_agree (h : Agree I J ok) (F : List (String × Val)) (env : List Val) (s : σ) (as : PArgs)
    (hr : ∀ r ∈ as.refs, ok r = true) : as.eval I F env s = as.eval J F env s := by
  induction as using PArgs.rec (motive_1 := fun _ => True) with
  | nil => rfl
  | cons a as _ ihas =>
    simp only [PArgs.refs, List.mem_append, or_imp, forall_and] at hr
    simp only [PArgs.eval, PExpr.eval_agree h F env s a hr.1, ihas hr.2]
  | _ => trivial

end agree

section agreeS
variable {σ : Type} {I J : PIface String σ} {ok : Ref → Bool}

/-- **A statement runs the same on interfaces that agree on its names.** -/
theorem PStmt.exec_agree (h : Agree I J ok) (s0 : σ) (F : List (String × Val)) (t : PStmt String) :
    ∀ (env : List Val) (s : σ), (∀ r ∈ t.refs, ok r = true) → t.exec I s0 F env s = t.exec J s0 F env s := by
  have ev := fun env e hr => PExpr.eval_agree h F env s0 e hr
  induction t with
  | ret | illegal | wait => intro _ _ _; rfl
  | trap c v | trapAt c v =>
    intro env s hr
    simp only [PStmt.exec, ev env v (fun r h' => hr r (by simp [PStmt.refs, h']))]
  | setpc v k ih =>
    intro env s hr
    simp only [PStmt.exec, ev env v (fun r h' => hr r (by simp [PStmt.refs, h'])), h.setPc]
    exact ih _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))
  | wsreg n v k ih =>
    intro env s hr
    simp only [PStmt.exec, ev env v (fun r h' => hr r (by simp [PStmt.refs, h'])), h.wrS]
    exact ih _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))
  | wreg f i v k ih =>
    intro env s hr
    simp only [PStmt.exec, ev env i (fun r h' => hr r (by simp [PStmt.refs, h'])),
      ev env v (fun r h' => hr r (by simp [PStmt.refs, h'])), h.wrR f (hr _ (by simp [PStmt.refs]))]
    exact ih _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))
  | ite c a b iha ihb =>
    intro env s hr
    simp only [PStmt.exec, ev env c (fun r h' => hr r (by simp [PStmt.refs, h']))]
    split
    · exact iha _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))
    · exact ihb _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))
  | load sp acc n a k ih =>
    intro env s hr
    simp only [PStmt.exec, ev env a (fun r h' => hr r (by simp [PStmt.refs, h'])), h.load]
    generalize J.load s sp acc n (PExpr.eval J F env s0 a) = x
    rcases x with ⟨e | v, s'⟩
    · rfl
    · exact ih _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))
  | store sp acc n a v k ih =>
    intro env s hr
    simp only [PStmt.exec, ev env a (fun r h' => hr r (by simp [PStmt.refs, h'])),
      ev env v (fun r h' => hr r (by simp [PStmt.refs, h'])), h.store]
    generalize J.store s sp acc n (PExpr.eval J F env s0 a) (PExpr.eval J F env s0 v) = x
    rcases x with ⟨_ | e, s'⟩
    · exact ih _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))
    · rfl
  | rdsreg n k ih =>
    intro env s hr
    simp only [PStmt.exec, h.rdS]
    exact ih _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))
  | rdreg f i k ih =>
    intro env s hr
    simp only [PStmt.exec, ev env i (fun r h' => hr r (by simp [PStmt.refs, h'])), h.rdR f (hr _ (by simp [PStmt.refs]))]
    exact ih _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))
  | eff n as k ih =>
    intro env s hr
    simp only [PStmt.exec, PArgs.eval_agree h F env s0 as (fun r h' => hr r (by simp [PStmt.refs, h'])),
      h.eff n (hr _ (by simp [PStmt.refs]))]
    exact ih _ _ (fun r h' => hr r (by simp [PStmt.refs, h']))

/-- Updates read and write the same on interfaces that agree on their names. -/
theorem applyUpds_agree (h : Agree I J ok) (env : List Val) (s0 : σ) (us : List Upd)
    (hr : ∀ u ∈ us, ∀ r ∈ u.refs, ok r = true) : ∀ s, applyUpds I us env s0 s = applyUpds J us env s0 s := by
  induction us with
  | nil => intro _; rfl
  | cons u us ih =>
    intro s
    simp only [applyUpds, List.foldl_cons] at ih ⊢
    have hu : u.apply I env s0 s = u.apply J env s0 s := by
      have hu := hr u (by simp)
      cases u with
      | sreg n v =>
        simp only [Upd.apply, PExpr.eval_agree h [] env s0 v (fun r h' => hu r (by simp [Upd.refs, h'])), h.wrS]
      | reg f i v =>
        simp only [Upd.apply, PExpr.eval_agree h [] env s0 i (fun r h' => hu r (by simp [Upd.refs, h'])),
          PExpr.eval_agree h [] env s0 v (fun r h' => hu r (by simp [Upd.refs, h'])),
          h.wrR f (hu _ (by simp [Upd.refs]))]
    rw [hu]
    exact ih (fun u' hu' => hr u' (by simp [hu'])) _

/-- **The causes a statement can trap with**: its own, or those its interface's accesses fail with. -/
theorem PStmt.exec_cause (I : PIface String σ) (P : String → Prop)
    (hl : ∀ s sp acc n a e s', I.load s sp acc n a = (.error e, s') → P e)
    (hs : ∀ s sp acc n a v e s', I.store s sp acc n a v = (some e, s') → P e)
    (s0 : σ) (F : List (String × Val)) (t : PStmt String) :
    ∀ (env : List Val) (s : σ) (c : String) (v : Val),
      ((t.exec I s0 F env s).1 = .trap c v ∨ (t.exec I s0 F env s).1 = .trapAt c v) → Ref.cause c ∈ t.refs ∨ P c := by
  induction t with
  | ret | illegal | wait => intro env s c v h; simp [PStmt.exec] at h
  | trap c' v' | trapAt c' v' =>
    intro env s c v h
    simp only [PStmt.exec] at h
    left
    rcases h with h | h <;> cases h <;> simp [PStmt.refs]
  | setpc _ k ih | wsreg _ _ k ih | wreg _ _ _ k ih | rdsreg _ k ih | rdreg _ _ k ih | eff _ _ k ih =>
    intro env s c v h
    simp only [PStmt.exec] at h
    rcases ih _ _ c v h with h' | h'
    · left; simp [PStmt.refs, h']
    · exact .inr h'
  | ite e a b iha ihb =>
    intro env s c v h
    simp only [PStmt.exec] at h
    split at h
    · rcases iha _ _ c v h with h' | h'
      · left; simp [PStmt.refs, h']
      · exact .inr h'
    · rcases ihb _ _ c v h with h' | h'
      · left; simp [PStmt.refs, h']
      · exact .inr h'
  | load sp acc n a k ih =>
    intro env s c v h
    simp only [PStmt.exec] at h
    split at h
    · rcases ih _ _ c v h with h' | h'
      · left; simp [PStmt.refs, h']
      · exact .inr h'
    · rename_i e s' heq
      rcases h with h | h
      · cases h; exact .inr (hl _ _ _ _ _ _ _ heq)
      · cases h
  | store sp acc n a v' k ih =>
    intro env s c v h
    simp only [PStmt.exec] at h
    split at h
    · rcases ih _ _ c v h with h' | h'
      · left; simp [PStmt.refs, h']
      · exact .inr h'
    · rename_i e s' heq
      rcases h with h | h
      · cases h; exact .inr (hs _ _ _ _ _ _ _ _ heq)
      · cases h

end agreeS

/-! ## A well-formed description names only what it declares -/

/-- What `compose_step` needs of the base: every name its terms use is declared, and every
pattern has a kind. -/
structure IsaDesc.Closed (d : IsaDesc) : Prop where
  kinds   : ∀ k ∈ d.sem.kinds, ∀ r ∈ k.body.refs, d.declares r = true
  fns     : ∀ f ∈ d.sem.fns, ∀ r ∈ f.body.refs, d.declares r = true
  effs    : ∀ e ∈ d.state.effs, ∀ r ∈ e.result.refs ++ e.upds.flatMap Upd.refs, d.declares r = true
  control : ∀ r ∈ d.controlRefs, d.declares r = true
  pats    : ∀ p ∈ d.decode.patterns, (d.kind? p.kind).isSome = true

theorem IsaDesc.refFaults_nil {d : IsaDesc} {ctx : String} {rs : List Ref} (h : d.refFaults ctx rs = []) :
    ∀ r ∈ rs, d.declares r = true := by
  intro r hr
  simp only [IsaDesc.refFaults, List.map_eq_nil_iff, List.filter_eq_nil_iff, Bool.not_eq_true',
    Bool.not_eq_false] at h
  have := h r hr
  simpa using this

/-- **A well-formed description is closed.** -/
theorem IsaDesc.WF.closed {d : IsaDesc} (h : d.WF) : d.Closed := by
  unfold IsaDesc.WF IsaDesc.faults at h
  simp only [List.append_eq_nil_iff] at h
  obtain ⟨⟨⟨⟨⟨⟨⟨_, _⟩, _⟩, hdec⟩, hund⟩, _⟩, _⟩, _⟩ := h
  simp only [IsaDesc.undeclaredFaults, List.append_eq_nil_iff, List.flatMap_eq_nil_iff] at hund
  obtain ⟨⟨⟨hk, hf⟩, he⟩, hc⟩ := hund
  refine ⟨fun k hk' => IsaDesc.refFaults_nil (hk k hk'), fun f hf' => IsaDesc.refFaults_nil (hf f hf'),
    fun e he' => IsaDesc.refFaults_nil (he e he'), IsaDesc.refFaults_nil hc, ?_⟩
  intro p hp
  simp only [IsaDesc.decodeFaults, List.append_eq_nil_iff, List.flatMap_eq_nil_iff] at hdec
  have h2 := (hdec.1.1.1.2 p hp).2
  revert h2
  cases d.kind? p.kind <;> simp

/-! ## Where the control part's names are -/

section ctl
variable {d : IsaDesc}

theorem IsaDesc.ctl_illegal : Ref.cause d.control.illegal ∈ d.controlRefs := by
  simp [IsaDesc.controlRefs]

theorem IsaDesc.ctl_fault {x : Access × String} (hx : x ∈ d.control.faults) : Ref.cause x.2 ∈ d.controlRefs := by
  unfold IsaDesc.controlRefs
  exact List.mem_append_left _ (List.mem_append_left _ (List.mem_append_left _ (List.mem_append_left _
    (List.mem_append_left _ (List.mem_append_right _ (List.mem_map.mpr ⟨x, hx, rfl⟩))))))

theorem IsaDesc.ctl_vector {r : Ref} (h : r ∈ d.control.vector.refs) : r ∈ d.controlRefs := by
  unfold IsaDesc.controlRefs
  exact List.mem_append_left _ (List.mem_append_left _ (List.mem_append_left _ (List.mem_append_right _ h)))

theorem IsaDesc.ctl_entry {u : Upd} {r : Ref} (hu : u ∈ d.control.entry) (h : r ∈ u.refs) : r ∈ d.controlRefs := by
  unfold IsaDesc.controlRefs
  exact List.mem_append_left _ (List.mem_append_left _ (List.mem_append_right _ (List.mem_flatMap.mpr ⟨u, hu, h⟩)))

theorem IsaDesc.ctl_hook {h : Hook} {r : Ref} (hh : h ∈ d.control.hooks)
    (hr : r ∈ Ref.cause h.cause :: h.cond.refs ++ h.ack.flatMap Upd.refs) : r ∈ d.controlRefs := by
  unfold IsaDesc.controlRefs
  exact List.mem_append_left _ (List.mem_append_right _ (List.mem_flatMap.mpr ⟨h, hh, hr⟩))

end ctl

/-- `find?` with two tests that agree on the list. -/
theorem find?_congr' {α : Type} {p q : α → Bool} : ∀ {l : List α}, (∀ x ∈ l, p x = q x) → l.find? p = l.find? q
  | [], _ => rfl
  | x :: xs, h => by
    simp only [List.find?_cons, h x List.mem_cons_self, find?_congr' (fun y hy => h y (List.mem_cons_of_mem _ hy))]

/-! ## The two descriptions' interfaces agree on the base's names -/

theorem find?_append_of_any {α : Type} {l₁ l₂ : List α} {p : α → Bool} (h : l₁.any p = true) :
    (l₁ ++ l₂).find? p = l₁.find? p := by
  rw [List.find?_append]
  obtain ⟨x, hx⟩ : ∃ x, l₁.find? p = some x := by
    cases hf : l₁.find? p with
    | some x => exact ⟨x, rfl⟩
    | none =>
      rw [List.find?_eq_none] at hf
      obtain ⟨y, hy, hpy⟩ := List.any_eq_true.mp h
      exact absurd hpy (by simpa using hf y hy)
  rw [hx]; rfl

section compose
variable (d : IsaDesc) (m : Module)

theorem refBase_agree : Agree (refBase (compose d m)) (refBase d) d.declares where
  pc _ := rfl
  npc _ := rfl
  setPc _ _ := rfl
  rdS _ _ := rfl
  wrS _ _ _ := rfl
  load _ _ _ _ _ := rfl
  store _ _ _ _ _ _ := rfl
  param n h := by
    simp only [refBase, IsaDesc.paramVal, IsaDesc.param?]
    rw [show (compose d m).config.params = d.config.params ++ m.params from rfl, find?_append_of_any h]
  rdR f h s i := by
    simp only [refBase, IsaDesc.rdFile, IsaDesc.file?]
    rw [show (compose d m).state.files = d.state.files ++ m.files from rfl, find?_append_of_any h]
  wrR f h s i v := by
    simp only [refBase, IsaDesc.wrFile, IsaDesc.file?]
    rw [show (compose d m).state.files = d.state.files ++ m.files from rfl, find?_append_of_any h]
  call _ _ _ _ := rfl
  eff _ _ _ _ := rfl

theorem refCall_agree (hc : d.Closed) : Agree (refCall (compose d m)) (refCall d) d.declares :=
  let hb := refBase_agree d m
  { hb with
    call := fun f h s as => by
      simp only [refCall, IsaDesc.fn?]
      rw [show (compose d m).sem.fns = d.sem.fns ++ m.fns from rfl, find?_append_of_any h]
      cases hf : d.sem.fns.find? (·.name == f) with
      | none => rfl
      | some fn =>
        dsimp only
        exact PExpr.eval_agree hb [] as s fn.body (hc.fns fn (List.mem_of_find?_eq_some hf)) }

theorem refIface_agree (hc : d.Closed) : Agree (refIface (compose d m)) (refIface d) d.declares :=
  let hb := refCall_agree d m hc
  { hb with
    eff := fun e h s as => by
      simp only [refIface, IsaDesc.eff?]
      rw [show (compose d m).state.effs = d.state.effs ++ m.effs from rfl, find?_append_of_any h]
      cases hf : d.state.effs.find? (·.name == e) with
      | none => rfl
      | some ef =>
        dsimp only
        have hr := hc.effs ef (List.mem_of_find?_eq_some hf)
        simp only [List.mem_append, or_imp, forall_and] at hr
        rw [PExpr.eval_agree hb [] as s ef.result hr.1,
          applyUpds_agree hb as s ef.upds (fun u hu r hr' => hr.2 r (List.mem_flatMap.mpr ⟨u, hu, hr'⟩)) s] }

/-! ## The step -/

/-- Whether a module's encodings take a word of `n` parcels: one of its patterns or illegal
encodings matches it. -/
def Module.claims (m : Module) (n w : Nat) : Bool :=
  m.patterns.any (·.matches n w) || m.illegal.any (·.matches n w)

theorem best_mem : ∀ {l : List Pattern} {p : Pattern}, best l = some p → p ∈ l
  | [], _, h => by simp [best] at h
  | q :: qs, p, h => by
    simp only [best] at h
    split at h
    · rename_i r hr
      split at h
      · cases h; exact List.mem_cons_of_mem _ (best_mem hr)
      · cases h; exact List.mem_cons_self
    · cases h; exact List.mem_cons_self

theorem decodeWord_compose (n w : Nat) (h : m.claims n w = false) :
    (compose d m).decode.decodeWord n w = d.decode.decodeWord n w := by
  simp only [Module.claims, Bool.or_eq_false_iff, List.any_eq_false] at h
  simp only [Decode.decodeWord]
  rw [show (compose d m).decode.illegal = d.decode.illegal ++ m.illegal from rfl,
    show (compose d m).decode.patterns = d.decode.patterns ++ m.patterns from rfl, List.any_append, List.filter_append]
  have h1 : m.illegal.any (·.matches n w) = false := by
    rw [List.any_eq_false]; intro e he; simpa using h.2 e he
  have h2 : m.patterns.filter (·.matches n w) = [] := by
    rw [List.filter_eq_nil_iff]; intro p hp; simpa using h.1 p hp
  rw [h1, h2, Bool.or_false, List.append_nil]

theorem faultCause_declared (hc : d.Closed) (acc : Access) : d.declares (.cause (d.faultCause acc)) = true := by
  have hi : d.declares (.cause d.control.illegal) = true := hc.control _ IsaDesc.ctl_illegal
  simp only [IsaDesc.faultCause]
  cases hf : d.control.faults.find? (·.1 == acc) with
  | none => exact hi
  | some x => exact hc.control _ (IsaDesc.ctl_fault (List.mem_of_find?_eq_some hf))

theorem cause?_compose (c : String) (h : d.declares (.cause c) = true) : (compose d m).cause? c = d.cause? c := by
  simp only [IsaDesc.cause?]
  rw [show (compose d m).control.causes = d.control.causes ++ m.causes from rfl, find?_append_of_any h]

theorem trapEnter_compose (hc : d.Closed) (c : String) (v : Val) (epc : Nat) (s : MState)
    (h : d.declares (.cause c) = true) : (compose d m).trapEnter c v epc s = d.trapEnter c v epc s := by
  have ha := refIface_agree d m hc
  have hv : ∀ r ∈ d.control.vector.refs, d.declares r = true := fun r hr => hc.control r (IsaDesc.ctl_vector hr)
  have he : ∀ u ∈ d.control.entry, ∀ r ∈ u.refs, d.declares r = true := fun u hu r hr =>
    hc.control r (IsaDesc.ctl_entry hu hr)
  simp only [IsaDesc.trapEnter, cause?_compose d m c h]
  rw [show (compose d m).control.entry = d.control.entry from rfl,
    show (compose d m).control.vector = d.control.vector from rfl,
    applyUpds_agree ha _ s d.control.entry he s, PExpr.eval_agree ha [] _ s d.control.vector hv]
  rfl

/-- The causes the reference interface's accesses fail with are declared. -/
theorem refIface_faults (hc : d.Closed) :
    (∀ s sp acc n a e s', (refIface d).load s sp acc n a = (.error e, s') → d.declares (.cause e) = true) ∧
    (∀ s sp acc n a v e s', (refIface d).store s sp acc n a v = (some e, s') → d.declares (.cause e) = true) := by
  constructor
  · intro s sp acc n a e s' h
    simp only [refIface, refCall, refBase, IsaDesc.memLoad] at h
    split at h
    · split at h <;> (try cases h) <;> exact faultCause_declared d hc _
    · cases h; exact faultCause_declared d hc _
  · intro s sp acc n a v e s' h
    simp only [refIface, refCall, refBase, IsaDesc.memStore] at h
    split at h
    · split at h <;> (try cases h) <;> exact faultCause_declared d hc _
    · cases h; exact faultCause_declared d hc _

theorem commit_compose (hc : d.Closed) (w : Nat) (o : POutcome String) (s : MState)
    (ho : ∀ c v, (o = .trap c v ∨ o = .trapAt c v) → d.declares (.cause c) = true) :
    (compose d m).commit w o s = d.commit w o s := by
  have hi : d.declares (.cause d.control.illegal) = true := hc.control _ IsaDesc.ctl_illegal
  cases o with
  | retire | wait => rfl
  | trap c v => exact trapEnter_compose d m hc c v _ s (ho c v (.inl rfl))
  | trapAt c a => exact trapEnter_compose d m hc c _ _ s (ho c a (.inr rfl))
  | illegal => exact trapEnter_compose d m hc _ _ _ s hi

theorem execute_compose (hc : d.Closed) (s : MState)
    (hw : ∀ w n, d.fetch s = some (w, n) → m.claims n w = false) :
    (compose d m).execute s = d.execute s := by
  have ha := refIface_agree d m hc
  have hi : d.declares (.cause d.control.illegal) = true := hc.control _ IsaDesc.ctl_illegal
  simp only [IsaDesc.execute]
  rw [show (compose d m).fetch s = d.fetch s from rfl]
  cases hf : d.fetch s with
  | none => exact trapEnter_compose d m hc _ _ _ _ (faultCause_declared d hc _)
  | some wn =>
    obtain ⟨w, n⟩ := wn
    simp only
    rw [decodeWord_compose d m n w (hw w n hf)]
    cases hd : d.decode.decodeWord n w with
    | none => exact trapEnter_compose d m hc _ _ _ _ hi
    | some p =>
      simp only
      have hp : p ∈ d.decode.patterns := by
        simp only [Decode.decodeWord] at hd
        split at hd
        · cases hd
        · exact (List.mem_filter.mp (best_mem hd)).1
      have hk := hc.pats p hp
      have hkind : (compose d m).kind? p.kind = d.kind? p.kind := by
        simp only [IsaDesc.kind?]
        rw [show (compose d m).sem.kinds = d.sem.kinds ++ m.kinds from rfl, find?_append_of_any]
        simp only [IsaDesc.kind?, Option.isSome_iff_exists] at hk
        obtain ⟨k, hk⟩ := hk
        exact List.any_eq_true.mpr ⟨k, List.mem_of_find?_eq_some hk, by simpa using List.find?_some hk⟩
      rw [hkind]
      cases hk' : d.kind? p.kind with
      | none => exact trapEnter_compose d m hc _ _ _ _ hi
      | some k =>
        simp only
        have hkm : k ∈ d.sem.kinds := List.mem_of_find?_eq_some hk'
        rw [PStmt.exec_agree ha _ _ k.body [] _ (hc.kinds k hkm)]
        apply commit_compose d m hc
        intro c v ho
        rcases PStmt.exec_cause (refIface d) (fun c => d.declares (.cause c) = true)
          (refIface_faults d hc).1 (refIface_faults d hc).2 _ _ k.body [] _ c v ho with h | h
        · exact hc.kinds k hkm _ h
        · exact h

/-- **Composing a module without interrupt hooks keeps the base's step** on every instruction the
module does not add. -/
theorem compose_step (hwf : d.WF) (hh : m.hooks = []) (s : MState)
    (hw : ∀ w n, d.fetch s = some (w, n) → m.claims n w = false) :
    (compose d m).step s = d.step s := by
  have hc := hwf.closed
  have ha := refIface_agree d m hc
  simp only [IsaDesc.step]
  rw [show (compose d m).control.hooks = d.control.hooks ++ m.hooks from rfl, hh, List.append_nil]
  have hfind : ∀ (s' : MState), (d.control.hooks.find? fun h => (h.cond.eval (refIface (compose d m)) [] [] s').asBool) =
      d.control.hooks.find? fun h => (h.cond.eval (refIface d) [] [] s').asBool := by
    intro s'
    apply find?_congr'
    intro h hh'
    rw [PExpr.eval_agree ha [] [] s' h.cond (fun r hr => hc.control r (IsaDesc.ctl_hook hh'
      (List.mem_append_left _ (List.mem_cons_of_mem _ hr))))]
  rw [hfind]
  split
  · rename_i h hfh
    have hmem := List.mem_of_find?_eq_some hfh
    rw [applyUpds_agree ha [] _ h.ack (fun u hu r hr => hc.control r (IsaDesc.ctl_hook hmem
      (List.mem_append_right _ (List.mem_flatMap.mpr ⟨u, hu, hr⟩)))) _]
    exact trapEnter_compose d m hc _ _ _ _ (hc.control _ (IsaDesc.ctl_hook hmem
      (List.mem_append_left _ List.mem_cons_self)))
  · exact execute_compose d m hc _ hw

/-- The module claims no word at the pc of `s`. -/
def Module.NoClaim (d : IsaDesc) (m : Module) (s : MState) : Prop :=
  ∀ w n, d.fetch s = some (w, n) → m.claims n w = false

/-- The module claims no word at the pc of any state the base's run of `n` steps steps from. -/
def Module.NoClaimRun (d : IsaDesc) (m : Module) : Nat → MState → Prop
  | 0, _ => True
  | n + 1, s => s.done = false → m.NoClaim d s ∧ m.NoClaimRun d n (d.step s)

/-- **Runs too**: while no step of the base's run meets a word the module claims, the composed run is
the base's run. -/
theorem compose_run (hwf : d.WF) (hh : m.hooks = []) :
    ∀ (n : Nat) (s : MState), m.NoClaimRun d n s → (compose d m).run n s = d.run n s := by
  intro n
  induction n with
  | zero => intro s _; rfl
  | succ n ih =>
    intro s hs
    simp only [IsaDesc.run, runByStep]
    split
    · rfl
    · rename_i hd
      have h := hs (by simpa using hd)
      rw [compose_step d m hwf hh s h.1]
      exact ih (d.step s) h.2

end compose

end LIFT.Desc
