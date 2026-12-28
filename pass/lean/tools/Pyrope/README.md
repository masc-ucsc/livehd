# Pyrope: the Lean library of Pyrope's formal contracts

`lhd formal verify --emit-dir lean:DIR` exports a Pyrope unit as a Lean model (`<Unit>_Lgraph.lean`)
and one statement per goal (`<Unit>_Goals.lean`): "from reset on, the goal's bit is 1 on every run".
A goal the solver leaves open, or one about every width, is proved in a Lean file that
`--set formal.proofs=Proofs.lean` checks: Lean compiles it, the kernel replays it, and only the axioms
`propext`, `Classical.choice` and `Quot.sound` count.

Proofs about pipelines repeat the same steps. This library proves them once. A design proof
chooses a theorem and supplies an invariant. The library builds on `HDLProof/Theory` (channel specs,
runs refining a spec up to stuttering, ranks).

## Layout

| module | contents |
|---|---|
| `Model.lean` | the exported shape: `Model I S O` (a unit's `next` and `comb`), `after`, `out`, the goal statement `Model.Goal`; `goal_of_after` (a Goals file's statement from `Goal`); `goal_of_inv`, `goal_of_reset_inv` (a goal from an inductive invariant), `inv_of_reset` (the invariant at every cycle) |
| `Window.lean` | a unit's run up to cycle `n` as HDLProof's run of a channel spec (`Model.window`, `window_refines`, `window_valid`), the cycles' events and what they present (`evsFrom`, `catFrom`, `annot_window`) |
| `Token.lean` | what each token rule means. Specs `fifo` (`order`, `one`) and `tagged` (`tag`); the goals of each rule as the goals mode writes them (`orderOK`, `capOK`, `stageOK`, `tagOK`) and its ghost model's update (`fifoNext`, `stageNext`, `tagNext`); conservation (`conserve`, `gone_prefix`, `left_sublist`); for a unit: `order_run`, `stage_run`, `stage_here`, `tag_run` |
| `Hops.lean` | two hops in a row (`chain_sublist`, `chain_conserve`, `two_run`) |
| `HopsN.lean` | `N` hops in a row as HDLProof's wired product (`Theory.WireN`): the chain wiring `chainPD`, the product `chainSpec`, `chain_refines` (the product refines one queue of the summed capacity), a unit's cycle as the product's events (`chainEvs`, `chain_proj`) and `chain_run` |
| `Atomic.lean` | from token-atomic claims to "the pipeline is one token at a time": the reference `oneAtATime step`, the claim `AtomicOK`, `atomic_refines`, `atomic_run`, `pipe_run` |
| `Arch.lean` | an architecture refined by a pipeline's retired tokens: `Isa` (a step and an end test), `isaSpec`, `ArchOK`, `arch_refines`, `arch_run` |
| `ArchLIFT.lean` | LIFT's references (`LIFT.IsaRef`) as the architecture: `ofRef`, `runN_ofRef` (LIFT's loop and record are `Isa.state` and `Isa.trace`), `arch_run_ref` |
| `Progress.lean` | progress from a decreasing measure: `within` (the measure falls on every waiting cycle), `within_ready` (it falls on every cycle the receiver is ready: a bound in ready cycles), `eventually` and `eventually_ready` (under justice); from HDLProof's `helpful_bound` and `channel_progress_p` |
| `Refines.lean` | what the goals of `formal.refines` mean: the lag queue's update (`lagNext`) and goals (`SameOK`, `LagOK`, `WithinOK`; by tag `tagNext`, `TagSameOK`); `cycle_ok` (a cycle of the product is a cycle of `order`), `refines_run`, `refines_prefix` (the new unit's tokens are the old one's up to stuttering), `within_run`, `within_eventually`, `within_zero` (`.within`), `tag_run`, `tag_prefix` (by tag) |
| `Points.lean` | what a point's fields mean: `kill` (`killNext`, `kill_cycle`, `kill_run`), `when` (`when_sublist`, `when_run`), `stable` (`StableOK`, `stable_run`), `beats` (`beatNext`, `beats_run`, `beats_consecutive`) |
| `Ring.lean` | ring buffers in an exported model: the model's wrap of a sum (`get_mask_low`), pointers that wrap (`ring_add`, `ring_slot_ne`), offsets in a ring (`add_ofNat_inj`, `add_ofNat_add`), 32-bit counters (`count_diff`) |
| `Bits.lean` | facts about the exported model's operators for one-cycle proofs (`bv1_cases`, `bv2_cases`, `bv_zext_self`, one-bit `|||`/`&&&` with a constant) |
| `Audit.lean` | the axiom gate: `#audit_axioms` for every theorem |
| `tests/` | `pyrope_examples_test.sh` and `examples/`: units from LiveHD's own contract tests, exported, and proof files that close their goals by citing the library |

