# Abstraction: manifests, channels, templates and the search

The abstraction driver turns a design's RTL into proved abstractions of its components. Its steps,
and the tool that does each:

| step | tool | trusted? |
|---|---|---|
| the design's components and wiring | a manifest, checked by `sym_abstract manifest` (`HDLProof/Abstraction/Manifest.lean`) | yes: `Manifest.check_sound` |
| each component's channels | `scripts/abs_channels.py`, from the certificate's port table | no: the manifest check and the refinement check decide |
| candidate abstractions: the template language L | `scripts/abs_dsl.py` (axes, lattices, families; a point's spec certificate, step module, channel lines, readable Lean model); `HDLProof/Abstraction/Templates.lean` (the family `buffers` as a `Theory.Spec`, its order lemmas) | the Lean lemmas yes; the generators no |
| the RTL x spec product | `scripts/abs_product.py` | no: it decides nothing |
| storage structures, candidate maps and invariants | `scripts/abs_search.py` | no |
| the cheap oracle (falsify, mine, replay) | `scripts/abs_sim.py` (Verilator) | no |
| IC3 seeded with candidate equalities | `scripts/abs_ic3.py` (rIC3) | no |
| Houdini | `sym_verify conj:<spec> houdini` (`HDLProof/Kit/Houdini.lean`) | the last round's verdict: yes (`runConjTOf_sound_ref`) |
| the refinement of a chosen point | `sym_refmap refmap` | yes |
| one component, end to end (family `buffers`) | `scripts/abs_leaf.py` | its verdicts are the checkers' |
| adequacy: component-level CEGAR | `scripts/abs_cegar.py` | the final vector's check: `sym_verify conj: houdini` |

## Manifests

A manifest file lists a design's components, their channels, the wires between channels, the
channels open to the environment and the ports the environment drives outside any channel. One
directive per line; `#` starts a comment; paths are relative to the file.

| directive | meaning |
|---|---|
| `manifest <name>` | the manifest's name (default: the file's stem) |
| `comp <name> <cert>` | a component: the certificate whose `_io.json` sidecar gives its port table (inputs, then outputs, by ordinal); the certificate itself is not read |
| `chan <comp> <chan> in\|out valid:[!]<port> ready:[!]<port> [fields:<field>=<port>,...]` | a channel of a component. `in`: the component receives the payload (valid and the fields are its inputs, ready its output); `out`: it sends it. `!` marks a flag whose negation is the handshake bit (`ready:!full_o`, `valid:!empty_o`). The transfer fires on valid and ready |
| `wire <comp>.<chan> > <comp>.<chan>` | a wire from an `out` channel to an `in` channel: valid to valid, ready back, each field to the field of the same name |
| `open <comp>.<chan>` | a channel the environment drives or takes |
| `env <comp> <port>,...` | inputs the environment drives outside any channel (clocks, resets, configuration) |

`sym_abstract manifest <file> [emit:<file.lean>] [ns:<Namespace>]` resolves every port name against
the sidecars, builds an `Abstraction.Manifest` and runs `Manifest.check`. It refuses a manifest
with one line per fault:

| fault | meaning |
|---|---|
| `missing port` | a channel role names a port the component's sidecar does not have |
| `bad role` | a valid or ready port of the wrong direction or not one bit wide, or a field of the wrong direction |
| `wire direction` | a wire that does not run from an `out` channel to an `in` channel |
| `field mismatch` | a wire whose two ends carry different field names (in order) |
| `width mismatch` | a field of different widths at a wire's two ends |
| `dangling channel` | a channel neither wired nor open |
| `channel used n times` | a channel wired twice, or wired and open |
| `undriven input` | an input that no channel role and no `env` line drives |
| `shared port` | a port that plays a role in two channels |

Results: `MANIFEST OK` (exit 0), `MANIFEST REFUSED: <n> fault(s)` (exit 1), a syntax error (exit 2).
With `MANIFEST OK`, `emit:` writes a Lean file that defines the manifest as a literal and proves
`wf : M.WF` by `Manifest.check_sound M (by decide)`: the kernel evaluates the checker on the
literal, so the theorem's axioms are the standard ones. `Manifest.WF` states the conditions above as
propositions over the manifest's lists (`roles`, `wires`, `once`, `driven`, `unshared`).

## Channel inference

`scripts/abs_channels.py <cert | _io.json> [--name <comp>] [--manifest | --json]` groups a
component's ports into channels by their names and directions. The families, in the order it
tries them (a port joins at most one channel):

| family | ports | fires on |
|---|---|---|
| valid/ready | `<p>valid<s>` and `<p>ready<s'>` of opposite directions (`<s>` empty, `_i` or `_o`) | valid & ready |
| req/gnt | `<p>req<s>` and `<p>gnt<s'>` of opposite directions | req & gnt |
| push/full | an input `<p>push<s>` and an output `<p>full<s'>` | push & !full |
| pop/empty | an input `<p>pop<s>` and an output `<p>empty<s'>`; the channel sends | !empty & pop |
| valid only | `<p>valid<s>` or `<p>rvalid<s>` without a ready: always taken | valid |

A prefixed channel's payload is every other port of its prefix in the valid port's direction (field
`<name>` of `<p><name><s>`). An unprefixed channel's payload is the data port of its direction
(`data_i` for a channel that receives, `data_o` for one that sends). Ports left over (clocks,
resets, configuration inputs, status outputs) are listed after the channels. A channel with an `id`
field is marked `key:id`: a spec with one channel per ID splits it there. `--manifest` prints the
channels as `chan` lines and the left-over inputs as an `env` line (a valid-only channel has no
ready port; its inputs go to the `env` line).

