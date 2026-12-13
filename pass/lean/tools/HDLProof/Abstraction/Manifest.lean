/-
`Abstraction.Manifest` -- a design's components, their channels and their wiring, and the
checker that accepts a manifest only when every channel is wired consistently.

A **manifest** lists components (each with its ports, read from its certificate's `_io.json`
sidecar, and its valid/ready channels over those ports), the **wires** that join a producer's
channel to a consumer's channel, the channels left open to the environment, and the ports the
environment drives outside any channel (clocks, resets, configuration inputs).

`check` returns the list of faults (empty: accepted). Each fault names what is wrong: a port index
outside the component's port table (`missingPort`), a port of the wrong direction or a handshake
bit wider than one bit (`badRole`), a wire whose ends do not carry the same fields at the same
widths (`fieldMismatch`, `widthMismatch`), a wire from a channel that is not an output or into one
that is not an input (`wireDir`), a channel that is neither wired nor open (`dangling`), a channel
wired twice or both wired and open (`doubleUse`), an input port that no channel and no environment
declaration drives (`undriven`), and a port used by two channels (`sharedPort`).

`check_sound`: `check M = [] → M.WF`, where `WF` states the same conditions as propositions over the
manifest's lists. A manifest file is read by `sym_abstract manifest` (`proof/sym_abstract.lean`),
which resolves port names against the sidecars (an unknown name is reported there, as a missing
port) and can emit a Lean file whose theorem `wf : M.WF` is `check_sound` applied to `decide`.
-/

namespace HDLProof.Abstraction

/-- A port's direction, seen from its component. -/
inductive Dir where
  | inp
  | out
deriving DecidableEq, Repr, Inhabited

/-- One port of a component (from the certificate's `_io.json`). -/
structure PortD where
  name  : String
  dir   : Dir
  width : Nat
deriving DecidableEq, Repr, Inhabited

/-- A valid/ready channel over a component's ports (indices into its port table).
`dir` is the transfer's direction seen from the component: `inp`, it receives the payload (valid
and the payload are its inputs, ready its output); `out`, it sends it. `validNeg`, `readyNeg`: the
valid (ready) port is an "empty" ("full") flag, so the transfer fires on NOT that port (a FIFO's
pop fires on `pop_i & !empty_o`, its push on `push_i & !full_o`). `fields` pairs each payload
field's name with its port. -/
structure ChanD where
  name     : String
  dir      : Dir
  valid    : Nat
  ready    : Nat
  validNeg : Bool := false
  readyNeg : Bool := false
  fields   : List (String × Nat) := []
deriving DecidableEq, Repr, Inhabited

/-- A component: its name, its port table and its channels. -/
structure CompD where
  name  : String
  ports : List PortD
  chans : List ChanD
deriving DecidableEq, Repr, Inhabited

/-- A channel reference: component index, channel index. -/
abbrev ChanRef := Nat × Nat

/-- A wire from a producer's channel to a consumer's channel. -/
structure Wire where
  src : ChanRef
  dst : ChanRef
deriving DecidableEq, Repr, Inhabited

/-- A manifest. `open_` lists the channels open to the environment; `envPorts` the
(component, port) pairs the environment drives outside any channel. -/
structure Manifest where
  name     : String
  comps    : List CompD
  wires    : List Wire
  open_    : List ChanRef
  envPorts : List (Nat × Nat)
deriving DecidableEq, Repr, Inhabited

/-- What `check` refuses, each naming its place. -/
inductive Fault where
  | missingPort (comp chan : String) (role : String) (idx : Nat)
  | badRole (comp chan : String) (role : String) (port : String)
  | noComp (where_ : String) (idx : Nat)
  | noChan (comp : String) (idx : Nat)
  | wireDir (src dst : String)
  | fieldMismatch (src dst : String)
  | widthMismatch (src dst : String) (field : String) (ws wd : Nat)
  | dangling (comp chan : String)
  | doubleUse (comp chan : String) (uses : Nat)
  | undriven (comp port : String)
  | sharedPort (comp port : String) (uses : Nat)
deriving DecidableEq, Repr, Inhabited