## A proof file

For a unit `U` whose goal `g` is output `out_goal0` and whose reset is held 2 cycles:

```lean
import U_Goals
import Pyrope.Model
import Pyrope.Bits
open U_Lgraph Pyrope.Bits

def M : Pyrope.Model U_in U_state U_out := ⟨U_next, U_comb⟩
def Inv (s : U_state) : Prop := ...        -- the invariant: the design's state against the ghost models

theorem init ... : Inv (U_next x s)         -- one reset cycle establishes it
theorem step ... : Inv (U_next x s)         -- a cycle after reset keeps it
theorem bit  ... : (U_comb x s).out_goal0 = 1

theorem «U».«ensures».«g» : Goals.«U».«ensures».«g» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv (by decide)
      (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk) init step bit)
```

Take the length of the reset from the statement: `goal_of_reset_inv` gets `R` by unifying with the
Goals file's definition, and a theorem about a whole run takes `R` with `reset_on`/`reset_off`
(`Model.at_reset`, `Model.inv_from_reset`), so a change of the reset length leaves the proof valid.
The one-cycle facts are closed by splitting the one- and two-bit values (`bv1_cases`, `bv2_cases`)
and `simp (config := { decide := true }) [U_next, U_comb, flop_next, bool_to_bv1, bitvec_nonzero]`.
Check it with

```bash
LEAN_PATH=<repo>/formal/lean/.olean-dev lhd formal verify U.prp --top U --set formal.proofs=Proofs.lean
```

with the Lean of `formal/lean/lean-toolchain` on the path. `formal.proofs` runs `lean` outside
`formal/lean`, so under elan set `ELAN_TOOLCHAIN` to that toolchain.

## The worked examples

`tests/pyrope_examples_test.sh` exports each unit with `lhd formal verify --emit-dir lean:`, then
checks its proof file with `--set formal.proofs=`: every goal must be listed as proven in Lean, with
no compiled code, and the theorems below each must pass the axiom gate. The controls: a proof file
with a wrong invariant must be refused, and one with `sorry` must not count the goal it claims.

| unit (from) | rule | goals closed | library part shown |
|---|---|---|---|
| `slot` (`lhd_formal_token_test.sh`) | `one` | `token.tx.order`, `token.tx.one`, `ensures.last` | `Model` (`goal_of_reset_inv`) |
| `ff` (`lhd_formal_contracts_test.sh`) | `order`, `max=2` | `token.items.order`, `token.items.capacity`, `ensures.order`, `ensures.avail` | `Token.order_run`: items leave in order |
| `unit` (`lhd_formal_contracts_units_test.sh`, made `pub`) | `tag` | `token.op.tag.resp`, `ensures.echo` | `Token.tag_run`: on each tag, answers in order, one at a time |
| `stg` (`lhd_formal_contracts_test.sh`) | `stage` twice, with a kill | the six goals | `Hops.two_run`, `Atomic.atomic_run`: the outputs are the inputs, one token at a time |
| `ff` (again) | | | `Progress.eventually`: an item at the head leaves when the consumer takes infinitely often |
| `two` (`lhd_formal_refines_test.sh`) | `order`, no `max` (counted) | `token.t.order`, `token.t.capacity` | `Model`: an invariant over the 32-bit counters; no claim, so `Tracker.queue_law` adds only the count |
| `stg3` (written for this table: three `stage` hops, a stall) | `stage` three times | the six token goals and `ensures.payload` | `HopsN.chain_run`: the run refines the wired product of the three hops and one queue of three; what entered at `s0` is what left `s3` followed by the pipeline's tokens |
| `fifo16` (`lhd_formal_token_count_test.sh`, a FIFO of 16 entries in a memory; exported with `formal.lean.emit_cert=false`) | `order`, no `max` (counted), a claim per token | `token.items.order`, `token.items.capacity`, `ensures.data` | `Ring`; `Tracker.queue_eq`: the values that entered are the values that left followed by the ones still owed, from the claim judged for the followed token, for every value of the followed index |
| `fq` (written for this table: `ff` with a flush) | `order`, `max=2`, `kill=flush` | `token.items.order`, `token.items.capacity`, `ensures.order` | `Points.kill_left_sublist`: the items that left are a sublist of those that entered, the flushed ones gone |
| `flt` (written for this table, after `flt1` of `lhd_formal_refines_more_test.sh`) | `order`, `when=d != 0` | `token.t.order.k`, `.capacity.k`, `.order.o`, `.capacity.o` | `Points.when_run`: the tokens that left `o` are a sublist of those that left `k` (no claim: compared by number) |
| `bur` (written for this table) | `one`, `beats=two` | `token.t.order`, `token.t.one`, `ensures.payload` | `Points.beats_run`, `beats_consecutive`: a token is over at its second taken beat, and no other token moves on in between |
| `lags` (written for this table: `lag2` refines `lag1`, both without back-pressure; checked with `formal.refines=lag1`, `formal.refines_within=1`) | `formal.refines` | `refines.t`, `refines.t.lag`, `refines.t.within` of the product unit | `Refines.refines_prefix`: `lag2`'s tokens are `lag1`'s, in order, never earlier, at most two behind; `Refines.within_eventually`: each token `lag2` owes comes after at most one ready cycle |
| `core` (written for this table: no unit of the contract tests fetches its own instructions) | `stage` | `token.i.stage.ex`, `token.i.overwritten.ex` | `Arch.arch_run`: the instructions retired, in order, are the steps of its architecture |

