# fp memory images: chains or trees

This note explains one choice in the fp route (the Futamura projection's residual, `route:fp`):
how the residual's state holds a memory's words. It records the study behind the choice, what was
built, what was not built, and why.

The short version:

- A memory image can be a cons chain of its words (as before) or a balanced binary tree of them.
- The fp engine's knob `fpmem:auto|tree|chain` picks one per design. `auto` is the default.
- `auto` takes trees when the RAM words that the chain's whole-table check visits per cycle are at
  least 10 per certificate node. Otherwise it keeps chains, with the same encoding and the same
  algorithm as before.
- Every trace, checkpoint and refusal is the same with trees and with chains.
- A pointer cache for chains (option B) was prototyped and measured, and not built.

## 1. The problem

The residual reads and writes memories with three primitives: `memRead`, `memWrite` and
`memWriteBE` (`ObjectLanguageSemantics`).

Before this change, an image was always a chain: `ctor 124 [w0 :: w1 :: ... :: nil, default]`.

Each access first checked every word of the chain (`valAllBV`). This check makes a malformed image
an error instead of a silently wrong read (`MemImg.valMemRead_refuses_badWords`).

An enabled write also counted the words (`valLen`), walked to the address and copied the chain up
to it.

So every access cost the whole table: O(depth) per access, enabled or not.

A visited word costs about 13 ns. A residual node costs about 1 to 3 us per cycle. So a design
whose memories are large next to its logic spends most of its cycle in these checks.

## 2. The options studied

- A, a tree table: the image is a balanced binary tree of its words. A read or a write walks
  `log2 depth` levels and checks only the word it reads.
- B, a pointer cache: keep chains, but remember the last 256 chains known to be all bit vectors,
  matched by pointer, with their lengths. A hit skips the whole-table check and `valLen`.
- Both: A for the state's memories and B for what is left.

Both options were built as unproved `@[implemented_by]` replacements of the primitives and measured
on 33 designs (section 4).

## 3. The decision

- A is built, proved, and selectable per design: the fp engine's knob `fpmem`.
- B is not built. Its gains are a small part of A's. It is slower than today on small memories and
  on hot spots high in a memory. A+B equals A within noise, because under A no state image is a
  chain any more; only ROM literals stay chains, and B does not help them.
- `fpmem:auto` uses the study's static screen. Below 10 RAM gate words per node the measured gain
  of A is under about 10%, and on the census speed rows it is under 3%. Those designs keep chains:
  the same encoding and the same algorithm as before. The only new work on a chain is one more test
  of the image's shape, which tells a tree from a chain; measured, chains cost what they cost before
  (section 4.3).

## 4. What was measured

### 4.1 The study (both prototypes)

Per-cycle time of the fp route; "x faster" is today's time over the arm's, the mean of 5 rounds
with its 95% interval. Every run of every arm gave route:ir's trace (210 traces of 33 designs).

| design | what it is | today ms/cycle | A: x faster | B: x faster | A+B: x faster |
|---|---|---|---|---|---|
| ExternalBusMem | one 16M-word memory, 127 nodes | 663.3 | 4,648 [4,609, 4,686] | 5.75 [5.72, 5.78] | 4,708 [4,615, 4,800] |
| d1m (synthetic) | 1M x 32 RAM | 124.6 | 5,013 [4,761, 5,265] | 1.77 [1.75, 1.79] | 5,039 [4,801, 5,276] |
| d64k (synthetic) | 64K x 32 RAM, 2 reads, 1 write | 4.878 | 52.3 [50.2, 54.5] | 1.38 [1.36, 1.39] | 51.0 [49.2, 52.7] |
| d4k (synthetic) | 4K x 32 RAM | 0.334 | 14.8 [14.6, 15.0] | 1.27 [1.20, 1.34] | 14.8 [14.5, 15.0] |
| rst1024 (synthetic) | 1K words, a reset loop of disabled writes | 16.7 | 5.94 [5.79, 6.09] | 4.29 [4.17, 4.41] | 5.90 [5.80, 6.00] |
| d256 (synthetic) | 256 words | 0.0384 | 1.79 [1.75, 1.83] | 0.92 [0.89, 0.96] | 1.78 [1.71, 1.84] |
| d64_r8w4 (synthetic) | 64 words, 8 reads, 4 writes | 0.0799 | 1.22 [1.19, 1.24] | 0.78 [0.77, 0.78] | 1.22 [1.21, 1.23] |
| d4k_hot (synthetic) | d4k, 90% of accesses in the top 8 words | 0.394 | 17.7 [17.5, 17.9] | 0.85 [0.84, 0.87] | 17.7 [17.4, 18.0] |
| BranchTargetBuffer | two 4K tables, 583 nodes | 1.05 | 1.66 [1.65, 1.66] | 1.16 [1.15, 1.18] | 1.66 [1.65, 1.66] |
| sram_2r1w | a 1K-word SRAM model, 27 nodes | 0.121 | 2.23 [2.19, 2.26] | 0.98 [0.98, 0.99] | 2.22 [2.20, 2.23] |
| operand_fetch_stage | 17 memories of 128 words | 1.206 | 1.10 [1.10, 1.11] | 0.92 [0.91, 0.92] | 1.10 [1.10, 1.11] |
| RegFile | 64 words, 8 reads, 4 writes | 0.229 | 1.05 [1.04, 1.06] | 0.91 [0.91, 0.92] | 1.05 [1.04, 1.06] |
| BranchPredictor (census row) | 16 memories, 122k nodes | 266.9 | 1.03 [1.02, 1.03] | 1.01 [0.99, 1.04] | 1.03 [1.02, 1.04] |
| VX_core (census row) | 1K-word memories, 50k nodes | 74.3 | 1.00 [0.98, 1.02] | 1.00 [0.99, 1.01] | 1.00 [0.97, 1.02] |
| reciprocal_rom | a 64-word ROM only | 0.0066 | 0.96 [0.89, 1.03] | 0.92 [0.86, 0.98] | 0.89 [0.84, 0.93] |

What the study found:

- A's gain is the memory share of the cycle. 13 ns times the words a design visits per cycle
  predicts that share within a few points on every design measured.
- A was never measurably slower than today. Its lowest ratio, 0.96 [0.89, 1.03], is on a ROM-only
  design that A does not touch.
- B removes the whole-table check but keeps the walk and the copy of an enabled write. The check is
  the cheap part (4 to 11 ns a word); the walk and the copy cost about 40 ns a word. So B gains 1.2x
  to 1.8x on random addresses, 4x to 8x only on low addresses or reset loops, and loses on small
  memories and high hot spots.

### 4.2 The static screen

The screen reads only the certificate (`Run/FpEngine`'s `ramGateWords`, `fpMemChoice`). For each
read, plain write and byte-enabled write, it follows the image operand through writes and loads to
its source. When the source is a RAM (`memImg`), it adds that memory's depth: the words the chain's
whole-table check visits. ROMs (`memConst`) add nothing, since they stay chains. It divides the sum
by the certificate's node count.

From about 10 words per node, A removes a tenth of the cycle or more. In the study's corpus of 141
certificates: ExternalBusMem 264,208, sram_2r1w 114, BranchTargetBuffer 28, l2_cache_read_stage
9.3, operand_fetch_stage 8.8, RegFile 6.2. Every census speed row is under 3 (BranchPredictor 2.9,
VX_core 0.18).

### 4.3 The built option A (step 32 of the census speed history)

The knob on the 7 census speed rows and on 4 benchmarks the study recommended adding. The arms
`fpmem:chain` and `fpmem:tree` are one binary. On the light designs a third arm runs the previous
master's binary, which has no knob: "today's master / chain" near 1 says chains cost what they
cost before. "x faster" is chain over tree per round, the mean of 5 rounds with its 95% interval.
Every run of every arm printed route:ir's trace.

| design | what it is | cycles | `fpmem:auto` picks | chain ms/cycle | tree ms/cycle | tree: x faster [95%] | today's master / chain [95%] |
|---|---|---|---|---|---|---|---|
| ExternalBusMem | one 16M-word memory, 127 nodes | 6 | trees (264,208.13 per node) | 679 | 0.14 | 4,854 [4,811, 4,897] | (one process: no master arm) |
| d64k | synthetic: 64K x 32 RAM | 400 | trees (17,873.45 per node) | 4.91 | 0.0915 | 53.79 [51.34, 56.24] | 0.997 [0.994, 1.000] |
| rst1024 | synthetic: 1K words, a reset loop | 2000 | trees (254.76 per node) | 17.4 | 2.76 | 6.32 [6.29, 6.34] | 0.994 [0.991, 0.996] |
| BranchTargetBuffer | two 4K tables, 583 nodes | 2000 | trees (28.10 per node) | 1.07 | 0.641 | 1.67 [1.65, 1.68] | 1.001 [0.992, 1.010] |
| BranchPredictor | census row | 64 | chains (2.86 per node) | 266 | 260 | 1.02 [1.01, 1.03] | (one process: no master arm) |
| Core | census row | 32 | chains (1.04 per node) | 593 | 586 | 1.01 [1.01, 1.01] | (one process: no master arm) |
| SoC | census row | 32 | chains (0.71 per node) | 917 | 918 | 1.00 [0.98, 1.01] | (one process: no master arm) |
| VX_core | census row | 128 | chains (0.18 per node) | 76.4 | 76.5 | 1.00 [0.98, 1.01] | 1.009 [0.999, 1.020] |
| Vortex | census row | 128 | chains (0.38 per node) | 102 | 100 | 1.01 [1.00, 1.02] | 1.007 [0.998, 1.016] |
| VX_cluster | census row | 128 | chains (0.38 per node) | 101 | 99.9 | 1.01 [1.00, 1.01] | 0.999 [0.992, 1.006] |
| VX_socket | census row | 128 | chains (0.38 per node) | 101 | 99.8 | 1.01 [0.99, 1.02] | 0.997 [0.984, 1.011] |

What it shows:

- Where `fpmem:auto` picks trees, they win by the memory share of the cycle, as the study
  predicted: from 1.67x (BranchTargetBuffer) to about 4,850x (ExternalBusMem).
- Where it keeps chains (every census speed row), trees would gain 0% to 2%, within or near the
  noise. So nothing is lost by keeping chains there. (Core and SoC were measured twice: the first
  runs overlapped another job's large build, with a 1-minute load up to 95, and gave wide
  intervals, 1.00x [0.93, 1.08] and 1.03x [0.91, 1.16]; the table holds the rerun at a load of
  about 7.)
- On chains, the extra shape test in the primitives costs under 1%: today's master over chains is
  0.994 to 1.009 on the light designs.
- A tree costs a little more to build: on ExternalBusMem the load and step 0 take 7.8 s with
  trees and 5.8 s with chains (16M words; the whole-table check and the build run once).

## 5. How A is built

### 5.1 The representation

`MemImg` has a third field, `tree : Bool := false`. It says how the image is encoded, not what it
means: `denote`, `get` and every operation on the words ignore it, and the writes keep it.

`MemImg.encMemImg m` is the chain (`encChain`) when `m.tree` is false, as before. When it is true it
is `encTree`: `ctor 127 [tree, default, int n, int h]`.

The tree holds the `n` words at the leaves of a binary tree of height `h`, the least `h` with
`n ≤ 2 ^ h` (`MemTree.height`). An inner node is `cons l r`. Word `x` sits at the path of `x`'s bits
from bit 0 up: a clear bit goes left, a set bit right. A subtree that holds no word is one leaf, the
default. A full RAM (`2 ^ aw` words) has no such leaf.

`MemTree.bld` builds the tree from the words, by index (the specification). `MemTree.bldA` builds
the same tree from an array, visiting each word once (`bldA_eq`). Compiled code runs `bldA`
(`encTree_eq_fast`, a `@[csimp]` theorem).

`MemImg.decMemImg` decodes both. A tree decodes only when it is exactly the tree `encTree` gives
for its words, so the codec stays canonical (`MemRunFast.canonical_memImg`).

### 5.2 The primitives

Each primitive has a second case, for a four-field image with tag 127 (`memTreeRead`,
`memTreeWrite`, `memTreeWriteBE`). The chain case is unchanged.

- A read walks `h` levels to its word (`MemTree.get`). Out of range it is the default, as on a
  chain. A disabled read is zero.
- A write in range replaces its word and copies the path to it (`MemTree.set`). An enabled write
  out of range is refused. A disabled write returns the image itself.
- A byte-enabled write reads the old word, masks, and writes.

`MemTree.get_bld` and `MemTree.set_bld` prove the walk and the update against the words. With them
every bridge theorem keeps its statement and now holds for both encodings: `valMemRead_eq`,
`evalPrim_memRead`, `valMemWrite_eq`, `valMemWriteBE_eq`, `evalPrim_memWriteBE`,
`valMemWrite_disabled`, `valMemWriteBE_disabled`, `valMemWrite_refuses_outOfRange` and
`valMemWriteBE_refuses_outOfRange`. Each is a case split on `m.tree`; the chain case is the
earlier proof (now `valMemRead_encChain` and its twins), the tree case new (`valMemRead_encTree`
and its twins).

### 5.3 Where the whole-table check went

On a chain, every access checks every word: `valMemRead_refuses_badWords` keeps its statement.

On a tree, the check runs once, where the tree is built. `MemImg.ofChain?` builds the tree of a
chain image only when every word of the chain is a bit vector, and so is the default; otherwise it
refuses (`ofChain?_refuses_badWords`, `ofChain?_refuses_badDefault`). The fp engine builds its
trees this way: `StateM.toTrees?` converts every image of the loaded state and refuses the state
when one image fails (`toTrees?_refuses`). A state it refuses stays chains, and the chain's
primitives then refuse it at its first access, as before.

A good tree is one `encMemImg` builds (`TreeGood`), so every word is a bit vector:

- what `ofChain?` builds is good (`ofChain?_good`, and `StateM.memsToTrees_good` for a state);
- a plain or byte-enabled write keeps a tree good (`valMemWrite_good`, `valMemWriteBE_good`);
- a read of a good tree with bit-vector operands never refuses (`valMemRead_good`).

So a run never meets a tree with a bad word. The tree primitives check only the word they read,
and that check never fails. Each of these theorems has an `#audit_axioms` line (axioms `propext`,
`Classical.choice` and `Quot.sound` only).

### 5.4 The whole-array operators, ROMs and the symbolic routes

`Op_MemLoad` and `Op_MemToBus` are object-language code in the interpreter (`memLoadO`,
`memToBusO`) that walks a chain. Each has a second alternative for a tree image, built from the
memory primitives: `loadR` writes the loaded words one by one with `memWrite`, and `packR` reads the
packed entries one by one with `memRead` (`HardwareMem`). `loadR_agree`, `packR_agree`,
`memLoadO_agree` and `memToBusO_agree` (`HardwareMemLoad`) prove them; the last two keep their
statements and hold for both encodings. A chain still takes the earlier code. So designs with these
operators may use trees too; `fpmem:auto` decides for them as for any design. (No certificate in
the study's corpus has them; `tests/gen_gap_certs.lean`'s `bulk_ok` and `bulk_bad` do, and
`tests/sym_selftest.sh` runs them with trees and with chains against route:ir.)

ROM literals (`memConst` sources) are built by the residual as chains, and stay chains. The
primitives accept both encodings, so a design may hold trees and chains at once.

The symbolic routes stay on chains. Their state layout (`Sym/Layout`'s `StMatches`) now says that a
state's images are chains, and their shape reader proves it from the symbolic image's two fields
(`Sym/Shape`'s `imgShapeOf_tree`).

### 5.5 The engine and the knob

`fpEncEngine D sim sh tree` (`Run/FpEngine`): with `tree`, `load` encodes the state's chains and
converts them (`fpEncLoadVal`, `StateM.toTrees?`). The residual is the same program on either
encoding. `view` decodes either.

`fpEncEngine_agree` and `fpEncEngine_moore_agree` cover both values of `tree`, with the same
invariant as before (`FpEncInv`: the value is `encStateM` of some state). The load's proof uses
`fpEncLoadVal_eq` (the trees of a checkpoint's chains are the encoding of the state with its images
as trees), `StateM.denote_withTrees` (that state denotes the same runtime state) and
`stateFullOKB_withTrees` (it passes the same state check). `EngineSelector_fp_agree`,
`EngineSelector_runCycles_fp` and `EngineSelector_fp_moore_agree` keep their statements.

The knob is `Knobs.fpMem : FpMem := .auto`, with the words `fpmem:auto`, `fpmem:tree` and
`fpmem:chain` (`Knobs.apply?`). `cert_trace`, `cert_run` and `dcert2_memroute` take them.
`EngineSelector` adds one note, which `cert_trace opt:stats`, `cert_run` and `dcert2_memroute`
print: `fp memory images: trees (fpmem:auto: 16384 RAM words checked per cycle over 583 nodes =
28.10 per node, at least 10)`. `loop:full` keeps chains.

A loaded tree costs a little more to build than a chain: on ExternalBusMem (16M words) the load
and step 0 take 7.8 s with trees and 5.8 s with chains. A checkpoint or a compaction decodes the
trees (O(n log n)); the bytes written are the same.

## 6. How B was built, and how a proved B would be built

B was built only in the measurement prototype (section 8). It changed no definition: the
primitives ran `@[implemented_by]` replacements selected by an environment variable.

How the prototype's B works:

- It keeps a ring of 256 entries. Each entry is a word chain known to be all bit vectors, with its
  length.
- An entry is matched by pointer: the chain at hand is the same object as the entry's
  (`ptrAddrUnsafe` in the prototype).
- A chain of at most 32 words is checked directly, without the ring.
- A gate on a longer chain scans the ring. A hit skips the whole-table check.
- A miss checks the chain, word by word, and enters it with its length.
- An enabled write enters its new chain without a check: its words are the checked ones and the
  new word, which is a bit vector.
- The cached length replaces `valLen`.
- The prototype keeps the ring in a global (an `IO.Ref`); a mode switch empties it.

How a proved B would be built (the study's plan, 450 to 600 lines):

- A cache of chains, each with a proof that it is all bit vectors and has its length; the proof is
  erased at run time.
- The check `gateC` scans the cache with `withPtrEq`: compiled code compares pointers as a
  shortcut for a comparison proved to agree on equal values, so no new axiom. `gateC` is proved
  equal to `valAllBV` and `valLen` (about 60 lines).
- `valMemSet` keeps a chain all bit vectors and keeps its length (about 40 lines).
- The three primitives with the cache, each proved equal to today's on its result, with the new
  cache good (about 120 lines); the primitive dispatch `evalPrimC` (about 40 lines).
- `evalFuelStC`: the evaluator threading the cache with the environment, and its equality
  theorem, by the same induction as `evalFuelSt_eq` (about 220 lines).
- The fp engine keeps the cache in its state, not in a global; `fpEncCore` and
  `ShareTails.stepEnc` run the cached evaluator; `fpEncEngine_agree` adds "every cached chain is
  good" to its invariant (about 100 lines).
- Nothing else changes: not the residual, the specializer, the state codec, the symbolic routes,
  or the refusal (the primitives mean what they mean today).

Why it was not built: section 3. B would still be worth reconsidering only for a design that must
keep chains and whose memories are long with low addresses or reset loops (d4k_lo 4.63x,
d64k_lo 7.54x, rst1024 4.29x in the study); A is faster on each of them.

## 7. How it was measured

- The study: 33 designs. 22 synthetic ones (one memory, combinational reads, an accumulator; the
  depth, the ports, the word width, byte enables, reset loops, write rates and address patterns
  varied) and 11 real ones chosen by the static count of 141 certificates.
- Every run of every arm compared its trace with route:ir's on the same stimulus and cycle count.
- Timing: interleaved A/B. Light designs ran one process per run (`cert_run route:fp max:<n>
  compact:0`; its loop time over the cycles), five rounds, the arms in an order rotated each round
  and reversed on odd rounds. Heavy designs ran the arms interleaved in one process after one
  specialization (step 0 and the load timed apart). Each run was pinned to one logical CPU whose
  hyperthread sibling was idle, at `nice -n19`, with `ulimit -s unlimited`, under `/usr/bin/time
  -v`. The interval is a t-based 95% interval of the per-round ratio.
- Step 32 used the same method, with the knob in place of the prototype's modes: the arms
  `fpmem:chain` and `fpmem:tree` of one binary, and on the light designs also the previous
  master's binary (today), to show that chains cost what they cost before.

## 8. Where the code and the data are

- This implementation: `ObjectLanguageSemantics` (the tree, the primitives' tree cases), `MemTree`
  (the tree's theorems), `MemImage` (the codec, the bridge, the check where a tree is built, the
  state's trees), `HardwareMem` and `HardwareMemLoad` (`loadR`, `packR`), `MemRunFast` (the
  codec's canonicity), `pass/lean/tools/HDLProof/Run/FpEngine.lean` (the engine, the screen, the
  knob's rule) and `Run/Engine.lean` (the knob).
- Tests: `tests/engine_check.lean` (the combinations `fp fpmem:tree`, `fp fpmem:tree share:off`
  and `fp fpmem:chain` in every mode, and controls that the engine loads trees and chains as asked
  and that a bad word is refused where a tree is built), `tests/run_tier.sh` (the worked example
  with `fpmem:tree` and `fpmem:chain`), `tests/ckpt_selftest.sh` (traces, byte-identical
  checkpoints and resumes across routes and memory modes), `tests/quick_selftest.sh`
  (`dcert2_memroute`'s fixtures with trees and chains, compared every cycle),
  `tests/sym_selftest.sh` (`Op_MemLoad` and `Op_MemToBus` on trees), and the guards in
  `HardwareMemLoad` (the interpreter's whole-array operators on tree images).
- The prototype: the scratch branch `fp-mem-proto`, commits 6f9966961 (A and B as
  `@[implemented_by]` replacements in `ObjectLanguageSemantics`' section "MEASUREMENT PROTOTYPE"
  and in `MemImage`), 8c2953448 and e5eb9df69 (its bench driver `fpmem_bench`). Never merged. The
  census repository keeps the three commits as patches, with the study's report and tables, in
  `experiments/fp_memory_ab/`.
- The census speed history (`Lean_speed_history.tsv`) has step 32: one row per design for
  `fpmem:tree`, and a `-` row for chains (today).
