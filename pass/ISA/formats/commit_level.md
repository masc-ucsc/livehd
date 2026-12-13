# LIFT's commit level: the commit spec, its certificate C_P and the observation map α

Instance B of LIFT's RTL theorem (`LIFT.fast_rtl_streams`, `../Shared/LIFT/RTL.lean`, milestone M3)
compares LIFT with a core at the level of retired instructions. The spec is one per profile, not
per core. A core needs only an observation map from its RVFI port and one refinement check.

| part | where | proved how |
|---|---|---|
| `CommitSpec P` = `LIFT.Commit.spec P` | `Shared/LIFT/Commit.lean` (generic) | a definition |
| the profile at commit level, `P : Sem …` | per profile (`pico`: `LIFTRVSail/Pico_Commit.lean`) | from the profile's own `decode`/`effect` |
| `hP`, `hEP` before the certificate | per profile (`PicoCommit.refines`, `PicoCommit.obeys`) | kernel, one obligation per step |
| C_P, the certificate | written by `certgen` (`Shared/commit_cert/certgen.py`); pico: `commit_cert/pico_cp.py` | its spec facts by `sym_refmap specfacts` |
| C_P = the commit spec | pico: `LIFTRVSail/Pico_Commit_Cert/` (`refinesP`, `cert_eq_spec`) | translation validation, then a bit-vector model, kernel |
| α, the observation map | per core, outside LiveHD (PicoRV32: pico_proofs `contract3_run3_isa_refinement/commit/`) | `sym_refmap refmap`, an F1 verdict |

## 1. The commit spec

`LIFT.Commit.spec (P : Sem A il xl nb)` is a channel spec (`HDLProof.Theory.Spec`) with one channel
and three events per instruction. Its state `St` is the phase (`fetch`, `mem`, `wb`, `halt`), the
architectural state `a : A`, the instruction word and the load data taken so far.

| event | presents (`Obs`) | takes | next phase |
|---|---|---|---|
| fetch | the pc (`P.pc a`) | the instruction word | mem |
| mem | the access `P.acc a insn`: address, read mask, write mask, write data | the load data | wb |
| wb | the retirement `P.ret a insn ld`: rd, value, trap, next pc | nothing (0) | fetch, or halt on a trap |

- At wb the architectural state becomes `P.next a insn ld`; on a trap it becomes `P.halted`.
- In `halt` no event is allowed.
- A profile gives `Sem`: `pc`, `acc` (the access of a word, `Acc.none` for none), `ret`, `next`,
  `halted`. The load data is an input of `ret` and `next`, so the spec holds no memory.
- `Rec`, `Sem.record`: one instruction's commit record (pc, word, access, load data, retirement);
  `Rec.events` lists its three events.

**The certificate's words** (`Obs.ints`): five integers per event, `[tag, w1, w2, w3, w4]`.

| event | tag | w1 | w2 | w3 | w4 |
|---|---|---|---|---|---|
| fetch | 0 | pc | 0 | 0 | 0 |
| mem | 1 | address | read mask | write mask | write data |
| wb | 2 | rd | value | trap (0 or 1) | next pc |

The response is one word: the instruction word at fetch, the load data at mem, 0 at wb.

**The reference's side** (`View`): a reference state maps to a commit state between instructions
(`View.st`, phase fetch or halt) and gives the word and load data of its next step (`View.ins`).
`View.StepOK`: one step of the reference is `Sem.after` of that word. From it, for every
reference: its run refines the spec (`View.refines`), its annotated trace is its records' events
(`View.annot`), and its stream is its records' words (`View.stream`).

**The memory hypothesis** (`MemIf`, `envMem`): fetches and loads are answered by a memory.
`MemIf` says how a record reads and writes it (`fetch`, `load`, `store`), and `prefetch` whether a
fetch reads the memory before the previous instruction's store. PicoRV32 prefetches: it fetches
the next word while a store is still pending. `MemIf.RecsOK`: each record's word and load data are
the memory's. `MemIf.obeysA_recs`: records with `RecsOK` obey `envMem`.

## 2. The certificate C_P

C_P is the commit spec as a DCERT4 spec certificate. It is written by `certgen`, a small Python
circuit builder (`Shared/commit_cert/certgen.py`: flops, inputs, operators, outputs; it writes the
Lean literal, the `.dcert` through `Compiler.CertIO.renderCert`, and `_io.json`).

