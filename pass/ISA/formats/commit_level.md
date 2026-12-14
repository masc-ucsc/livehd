# LIFT's commit level: the commit spec, its certificate C_P and the observation map α

Instance B of LIFT's RTL theorem (`LIFT.fast_rtl_streams`, `../Shared/LIFT/RTL.lean`, milestone M3)
compares LIFT with a core at the level of retired instructions. The spec is one per profile, not
per core. A core needs only an observation map from its RVFI port and one refinement check.

| part | where | proved how |
|---|---|---|
| `CommitSpec P` = `LIFT.Commit.spec P` | `Shared/LIFT/Commit.lean` (generic) | a definition |
| the profile at commit level, `P : Sem …` | per profile (the toy: `Shared/LIFT/CommitToy.lean`; a core's: in its repository) | from the profile's own `decode`/`effect` |
| `hP`, `hEP` before the certificate | per profile (the toy: `CommitToy.refines`, `CommitToy.obeys`) | kernel, one obligation per step |
| C_P, the certificate | written by `certgen` (`Shared/commit_cert/certgen.py`) from a profile's description (the toy: `Shared/commit_cert/toy_cp.py`) | its spec facts by `sym_refmap specfacts` |
| C_P = the commit spec | per profile: certgen's translation validation and bit-vector model (`Circ.lean_model_files`; the toy: `Shared/LIFT/CommitToyCert/`), then the profile's own agreement proof | translation validation, then a bit-vector model, kernel (the toy also by evaluation, `CommitToyInterp.lean`) |
| α, the observation map | per core, in the core's repository | `sym_refmap refmap`, an F1 verdict |

## 1. The commit spec

`LIFT.Commit.spec (P : Sem A il xl nb) ow` is a channel spec (`HDLProof.Theory.Spec`) with one channel
and three events per instruction. Its state is a commit state `St` (the phase `fetch`, `mem`, `wb`,
`halt`; the architectural state `a : A`; the instruction word and the load data taken so far) and the
order: the number of instructions retired so far, modulo `2 ^ ow` (RVFI's `rvfi_order` has 64 bits).

| event | presents (`Obs`) | takes | next phase |
|---|---|---|---|
| fetch | `P.fetchOf a order`: the pc (`P.pc a`), the order, the mode (`P.mode a`), ixl (`P.ixl a`), intr (`P.intr a`) | the instruction word | mem |
| mem | the access `P.acc a insn` (address, read mask, write mask, write data) and the registers read `P.src a insn` (rs1, its value, rs2, its value) | the load data | wb |
| wb | the retirement `P.ret a insn ld`: rd, value, trap, next pc (halt is the trap) | nothing (0) | fetch, or halt on a trap; the order counts it |

- At wb the architectural state becomes `P.next a insn ld`; on a trap it becomes `P.halted`.
- In `halt` no event is allowed. A trap always halts, so no instruction is the first of a trap handler
  and RVFI's `rvfi_halt` is the trap.
- A profile gives `Sem`: `pc`, `mode`, `ixl`, `intr`, `src` (the registers a word reads, `Src.none` for
  none), `acc` (the access of a word, `Acc.none` for none), `ret`, `next`, `halted`. The load data is an
  input of `ret` and `next`, so the spec holds no memory.
- `Rec`, `Sem.record`: one instruction's commit record (what fetch presents, word, access, registers
  read, load data, retirement); `Rec.events` lists its three events.
- RVFI fields covered: `rvfi_order`, `rvfi_pc_rdata`, `rvfi_insn`, `rvfi_mode`, `rvfi_ixl`, `rvfi_intr`,
  `rvfi_rs1_addr`/`rdata`, `rvfi_rs2_addr`/`rdata`, `rvfi_mem_*`, `rvfi_rd_addr`/`wdata`, `rvfi_trap`,
  `rvfi_halt`, `rvfi_pc_wdata`. Not covered: the CSR fields (`rvfi_csr_*`).

**The certificate's words** (`Obs.ints`): nine integers per event, `[tag, w1, ..., w8]`. w1..w4 are the
first layout's; w5..w8 carry the RVFI fields added after it.

| event | tag | w1 | w2 | w3 | w4 | w5 | w6 | w7 | w8 |
|---|---|---|---|---|---|---|---|---|---|
| fetch | 0 | pc | 0 | 0 | 0 | order | mode | ixl | intr (0 or 1) |
| mem | 1 | address | read mask | write mask | write data | rs1 | rs1 value | rs2 | rs2 value |
| wb | 2 | rd | value | trap (0 or 1) | next pc | halt (the trap) | 0 | 0 | 0 |

The response is one word: the instruction word at fetch, the load data at mem, 0 at wb.

**The reference's side** (`View`): a reference state maps to a commit state between instructions
(`View.st`, phase fetch or halt) and gives the word and load data of its next step (`View.ins`).
`View.StepOK`: one step of the reference is `Sem.after` of that word. The view does not count:
`View.cref R ow` is the reference with the number of instructions its steps retired (the order), and
`View.map ow` maps its runs into the spec; `View.cengine` is its engine, with the contract. From the
reference's obligations, the counting reference's run refines the spec (`View.refines`), its annotated
trace is its records' events (`View.annot`), and its stream is its records' words (`View.stream`).
`View.cref_trace`, `View.cref_trace_recs`: a record, or a part of the records, that does not read the
order is the reference's own record.

**The memory hypothesis** (`MemIf`, `envMem`): fetches and loads are answered by a memory.
`MemIf` says how a record reads and writes it (`fetch`, `load`, `store`), and `prefetch` whether a
fetch reads the memory before the previous instruction's store, as a core that fetches the next word
while a store is still pending does. `MemIf.RecsOK`: each record's word and load data are
the memory's. `MemIf.obeysA_recs`: records with `RecsOK` obey `envMem`.

## 2. The certificate C_P

C_P is the commit spec as a DCERT4 spec certificate. It is written by `certgen`, a small Python
circuit builder (`Shared/commit_cert/certgen.py`: flops, inputs, operators, outputs; it writes the
Lean literal, the `.dcert` through `Compiler.CertIO.renderCert`, and `_io.json`).

| | C_toy (`Shared/commit_cert/toy_cp.py`) | a core profile's C_P (for example RV32I) |
|---|---|---|
| flops, in order | ph, pc, insn, ld, acc, ord (2 bits each) | ph (2), pc, insn, ld, x1..x31 (32 each), ord (64) |
| inputs | clk (0, unused), rsp (2) | clk, rsp (32) |
| outputs | ok (not halted), tag, o1..o8 | the same |
| literal | `LIFT.CommitToy.toyC_designCert` (`Shared/LIFT/CommitToyCert.lean`) | in the core's repository |

`ph` codes the phase: fetch 0, mem 1, wb 2, halt 3; `ord` is the order. `o1..o8` are `Obs.ints`'s
w1..w8; `Circ.commit_outputs` builds them from the words of the three phases. Building the order flop
and the nodes of o5..o8 after every other flop and node keeps the earlier nodes' numbering (their
slots move by a constant), so a profile's proofs written for the first layout carry over.

