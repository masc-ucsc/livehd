# Pyrope tokens: what the goals of tokens by identity and age mean

`lhd formal verify` writes the goals of a Pyrope token as ghost registers and asserts
(`inou/prp/prp2lnast_goals.cpp`). A token's identity is the order in which it was accepted (its
age). An `order` or `one` hop keeps no queue: it counts the tokens that entered and left it, and
the youngest ones a `kill` takes, and follows one token, the k-th to enter, k a register that is
never written. An `order` hop after a `tag` hop keeps a map by tag, each token with its age, and
the oldest one is at the point. A goal proven by the solver therefore holds for every k, tag and
identity. The modules here say what such goals give for every run, however many tokens are in
flight. They are generic: no design, no exported model.

| module | contents |
|---|---|
| `Tracker.lean` | a hop that counts: `Cycle`, `entered`/`left`, the goals `OrderOK` and `Follow R k`; `queue_law`, `queue_eq` (accepted = delivered ++ queue), `in_order` (by identities, from "for every i < j, j leaves after i"), `len_exact` (the 32-bit counters while fewer than 2^32 tokens are in flight). With kills: `KCycle`, `kstep`, `krun`, `kdelivered`, `kcancelled`, the invariant `KInv`; `kinv_run`, `kill_final`, `kill_in_order`, `kill_oldest` |
| `IdMap.lean` | identities: lanes (`Lanes`, `queue_law_lanes`), fork/join by count (`Step`, `JoinOK`, `join_law`, the identity map `status`, `joined_owes_none`) and by identity at any later point (`join_any`); order by age (`AgeOK`, `age_order`, `AgeLanesOK`, `age_order_lanes`, `tag_order`) |
| `Rollback.lean` | state written early and rolled back: `Run` (several writes and commits a cycle, the early state, the committed map, each identity's state), the goals `StatusOK`, `OwnerOK`, `CommitOK`; `committed_delivered`, `killed_unreachable`, `last_commit_wins`, `last_commit_committed`, `status_final` |

Each module ends with its `#audit_axioms` lines; `.build-proj.sh` builds the three of them.

## What is proved, and what is not

| theorem | statement | axioms |
|---|---|---|
| `Tracker.queue_law` | `OrderOK c` and `Follow R c k` for every `k` give, before every cycle `n`, `(left c n).length ≤ (entered c n).length` and `Forall₂ R ((entered c n).take (left c n).length) (left c n)` | propext, Quot.sound |
| `Tracker.queue_eq` | with `R` the equality: `entered c n = left c n ++ (entered c n).drop (left c n).length` | propext, Quot.sound |
| `Tracker.in_order` | a list of entry numbers with no number twice, where `j` at place `q` and `i < j` put `i` at a place before `q`, is `List.range` of its length | propext, Quot.sound |
| `Tracker.len_exact` | `del ≤ acc` and `acc - del < 2^32` give `(acc % 2^32 + 2^32 - del % 2^32) % 2^32 = acc - del` | propext, Quot.sound |
| `Tracker.kinv_run` | a hop where the oldest token leaves, a kill takes the youngest `cut`, and a token enters keeps `KInv` on every cycle: live identities increase, every delivered one is older than every live one, no cancelled one is live, delivered ones increase | propext, Quot.sound |
| `Tracker.kill_final` | an identity delivered or cancelled by cycle `m` is in the hop at no cycle `n ≥ m` | propext, Quot.sound |
| `Tracker.kill_in_order` | the delivered identities increase: in age order among the tokens not killed | propext, Quot.sound |
| `Tracker.kill_oldest` | every token in the hop is younger than every delivered one | propext, Quot.sound |
| `IdMap.queue_law_lanes` | `queue_law` when a cycle enters and leaves lists of tokens (lanes), with `Follow` judged at the lane the k-th token leaves from | propext, Quot.sound |
| `IdMap.join_law` | `JoinOK s k` for every `k`: every parent number below the joins before cycle `n` is below each child kind's completions before `n` | propext, Quot.sound |
| `IdMap.joined_owes_none` | with the join law, `status s n k = .joined` gives every child of `k` completed | propext, Quot.sound |
| `IdMap.join_any` | the join goal for every parent identity: a parent that reached its join point (any point) has every child finished, then and after | none |
| `IdMap.age_order` | `AgeOK` (a delivered token was not gone and is gone after; every older token is gone when one is delivered): the identities a point delivers increase | none |
| `IdMap.age_order_lanes` | the same with several deliveries a cycle, oldest first | none |
| `IdMap.tag_order` | within one tag: the tokens of a tag are delivered in the order they were accepted | none |
| `Rollback.committed_delivered` | `StatusOK`, `OwnerOK`, `CommitOK`: the last writer of every cell the committed map names is none or a delivered token | propext, Classical.choice, Quot.sound |
| `Rollback.killed_unreachable` | the same: a cell a cancelled token wrote last is not named by the committed map | propext, Classical.choice, Quot.sound |
| `Rollback.last_commit_wins` | `OwnerOK`: the cell named for `b` was last written by the token that committed when `b` last changed | propext, Classical.choice, Quot.sound |
| `Rollback.last_commit_committed` | `CommitOK`: when an entry changes, the token `last_commit_wins` names committed in that cycle | none |
| `Rollback.status_final` | a delivered identity stays delivered and a cancelled one stays cancelled | none |

Several cells per token, several write ports and several arrays are one run whose cycle holds a list
of writes and whose cell type names the array; several committed maps are one map whose index names
the map.

Not covered:
- The link from an exported unit (`<Unit>_Goals.lean`) to these runs: a proof file states how the unit's
  cycles give `Cycle`/`KCycle`/`Lanes`/`Step`/`Run` and discharges the goals' hypotheses from the solver's
  goals (or proves them itself). The solver's goals are checked by the solver, not replayed here.
- A `kill` that may take a token without every younger one keeps a bounded queue in the solver; no
  unbounded law here.