## What is proved, and what is not

Proved (kernel-checked, only `propext`, `Classical.choice`, `Quot.sound`; every theorem in
`Audit.lean`):

| theorem | statement |
|---|---|
| `Model.goal_of_after` | a proof of `Model.Goal` is a proof of a Goals file's statement |
| `Model.goal_of_inv`, `goal_of_reset_inv`, `inv_of_reset`, `at_reset`, `inv_from_reset` | an inductive invariant gives the goal (and holds at every cycle from reset, for a reset of any length) |
| `Model.window_refines`, `window_valid`, `annot_window` | a run up to `n` whose cycles take allowed events refines the spec (HDLProof's `Exec.Refines`), its events are a valid spec run, and what they present is the cycles' own |
| `Token.conserve`, `gone_prefix`, `left_sublist`, `run_length` | along any valid run of `fifo`: in = over ++ inside; over is a prefix of in; moved on is a sublist of in; at most `cap` inside |
| `Token.fifo_cycle`, `stage_cycle`, `tag_cycle` | a cycle that passes a rule's goals is a valid spec run ending in the ghost model's state |
| `Token.order_run`, `stage_run`, `stage_here`, `tag_run` | the meaning of `order`/`one`, `stage` and `tag` for a unit, for any number of cycles and any capacity |
| `Token.tag_proj` | on one tag, `tag` is `one` |
| `Hops.chain_sublist`, `chain_conserve`, `two_run` | two hops in a row: moved on from the second is a sublist of in to the first; without a drop between them, one queue of both capacities |
| `Hops.chain_refines` | the wired product of `N ≥ 1` queues (`fifo` of capacity `caps k`), joined hop to hop, refines one queue of capacity `capSum caps N` (HDLProof's `SpecRefines`): entering and leaving the chain are the queue's events, a move between hops a stutter |
| `Hops.chain_proj`, `chain_run` | a unit's cycle as the product's events projects onto each hop's own events (the order its queue needs: an empty hop takes a token before passing it on); for `N` hops that meet `order_run`'s hypotheses, linked hop to hop with no drop before the last point, the run refines the product (`Exec.prodN_refines`) and one queue of the summed capacity (`Exec.map_refines`), what entered the first hop is what was over at the last point followed by every hop's queue, and at most `capSum caps N` tokens are in the chain |
| `Atomic.atomic_refines`, `atomic_run`, `pipe_run` | token-atomic claims: the unit refines the one-token-at-a-time machine up to stuttering, retires its results on a sublist (a prefix without drops) of what it accepted |
| `Arch.arch_refines`, `arch_run`, `ArchLIFT.arch_run_ref` | a pipeline whose retiring tokens are steps refines the architecture; what they show is the architecture's trace (LIFT's `IsaRef.trace` for a LIFT reference) |
| `Progress.within`, `Progress.eventually` | a waiting token fires within the measure (falling every cycle), or eventually under justice (falling on helpful cycles) |
| `Progress.within_ready`, `eventually_ready` | a waiting token fires before the receiver is ready more times than the measure (falling on every ready cycle); under justice of readiness, it fires, after at most that many ready cycles |
| `Points.kill_cycle`, `kill_run`, `kill_left_sublist` | in an `order` hop whose tokens may be killed anywhere, what moved on followed by the queue is a sublist of what entered |
| `Points.when_sublist`, `when_run` | the tokens that enter a `when` hop, and those that move on from it, are a sublist of those that left the previous point |
| `Points.stable_run` | with `token.<t>.stable.<p>` on every cycle, a token presented and not taken keeps its values until it is taken |
| `Points.beats_run`, `beats_consecutive` | from the cycle a burst of `N` beats starts, the beats left plus the beats taken are `N` (the token is over at its `N`-th taken beat); no token moves on while a burst is under way |
| `Ring.get_mask_low`, `ring_add`, `ring_slot_ne`, `add_ofNat_inj`, `add_ofNat_add`, `count_diff` | a mask of value `2^k - 1` keeps the low `k` bits; a pointer plus `j` wraps around `2^b`; two slots at different offsets below `2^b` differ; offsets add; the 32-bit difference of two wrapping counters is the count below 2^32 |
| `Refines.cycle_ok`, `refines_run`, `refines_prefix` | a cycle that passes `refines.<t>` and `.lag` is a cycle of `order` whose tokens are the old version's events and leave as the new version's; over any run the old version's events are the new version's followed by the lag queue, at most `max` of them: the new version's events are a prefix of the old one's (equal up to stuttering) |
| `Refines.within_run`, `within_eventually`, `within_zero` | `.within`: the token at the head of the lag queue is delivered by the new version before the receiver is ready `N - age` more times, and, under justice, it is delivered; with `N = 0` the queue stays empty and the two versions' events are equal cycle by cycle |
| `Refines.tag_run`, `tag_prefix` | by tag: on the followed tag, the version that is ahead has shown the other's events followed by the queue; one stream is a prefix of the other |

Not covered:
- The link between the ghost model `lhd` exports and the rule specs is per unit: a proof file reads the
  ghost registers (`st_flop_<n>`) and shows their update is `fifoNext`/`stageNext`/`tagNext`. A
  generated lemma per token declaration would remove that step; `lhd` does not emit one.
- `Token.order_run` speaks of a hop whose ghost keeps every token: `order` with `max` up to 64, a
  hop with a kill, or an `order` hop after a `tag` hop. An `order` hop without `max` (or with a
  larger one) counts its tokens and follows one arbitrary token; its law is `Tracker.queue_law`
  (`queue_eq` with the claim `head == x`), which a proof file cites instead; the worked example
  `fifo16` does. A model with a memory compiles against `.olean-dev` only when exported without its
  certificate part (`formal.lean.emit_cert=false`): the certificate decodes the memory with
  OpBridge, which needs Mathlib.
- `tag`'s ghost keeps the values of one arbitrary tag; `tag_run` speaks of a model with every tag's
  values (a design's own registers in the example), not of that ghost.
- `stable`: `Points.stable_run` is proved, but no worked example has it (a fluid unit, whose ports are
  points with `stable`, would be the natural one). Program order (`program_order`, an `order` hop
  after a `tag` hop) is `Tracker.in_order`, with no worked example. A fluid port as a point is a point
  like any other once the unit is desugared (the rules' theorems apply); no worked example has one.
- `kill` together with `beats` at one point is open in the goals mode, so nothing here covers it.
- `HopsN.chain_run` composes hops with no drop before the last point; a chain with a drop (or a kill)
  between hops is composed by the conservation laws of `Hops.lean`, hop by hop (`chain_sublist`).
- `Progress.within`/`eventually` take the waiting predicate and the measure from the proof file; no
  Pyrope syntax (`progress[op](within=N)` is reserved) generates them. `formal.refines_within=N` is
  the one goal that bounds progress; `Refines.within_run` takes the age of the head (the ready cycles
  it waited) from the proof file, which reads it from the product's counter and stamps.
- The example of `formal.refines` is a pair of units without back-pressure, so its product keeps no
  token on the input side. A pair whose versions take tokens at different cycles (`two` and `one`
  of `lhd_formal_refines_test.sh`) also needs an invariant over the product's input queue; the
  theorems of `Refines.lean` do not depend on it. The context form (`formal.refines_context`)
  writes the same goals over the caller's tokens, so the same theorems apply; no example has it.
- The one-cycle facts of the examples are closed by case splits and `simp`; a unit with wide control
  state needs an invariant over fewer cases or another tactic.