The inference proposes; the manifest check and the refinement checks decide. A wrong grouping shows
up as a manifest fault (a width mismatch at a wire, an undriven input) or as a failed refinement.

## The template language L (`scripts/abs_dsl.py`)

An **axis** is a chain of options from the most precise to the coarsest (`Axis`; a numeric axis such
as a capacity has the smaller bound as the more precise option). A **point** picks one option per
axis; `Lattice.le`, `lower_covers`, `upper_covers` give the product order. A **family** turns a point
and the component's parameters into a `Spec`: registers with their `init`, wires, Moore outputs, and
per register an ordered list of (event condition, next value). From it:
- `Spec.verilog()`: the spec certificate's source (stepped once per event by `sel`, response words
  as inputs), `Spec.chan_lines()` and `Spec.specfacts()`: its `chan` lines and `.specfacts` file;
- `Spec.step_verilog()`: the same step as a combinational module (registers in, `nx_<reg>` out),
  for the product; `Spec.product_spec()`: what `abs_product.py` reads;
- `Family.lean()`: a readable Lean model; `Family.refmap_skeleton()`: the `.refmap`'s `chan`, `slot`,
  `req` and `group` lines (the `alpha` lines come from the search).
The generic family `buffers` (independent streams; per stream: order `fifo` < `bag`, data
`unchanged` < `free`, capacity N < N+1) is `HDLProof.Abstraction.Templates.buffersSpec` on the Lean
side, where `cap_mono` and `bag_of_fifo` prove that a coarser point allows every event a finer one
allows, with the same next state (so soundness is an up-set: a point at least as coarse as a sound
one is sound). A design family is a Python module registering a `Family` subclass
(`--family-module`). A `bag` pop presents the entry its response word picks, so the spec is not
Moore on that channel (`sym_refmap specfacts` refuses it); a bag point is checked as an interface
constraint in a product (below), not as a certified spec.

## The product and the search

`abs_product.py <product.json> <base.sv> <module> <out>`: the implementation's observed top with the
spec stepped inside it, once per slot in slot order, from a copy of the spec's state (`ss_*`, all
zero at the start; `free_init` gives a register whose `init` is free its map value at the start).
Observer outputs: `p_ok` (every firing slot allowed in the state reached so far, with its observed
words), `p_asm` (the assumptions), `c_<name>` (candidate equality: spec register = implementation
expression), `i_<name>` (implementation invariant candidate). With several specs (`specs`), each
has its own state, its `p_ok<prefix>`, and candidates name their spec: one chain per interface
constraint, decided together by Houdini. A conjunct set containing `p_ok` that `sym_verify conj:`
proves inductive gives the map (the kept equalities) and its invariant (the kept implementation
conjuncts) for `sym_refmap refmap`, whose step obligations hold under them.

The oracles, from cheap to trusted, each returning a record (verdict, time, memory, obligations,
clauses, witness):
1. `abs_sim.py`: Verilator, every register 0, random inputs (the assumption output drawn again
   until it holds); `--prop` stops at the first cycle the property is 0 (a real trace: a
   refutation); `--watch` reports each output's first 0 (candidates a real trace refutes);
   `--record` mines values (constant payloads); `--stim` replays a trace (a counterexample of
   `sym_verify`, a witness of `abs_ic3.py`).
2. `sym_verify <cert> <out> base k:...` (a bounded search from the start, replayed on the
   projection's simulator, `cex_inputs.tsv`) and `abs_ic3.py` (rIC3; `--seeded`: IC3 on the
   conjunction of `p_ok` and the candidates, each counterexample replayed on Verilator to drop the
   candidates it violates, until IC3 proves the rest or refutes `p_ok`): untrusted.
3. `sym_verify conj:... houdini` (the kept set is a verdict) and `sym_refmap refmap`/`specfacts`
   (the refinement, F1 on the Lean literals with `emit:f1:... lit`): trusted.

**Houdini over interface constraints.** For each axis option to test, one spec chain at the point
that is precise on that option and coarse elsewhere, with its candidate equalities; the kept
chains are sound constraints (a checked verdict). A dropped constraint goes to the bounded search:
a counterexample from the start is a real trace (refuted, with its witness); none within the bound
is `unknown`, never a verdict. The faithful point is the conjunction of the sound constraints
(soundness of an AND is soundness of each part, and the order lemmas make soundness an up-set).

**Component-level CEGAR for adequacy** (`abs_cegar.py`, chains of `buffers` components): the
components' abstractions wired into one abstract system (each cycle one event, a wire stepping both
ends, the assumption that the event is allowed), the goal as a spec over the outer events. From the
coarse end, each counterexample of the goal (rIC3) is replayed under every sound one-step
refinement of every component (at least as coarse as the component's faithful point); the first
that excludes it is taken. Once the goal holds, every one-step coarsening is tried and kept if the
goal still holds: the result is locally maximal, each rejected coarsening with its counterexample.
The final vector is checked by `sym_verify conj: houdini` on the system with the equalities "the
goal's queue is the components' queues, the later component's first" and the components' own facts.

## Records and tables

`abs_leaf.py` writes `leaf.json` (every step's record) and `lattice.tsv` (constraint, verdict, how,
witness); `abs_cegar.py` writes `cegar.json` and `adequacy.tsv` (step, phase, vector, goal holds or
fails, the change, the witness). A design repository keeps them per component as
`<component>.lattice.tsv` and per goal as `<goal>.adequacy.tsv`; a rerun must reproduce them.