def Fault.render : Fault → String
  | .missingPort c ch r i => s!"missing port: {c}.{ch} {r} names port {i}, outside the port table"
  | .badRole c ch r p => s!"bad role: {c}.{ch} {r} is port {p}, of the wrong direction or width"
  | .noComp w i => s!"no component {i} ({w})"
  | .noChan c i => s!"no channel {i} in {c}"
  | .wireDir s d => s!"wire direction: {s} > {d} (a wire runs from an out channel to an in channel)"
  | .fieldMismatch s d => s!"field mismatch: {s} > {d} carry different fields"
  | .widthMismatch s d f ws wd => s!"width mismatch: {s} > {d} field {f}: {ws} bits against {wd}"
  | .dangling c ch => s!"dangling channel: {c}.{ch} is neither wired nor open to the environment"
  | .doubleUse c ch n => s!"channel used {n} times: {c}.{ch} (wired twice, or wired and open)"
  | .undriven c p => s!"undriven input: {c}.{p} is driven by no channel and no environment line"
  | .sharedPort c p n => s!"shared port: {c}.{p} plays a role in {n} channels"

/-! ## The roles a channel gives its ports -/

/-- The port a channel's role names, with the direction and the width that role needs (`none`:
any width). -/
def ChanD.roles (ch : ChanD) : List (String × Nat × Dir × Option Nat) :=
  let rdir : Dir := if ch.dir = .inp then .out else .inp
  [("valid", ch.valid, ch.dir, some 1), ("ready", ch.ready, rdir, some 1)]
    ++ ch.fields.map (fun (f, p) => ("field " ++ f, p, ch.dir, none))

/-- A role is met: the port exists, has the role's direction, and its width when one is needed. -/
def roleOK (c : CompD) (r : String × Nat × Dir × Option Nat) : Bool :=
  match c.ports[r.2.1]? with
  | none => false
  | some p => decide (p.dir = r.2.2.1) && (match r.2.2.2 with | none => true | some w => decide (p.width = w))

/-- The width of a component's port (0 when out of range). -/
def CompD.widthOf (c : CompD) (p : Nat) : Nat := (c.ports[p]?.map (·.width)).getD 0

/-- Every (channel, role port) a component's channels use, as port indices. -/
def CompD.rolePorts (c : CompD) : List Nat :=
  c.chans.flatMap (fun ch => ch.roles.map (·.2.1))

/-- The ports of component `i` that channel roles drive INTO the component: an input channel's
valid and fields, an output channel's ready. -/
def CompD.drivenPorts (c : CompD) : List Nat :=
  c.chans.flatMap (fun ch => if ch.dir = .inp then ch.valid :: ch.fields.map (·.2) else [ch.ready])

namespace Manifest

variable (M : Manifest)

def comp? (i : Nat) : Option CompD := M.comps[i]?

def chan? (r : ChanRef) : Option (CompD × ChanD) :=
  match M.comps[r.1]? with
  | none => none
  | some c => (c.chans[r.2]?).map (fun ch => (c, ch))

def refName (r : ChanRef) : String :=
  match M.chan? r with
  | some (c, ch) => c.name ++ "." ++ ch.name
  | none => s!"<{r.1}.{r.2}>"

/-- How many times a channel is used: by wires (either end) and `open_` lines. -/
def uses (r : ChanRef) : Nat :=
  (M.wires.filter (fun w => w.src == r || w.dst == r)).length + (M.open_.filter (· == r)).length

/-! ## The checker -/

/-- Faults of one component's channels: roles out of range, of the wrong direction or width. -/
def chanFaults (c : CompD) : List Fault :=
  c.chans.flatMap fun ch => ch.roles.filterMap fun r =>
    match c.ports[r.2.1]? with
    | none => some (.missingPort c.name ch.name r.1 r.2.1)
    | some p => if roleOK c r then none else some (.badRole c.name ch.name r.1 p.name)

/-- Faults of one wire. -/
def wireFaults (w : Wire) : List Fault :=
  match M.chan? w.src, M.chan? w.dst with
  | none, _ => [.noChan s!"component {w.src.1}" w.src.2]
  | _, none => [.noChan s!"component {w.dst.1}" w.dst.2]
  | some (cs, s), some (cd, d) =>
    let sn := cs.name ++ "." ++ s.name
    let dn := cd.name ++ "." ++ d.name
    let dirF := if s.dir = .out ∧ d.dir = .inp then [] else [Fault.wireDir sn dn]
    let fieldF := if s.fields.map (·.1) = d.fields.map (·.1) then
        (s.fields.zip d.fields).filterMap fun ((f, ps), (_, pd)) =>
          if cs.widthOf ps = cd.widthOf pd then none
          else some (Fault.widthMismatch sn dn f (cs.widthOf ps) (cd.widthOf pd))
      else [Fault.fieldMismatch sn dn]
    dirF ++ fieldF

