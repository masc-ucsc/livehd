# Pyrope tokens: what the goals of a hop that counts mean

`lhd formal verify` writes the goals of a Pyrope token as ghost registers and asserts
(`inou/prp/prp2lnast_goals.cpp`). For a token with an `order` hop, no `kill`, no `tag` hop and no
`max` up to 64, its `order` and `one` hops keep no queue: each counts the tokens that entered and left
it and follows one token, the k-th to enter, k a register that is never written. A goal proven by the solver therefore holds for every k. The modules here say what such goals
give for every run, however many tokens are in flight. They are generic: no design, no exported model.

| module | contents |
|---|---|
| `Tracker.lean` | a hop that counts: `Cycle`, `entered`/`left`, the goals `OrderOK` and `Follow R k`; `queue_law`, `queue_eq` (accepted = delivered ++ queue), `in_order` (by identities, from "for every i < j, j leaves after i"), `len_exact` (the 32-bit counters while fewer than 2^32 tokens are in flight) |
| `IdMap.lean` | identities by allocation number: lanes (`Lanes`, `queue_law_lanes`: any number of tokens per cycle, in lane order) and fork/join (`Step`, `JoinOK`, `join_law`, the identity map `status`, `joined_owes_none`) |
| `Rollback.lean` | state written early and rolled back: `Run` (writes, commits, the early state, the committed map, each identity's state), the goals `StatusOK`, `OwnerOK`, `CommitOK`; `committed_delivered`, `killed_unreachable`, `last_commit_wins`, `status_final` |

Each module ends with its `#audit_axioms` lines; `.build-proj.sh` builds the three of them.

## What is proved, and what is not

| theorem | statement | axioms |
|---|---|---|
| `Tracker.queue_law` | `OrderOK c` and `Follow R c k` for every `k` give, before every cycle `n`, `(left c n).length ≤ (entered c n).length` and `Forall₂ R ((entered c n).take (left c n).length) (left c n)` | propext, Quot.sound |
| `Tracker.queue_eq` | with `R` the equality: `entered c n = left c n ++ (entered c n).drop (left c n).length` | propext, Quot.sound |
| `Tracker.in_order` | a list of entry numbers with no number twice, where `j` at place `q` and `i < j` put `i` at a place before `q`, is `List.range` of its length | propext, Quot.sound |
| `Tracker.len_exact` | `del ≤ acc` and `acc - del < 2^32` give `(acc % 2^32 + 2^32 - del % 2^32) % 2^32 = acc - del` | propext, Quot.sound |
| `IdMap.queue_law_lanes` | `queue_law` when a cycle enters and leaves lists of tokens (lanes), with `Follow` judged at the lane the k-th token leaves from | propext, Quot.sound |
| `IdMap.join_law` | `JoinOK s k` for every `k`: every parent number below the joins before cycle `n` is below each child kind's completions before `n` | propext, Quot.sound |
| `IdMap.joined_owes_none` | with the join law, `status s n k = .joined` gives every child of `k` completed | propext, Quot.sound |
| `Rollback.committed_delivered` | `StatusOK`, `OwnerOK`, `CommitOK`: the last writer of every cell the committed map names is none or a delivered token | propext, Classical.choice, Quot.sound |
| `Rollback.killed_unreachable` | the same: a cell a cancelled token wrote last is not named by the committed map | propext, Classical.choice, Quot.sound |
| `Rollback.last_commit_wins` | `OwnerOK`, `CommitOK`: the cell named for `b` was last written by the token whose commit last changed `b` | propext, Classical.choice, Quot.sound |
| `Rollback.status_final` | a delivered identity stays delivered and a cancelled one stays cancelled | none |

Not covered:
- The link from an exported unit (`<Unit>_Goals.lean`) to these runs: a proof file states how the unit's
  cycles give `Cycle`/`Lanes`/`Step`/`Run` and discharges the goals' hypotheses from the solver's goals
  (or proves them itself). The solver's goals are checked by the solver, not replayed here.
- `kill` and an `order` hop after a `tag` hop keep a bounded queue in the solver; no unbounded law here.
- Several writes of the early state by one token, and a committed map that is not one array.
