# LIFT, RISC-V route 2: an instruction-level abstraction derived from the RTL (prefix `LIFTRVIla`)

Route 2 reads the ISA off the RTL itself. It needs no ISA spec. Its result is compared with
route 1's.

## The idea

1. Run the core's certificate symbolically, from one instruction boundary to the next. The bus
   answers are inputs.
2. Split the runs by instruction class. Within a class the control path is fixed, and only the data
   is symbolic.
3. Each class gives an update function and a cycle count:
   - the next pc;
   - the register write;
   - the bus requests;
   - the commit;
   - the exact number of cycles when the bus never waits.
   Together these are the instruction-level abstraction (ILA).
4. A checker proves each class equal to the RTL with SAT. LiveHD's verified LRAT checker accepts the
   proofs, and Lean takes the verdicts as F1 axioms.
5. Lean code is emitted per class, and a kernel proof shows it equal to the ILA.

## What each core needs

| input | what | for example (a small multi-cycle RV32I core) |
|---|---|---|
| boundary | a test on the state that marks the start of an instruction | the cycle an instruction is launched (`cpu_state == fetch && decoder_trigger`) |
| view | the architectural state read from the RTL | pc, x1..x31, the latched instruction word |
| class key | what splits instructions into classes | opcode, funct, branch taken, shift amount, size and alignment (about 80 to 250 classes) |
| boundary invariant | what holds at every boundary | mined, or taken from the RTL refinement, or found by k-induction |

## The pipeline

| step | tool | what |
|---|---|---|
| explore | `ila_explore` | concrete runs at zero bus latency give the classes and their cycle counts |
| extract | `ila_extract` | the symbolic unroll per class, written as `IExpr` into `p0.ila` and a Lean module |
| check | `ila_check` | the obligations (the class cube, each register, no early boundary, the cycle count, the invariant, coverage, reset), then LRAT, then the F1 axiom |

## The theorems

```lean
theorem runIlaOf_sound (h : runIlaOf r D B I pf = true) : ∀ s, Canon D B s → J D B s → ∀ ins, ZeroWait B ins →
  ∃ c ∈ I.classes, c.First (B.arch D s) ∧ Canon (s after c.cycles) ∧ B.arch … = c.post … ∧ busEvents … = c.events …
theorem ila_streams        : zeroWaitEvents D E N <+: (I.run arch0 E).events
theorem ila_timing_latency : commit cycles = base(class) + waits
theorem P0.fastStep_eq     : P0.fastStep = P0Ila.step
```

- **Bus waits.** One obligation shows that the state does not change while the memory is not ready.
  Then each class's cost is its base count plus the waits. A core that overlaps a shift with the
  next fetch is handled by listing the delayed handshakes.
- **Link to a bus-level ISA spec S.** The ILA is written as an event-stepped certificate, and
  refinement checking proves ILA ⊑ S. With the RTL's refinement of S, both routes then meet at S.
- **Model gap.** A refinement proved on a yosys model of the RTL is not one of lhd's export, which
  the Lean simulators use. Re-running that refinement on lhd's export closes the gap.

## Comparison with route 1 (at A-M9)

| axis | how it is measured |
|---|---|
| fidelity | each class compared with route 1's by SAT, plus differential runs; every difference gets a witness and a cause (the RTL, a choice in Sail, or a bug) |
| speed | instructions per second on the same programs |
| proof effort | hours, lines, solver time, LRAT time, memory |
| trusted base | route 1: Sail and its translation; route 2: the exporter and the F1 runs |
| coverage | route 1: the ISA as Sail defines it; route 2: what the RTL implements, custom instructions included |

## Milestones

| id | content | acceptance |
|---|---|---|
| A-M0 | scaffolding | the prefix builds under the axiom gate — done (the gate's own controls are in the quick tier) |
| A-M1 | exploration on a first core | every boundary in one class; one cycle count per class |
| A-M2 | the ILA, interpreted | equals the certificate's traces and cycles on the corpus |
| A-M3 | the checker and its self-tests | standard axioms; a toy core passes; 4 negative controls fail |
| A-M4 | the first core proved | the F1 axiom; `ila_streams` and `ila_timing` build |
| A-M5 | bus waits | the proved cost table predicts every interval under random latency |
| A-M6 | the link to S; the model gap closed | — |
| A-M7 | the fast code proved | the speed target met |
| A-M8 | the first core's other configurations | per-class equality; cycle differences explained |
| A-M9 | the comparison report | — |

## What is here

| module | what |
|---|---|
| `LIFTRVIla/Expr.lean` | `IExpr w`, the ILA's expression language at width `w`, over the state before the instruction, its word and the bus answers; `IExpr.eval`, its meaning; `IExpr.eval_x_zero` (x0 reads 0) |
| `LIFTRVIla/ISem.lean` | `IExpr` is a fragment of `ISem`'s expressions (`pass/ISA/Shared/LIFT/ISem.lean`): `IExpr.toISem` maps each node to the same `ISem` node (the word and the bus answers to `ISem` expressions the caller gives: a field, a load's value), and `IExpr.toISem_eval` proves the value kept, on any `ISem` state that agrees with the ILA's environment. So an extracted class can be an `ISem` term, for the same back end as route 1's |
| `LIFTRVIla/Audit.lean` | the axiom gate lines of this prefix's theorems |

Next: A-M1, exploration on a first core's certificate.