**C_P equals the commit step**, per profile (lake, Mathlib), in five parts; certgen writes the first two
(`Circ.lean_model_files`), and LiveHD's self-test runs them on C_toy (`Shared/LIFT/CommitToyCert/`,
`tests/commit_cert_test.sh`):
1. `TV.lean`: the reified step is `interpretDesign`'s on C_P (`F.correct`, translation validation).
2. `Nodes.lean`, `Bind.lean`, `Step.lean` (generated): on encoded states (the profile's `Enc.lean`) the
   reified step is a bit-vector model, one definition per node (`step_eq`; base lemmas in
   `Shared/LIFT/CertBV.lean`).
3. the profile's wires: the decoder fields, the register reads, the immediates, the ALU, the branch
   test, the alignment, strobes, lanes and load value, as the profile's functions;
4. the agreement: the access and retirement wires are the profile's `Sem`, by the decoder's cases;
5. phase by phase, the outputs are the event's words and the next flops the next state; C_P refines
   the commit spec, one to one; on every state that is not halted, the same events, words and next
   state.

The refinement assumes two decidable facts of the certificate (`admitsWB`, `specSideOK`). C_P's spec
facts verdict (`sym_refmap specfacts`) gives both. C_toy is small enough to be evaluated in the kernel
on every state (`CommitToyInterp.lean`, `decide +kernel`); its translation validation and bit-vector
model are gated in `Shared/LIFT/CommitToyCert/Audit.lean` (built by name with lake).

## 3. The observation map α from RVFI

A core's map is a refinement-map file (`sym_refmap refmap`, `../../lean/tools/proof/sym_refmap.lean`).
The channel and its three slots read the RVFI record. Every cycle where `rvfi_valid` is 0 is a stutter.

```
chan c allow:ok resp:rsp obs:tag,o1,o2,o3,o4,o5,o6,o7,o8 [rank:<rank>/<selector>]
slot c out:rvfi_valid resp:out:c_insn  obs:out:k0,out:c_pc,out:z,out:z,out:z,out:c_order,out:c_mode,out:c_ixl,out:c_intr
slot c out:rvfi_valid resp:out:c_rdata obs:out:k1,out:c_addr,out:c_rmask,out:c_wmask,out:c_wdata,out:c_rs1,out:c_rs1v,out:c_rs2,out:c_rs2v
slot c out:rvfi_valid resp:out:z       obs:out:k2,out:c_rd,out:c_value,out:c_trap,out:c_pcnext,out:c_halt,out:z,out:z,out:z
```

- `k0`, `k1`, `k2` are the constants 0, 1, 2; `z` is 0.
- `c_pc`, `c_insn`: `rvfi_pc_rdata`, `rvfi_insn`; `c_order`, `c_mode`, `c_ixl`, `c_intr`: `rvfi_order`,
  `rvfi_mode`, `rvfi_ixl`, `rvfi_intr`.
- `c_rs1`, `c_rs1v`, `c_rs2`, `c_rs2v`: `rvfi_rs1_addr`, `rvfi_rs1_rdata`, `rvfi_rs2_addr`,
  `rvfi_rs2_rdata`; `c_halt`: `rvfi_halt`.
- `c_addr`, `c_rmask`, `c_wmask`, `c_wdata`, `c_rdata`: `rvfi_mem_*`, data masked by its byte mask.
- `c_rd`, `c_value`: `rvfi_rd_addr`, `rvfi_rd_wdata` (0 for rd 0).
- `c_trap`, `c_pcnext`: `rvfi_trap`, `rvfi_pc_wdata`.
- On a trap, rd, value and the access are 0 (the commit spec retires nothing on a trap).
- `alpha` lines map the core's state to C_P's flops between instructions: phase fetch (halt after a
  trap's report), the pc of the next instruction to be reported, the registers before it, insn and
  ld 0, and the order (the core's count of its reports, `rvfi_order`). `init` lines start C_P at pc 0
  with every register 0 and the order 0.
- The memory hypothesis is the testbench's: the responses (`c_insn`, `c_rdata`) are the memory's
  (`hED` of `fast_rtl_streams`, with `envInts memIf mem`).

The toy instance (`pass/lean/tools/tests/fixtures/commit_toy/toyI.refmap`) is this map on a toy
core. A core that writes a register before it reports the instruction on RVFI needs a ghost register
in its map: it keeps the overwritten value until the report.