/-- Every channel of every component: used exactly once. -/
def useFaults : List Fault :=
  (List.range M.comps.length).flatMap fun i =>
    match M.comps[i]? with
    | none => []
    | some c => (List.range c.chans.length).filterMap fun j =>
        let n := M.uses (i, j)
        let nm := (c.chans[j]?.map (·.name)).getD ""
        if n = 0 then some (.dangling c.name nm)
        else if n = 1 then none
        else some (.doubleUse c.name nm n)

/-- Every input port of every component is driven by exactly one source: a channel role or an
environment line; and no port plays a role in two channels. -/
def portFaults : List Fault :=
  (List.range M.comps.length).flatMap fun i =>
    match M.comps[i]? with
    | none => []
    | some c =>
      let env := (M.envPorts.filter (·.1 == i)).map (·.2)
      (List.range c.ports.length).filterMap fun p =>
        let nm := (c.ports[p]?.map (·.name)).getD ""
        let k := (c.rolePorts.filter (· == p)).length
        if k > 1 then some (.sharedPort c.name nm k)
        else if (c.ports[p]?.map (·.dir)) = some .inp ∧ ¬ (c.drivenPorts.contains p ∨ env.contains p)
          then some (.undriven c.name nm)
        else none

/-- Environment lines and open channels name existing components and ports. -/
def refFaults : List Fault :=
  (M.envPorts.filterMap fun (i, p) =>
    match M.comps[i]? with
    | none => some (.noComp "environment port" i)
    | some c => if p < c.ports.length then none else some (.missingPort c.name "environment" "port" p))
  ++ (M.open_.filterMap fun r =>
    match M.comps[r.1]? with
    | none => some (.noComp "open channel" r.1)
    | some c => if r.2 < c.chans.length then none else some (.noChan c.name r.2))

/-- The checker: every fault of the manifest, in a fixed order (empty: accepted). -/
def check : List Fault :=
  M.comps.flatMap chanFaults ++ M.wires.flatMap M.wireFaults ++ M.refFaults ++ M.useFaults
    ++ M.portFaults

/-! ## What an accepted manifest satisfies -/

/-- **A well-formed manifest**, as propositions over its lists. -/
structure WF : Prop where
  /-- every channel role names a port of its component, of the role's direction (and one bit wide
  for valid and ready) -/
  roles : ∀ c ∈ M.comps, ∀ ch ∈ c.chans, ∀ r ∈ ch.roles, roleOK c r = true
  /-- every wire joins an output channel to an input channel of existing components, carrying the
  same fields, each of the same width at both ends -/
  wires : ∀ w ∈ M.wires, ∃ cs s cd d, M.chan? w.src = some (cs, s) ∧ M.chan? w.dst = some (cd, d) ∧
    s.dir = .out ∧ d.dir = .inp ∧ s.fields.map (·.1) = d.fields.map (·.1) ∧
    ∀ fp ∈ s.fields.zip d.fields, cs.widthOf fp.1.2 = cd.widthOf fp.2.2
  /-- every channel of every component is used exactly once (by one wire end or one open line) -/
  once : ∀ i c, M.comps[i]? = some c → ∀ j < c.chans.length, M.uses (i, j) = 1
  /-- every input port is driven: by a channel role or an environment line -/
  driven : ∀ i c, M.comps[i]? = some c → ∀ p pd, c.ports[p]? = some pd → pd.dir = .inp →
    c.drivenPorts.contains p = true ∨ ((M.envPorts.filter (·.1 == i)).map (·.2)).contains p = true
  /-- no port plays a role in two channels -/
  unshared : ∀ (i : Nat) (c : CompD), M.comps[i]? = some c → ∀ p < c.ports.length,
    (c.rolePorts.filter (· == p)).length ≤ 1

theorem chanFaults_nil {c : CompD} (h : chanFaults c = []) :
    ∀ ch ∈ c.chans, ∀ r ∈ ch.roles, roleOK c r = true := by
  intro ch hch r hr
  unfold chanFaults at h
  have h1 := List.flatMap_eq_nil_iff.mp h ch hch
  have h2 := List.filterMap_eq_nil_iff.mp h1 r hr
  revert h2
  cases hp : c.ports[r.2.1]? with
  | none => simp
  | some p => cases hok : roleOK c r <;> simp_all

