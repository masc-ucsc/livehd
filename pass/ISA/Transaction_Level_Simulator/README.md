# LIFT for designs other than CPUs: transaction-level specs (prefix `LIFTTxn`)

A CPU has an ISA. A cache, an MMU, a crypto core or an FPU does not. Its spec is a list of
transactions: one request in, one response out.

## What a spec is

- **State:** only what persists between transactions. Examples: a SHA-256 core's hash words, a
  cache's memory contents, an MMU's `satp` and PMP registers.
- **Step:** one request in, one response out, and the new state.
- **No timing.** The RTL takes as many cycles as it likes. Refinement with stuttering removes the
  cycles that make no progress.
- **Channels:** a request/response block has a request event and a response event. Out-of-order
  tags get one channel each.
- **Environment rules:** what the surrounding design promises (for example, no request while busy).
  They are part of the contract.

## The designs in view

| class | example benchmark | spec state | one transaction | step |
|---|---|---|---|---|
| SHA-256 | secworks sha256 | H[0..7], mode | next(init, mode, block) → digest | FIPS 180-4 compression |
| AES | secworks aes | key, key length | init(key); next(encrypt or decrypt, block) → result | FIPS-197 cipher |
| MMU | CVA6 MMU | satp, mstatus bits, PMP; page tables as the environment | translate(va, access, priv) → (pa, exception); sfence | Sv39 walk |
| uncached access, AMO | HPDcache uncached path | the LR/SC reservation | req(op, addr, operand) → old value | the AMO on memory |
| cache | HPDcache, CORE-ET caches | flat memory | load, store or AMO per requester | memory read or write |
| FPU | Vortex fma and fdiv, CVA6 FPU | none | op(format, rounding, a, b, c, tag) → (result, flags) | IEEE-754 |
| LSU, queues | CVA6 LSU, Vortex FIFOs | memory and a store queue | issue, commit, flush, response, with tags | the youngest older store, else memory |

## How the RTL is linked to a spec

| style | for | how |
|---|---|---|
| boundary checker | one transaction at a time: SHA, AES, AMO, single FP operations | route 2's per-class checker, run per transaction (`runTxnOf`) |
| refinement map | overlapping transactions | `sym_refmap` with a map from RTL state to spec state |
| model checker, as search only | when the invariant is hard to write | rIC3 finds an invariant; LiveHD re-checks it, so the verdict is still F1 |

- **Deep datapaths** (a full SHA round, a multiplier) are split: a small spec per step, plus one
  Lean lemma per algorithm (for example `Sha256.compress_fold`).
- **Pipelined variants.** Proofs that a pipelined design refines the original carry over: if
  pipelined ⊑ original and original ⊑ spec, then pipelined ⊑ spec. A generic composition lemma
  (`HDLProof/Check/RefMapVertical.lean`) is planned for that.

## Fast transaction simulators

- Each spec gets a Lean form over `BitVec` for proofs and a fast form over `UInt32`/`UInt64`.
  Kernel `@[csimp]` lemmas link them.
- `Txn.run` reads request traces in `cert_trace`'s format.
- Expected speed: 10^5 to 10^6 SHA blocks per second, against about 30 on the RTL simulators.

## Order of work

FIFO fixtures, then SHA-256, AES, AMO, MMU, FMA add and subtract, the LSU, and the caches.

## Limits

- Branch predictors change performance only. They have no architectural meaning, so only "the
  variant refines the original" applies to them.
- CVA6's decoder speaks the microarchitecture's vocabulary, not the ISA's.
- Multipliers and dividers are hard for SAT without cut points.
- LiveHD has no bit-precise IEEE-754 spec yet. The choices: a Lean port of SoftFloat checked with
  TestFloat, or HardFloat as a certificate.

## What is here

| module | what |
|---|---|
| `LIFTTxn/Spec.lean` | `TxnSpec σ Req Resp` (a start state and one step per request); `TxnSpec.run`, its meaning on a list of requests; `TxnSpec.run_append`: running two lists one after the other is running their concatenation |
| `LIFTTxn/Audit.lean` | the axiom gate lines of this prefix's theorems |

Next: the FIFO fixtures, then the SHA-256 spec.