| | C_pico (`commit_cert/pico_cp.py`) | C_toy (`Shared/commit_cert/toy_cp.py`) |
|---|---|---|
| flops, in order | ph (2), pc, insn, ld, x1..x31 (32 each) | ph, pc, insn, ld, acc (2 each) |
| inputs | clk (0, unused), rsp (32) | clk, rsp (2) |
| outputs | ok (not halted), tag, o1..o4 | the same |
| literal | `LIFTRVSail.PicoCP.cpDesignCert` (`Pico_Commit_Cert/Lit.lean`) | `LIFT.CommitToy.toyC_designCert` |

`ph` codes the phase: fetch 0, mem 1, wb 2, halt 3. `o1..o4` are `Obs.ints`'s w1..w4.

**C_pico equals the commit step** (`LIFTRVSail/Pico_Commit_Cert/`, lake, Mathlib):
1. `TV.lean`: the reified step is `interpretDesign`'s on C_pico (`F.correct`, translation validation).
2. `Nodes.lean`, `Bind.lean`, `Step.lean` (generated): on encoded states the reified step is a
   bit-vector model, one definition per node (`step_eq`; base lemmas in `Shared/LIFT/CertBV.lean`).
3. `Wires.lean`, `Imm.lean`, `Datapath.lean`: the decoder fields, the register reads, the
   immediates, the ALU, the branch test, the alignment, strobes, lanes and load value.
4. `Agree.lean`: the access and retirement wires are `PicoCommit.sem`'s, by the decoder's cases
   (`wiresOK`).
5. `Out.lean`, `Refines.lean`: phase by phase, the outputs are the event's words and the next
   flops the next state; `refinesP`: C_pico refines the commit spec, one to one (`oneToOneP`);
   `cert_eq_spec`: on every state that is not halted, the same events, words and next state.

`refinesP` assumes two decidable facts of the certificate (`admitsWB`, `specSideOK`). C_pico's spec
facts verdict (`sym_refmap specfacts`) gives both. The gate lines are in
`Pico_Commit_Cert/Audit.lean` (built by name with lake). C_toy is small enough to be evaluated in
the kernel on every state (`CommitToyInterp.lean`, `decide +kernel`).

## 3. The observation map α from RVFI

A core's map is a refinement-map file (`sym_refmap refmap`, `../../lean/tools/proof/sym_refmap.lean`).
The channel and its three slots read the RVFI record. Every cycle where `rvfi_valid` is 0 is a stutter.

```
chan c allow:ok resp:rsp obs:tag,o1,o2,o3,o4 [rank:<rank>/<selector>]
slot c out:rvfi_valid resp:out:c_insn  obs:out:k0,out:c_pc,out:z,out:z,out:z
slot c out:rvfi_valid resp:out:c_rdata obs:out:k1,out:c_addr,out:c_rmask,out:c_wmask,out:c_wdata
slot c out:rvfi_valid resp:out:z       obs:out:k2,out:c_rd,out:c_value,out:c_trap,out:c_pcnext
```

- `k0`, `k1`, `k2` are the constants 0, 1, 2; `z` is 0.
- `c_pc`, `c_insn`: `rvfi_pc_rdata`, `rvfi_insn`.
- `c_addr`, `c_rmask`, `c_wmask`, `c_wdata`, `c_rdata`: `rvfi_mem_*`, data masked by its byte mask.
- `c_rd`, `c_value`: `rvfi_rd_addr`, `rvfi_rd_wdata` (0 for rd 0).
- `c_trap`, `c_pcnext`: `rvfi_trap`, `rvfi_pc_wdata`.
- On a trap, rd, value and the access are 0 (the commit spec retires nothing on a trap).
- `alpha` lines map the core's state to C_P's flops between instructions: phase fetch (halt after a
  trap's report), the pc of the next instruction to be reported, the registers before it, insn and
  ld 0. `init` lines start C_P at pc 0 with every register 0.
- The memory hypothesis is the testbench's: the responses (`c_insn`, `c_rdata`) are the memory's
  (`hED` of `fast_rtl_streams`, with `envInts memIf mem`).

The toy instance (`pass/lean/tools/tests/fixtures/commit_toy/toyI.refmap`) is this map on a toy
core. PicoRV32's (`gen_map_c.py`, `cmap.v` in pico_proofs) adds a ghost register: PicoRV32 writes a
register before it reports the instruction on RVFI, so the map keeps the overwritten value until
the report.