theorem wireFaults_nil {w : Wire} (h : M.wireFaults w = []) :
    ∃ cs s cd d, M.chan? w.src = some (cs, s) ∧ M.chan? w.dst = some (cd, d) ∧
      s.dir = .out ∧ d.dir = .inp ∧ s.fields.map (·.1) = d.fields.map (·.1) ∧
      ∀ fp ∈ s.fields.zip d.fields, cs.widthOf fp.1.2 = cd.widthOf fp.2.2 := by
  unfold wireFaults at h
  revert h
  cases hs : M.chan? w.src with
  | none => simp
  | some a =>
    cases hd : M.chan? w.dst with
    | none => simp
    | some b =>
      obtain ⟨cs, s⟩ := a
      obtain ⟨cd, d⟩ := b
      intro h
      simp only [List.append_eq_nil_iff] at h
      obtain ⟨hdir, hf⟩ := h
      have hdir' : s.dir = .out ∧ d.dir = .inp := by
        by_cases hn : s.dir = .out ∧ d.dir = .inp
        · exact hn
        · simp [hn] at hdir
      by_cases hfe : s.fields.map (·.1) = d.fields.map (·.1)
      · simp only [hfe, ite_true] at hf
        refine ⟨cs, s, cd, d, rfl, rfl, hdir'.1, hdir'.2, hfe, ?_⟩
        intro fp hfp
        have := List.filterMap_eq_nil_iff.mp hf fp hfp
        revert this
        obtain ⟨⟨f, ps⟩, ⟨g, pd⟩⟩ := fp
        by_cases hw : cs.widthOf ps = cd.widthOf pd <;> simp [hw]
      · simp [hfe] at hf

theorem check_sound (h : M.check = []) : M.WF := by
  unfold check at h
  simp only [List.append_eq_nil_iff] at h
  obtain ⟨⟨⟨⟨hc, hw⟩, _hr⟩, hu⟩, hp⟩ := h
  refine ⟨?_, ?_, ?_, ?_, ?_⟩
  · intro c hcm
    exact chanFaults_nil (List.flatMap_eq_nil_iff.mp hc c hcm)
  · intro w hwm
    exact M.wireFaults_nil (List.flatMap_eq_nil_iff.mp hw w hwm)
  · intro i c hi j hj
    unfold useFaults at hu
    have hlt : i < M.comps.length := (List.getElem?_eq_some_iff.mp hi).1
    have h1 := List.flatMap_eq_nil_iff.mp hu i (List.mem_range.mpr hlt)
    rw [hi] at h1
    have h2 := List.filterMap_eq_nil_iff.mp h1 j (List.mem_range.mpr hj)
    revert h2
    by_cases h0 : M.uses (i, j) = 0
    · simp [h0]
    · by_cases h1' : M.uses (i, j) = 1
      · simp [h1']
      · simp [h0, h1']
  · intro i c hi p pd hpd hdir
    unfold portFaults at hp
    have hlt : i < M.comps.length := (List.getElem?_eq_some_iff.mp hi).1
    have h1 := List.flatMap_eq_nil_iff.mp hp i (List.mem_range.mpr hlt)
    rw [hi] at h1
    have hplt : p < c.ports.length := (List.getElem?_eq_some_iff.mp hpd).1
    have h2 := List.filterMap_eq_nil_iff.mp h1 p (List.mem_range.mpr hplt)
    revert h2
    rw [hpd]
    by_cases hk : (c.rolePorts.filter (· == p)).length > 1
    · simp [hk]
    · simp only [hk, ite_false, Option.map_some, hdir]
      by_cases hd : c.drivenPorts.contains p = true ∨ ((M.envPorts.filter (·.1 == i)).map (·.2)).contains p = true
      · intro _; exact hd
      · simp only [List.contains_iff_mem, List.mem_map, List.mem_filter, beq_iff_eq] at hd ⊢
        intro h
        by_cases hm : p ∈ c.drivenPorts
        · exact Or.inl hm
        · exact Or.inr (by simp_all)
  · intro i c hi p hplt
    unfold portFaults at hp
    have hlt : i < M.comps.length := (List.getElem?_eq_some_iff.mp hi).1
    have h1 := List.flatMap_eq_nil_iff.mp hp i (List.mem_range.mpr hlt)
    rw [hi] at h1
    have h2 := List.filterMap_eq_nil_iff.mp h1 p (List.mem_range.mpr hplt)
    revert h2
    by_cases hk : (c.rolePorts.filter (· == p)).length > 1
    · simp [hk]
    · intro _; omega

end Manifest

end HDLProof.Abstraction
