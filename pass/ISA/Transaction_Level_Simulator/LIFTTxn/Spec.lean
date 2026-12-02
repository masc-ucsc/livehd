/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, designs other than CPUs: a spec whose step is one transaction

For a cache, an MMU, a crypto core or an FPU, the analogue of an ISA is a transaction-level spec:
the architectural state that persists between transactions, and one step per request that returns
the response (`pass/ISA/README.md`, "Designs other than CPUs"). `TxnSpec` is that shape and
`TxnSpec.run` its meaning on a list of requests. The benchmark specs (SHA-256, AES, Sv39 walks,
memory with AMOs) and their refinement proofs come later.
-/

namespace LIFTTxn

/-- A transaction-level spec: a start state and one step per request. -/
structure TxnSpec (σ Req Resp : Type) where
  init : σ
  step : σ → Req → σ × Resp

/-- The final state and the responses of a list of requests, from state `s`. -/
def TxnSpec.run {σ Req Resp : Type} (S : TxnSpec σ Req Resp) (s : σ) : List Req → σ × List Resp
  | [] => (s, [])
  | r :: rs =>
    let p := S.step s r
    let q := S.run p.1 rs
    (q.1, p.2 :: q.2)

/-- Running two request lists one after the other is running their concatenation. -/
theorem TxnSpec.run_append {σ Req Resp : Type} (S : TxnSpec σ Req Resp) (s : σ) (a b : List Req) :
    S.run s (a ++ b) = ((S.run (S.run s a).1 b).1, (S.run s a).2 ++ (S.run (S.run s a).1 b).2) := by
  induction a generalizing s with
  | nil => simp [TxnSpec.run]
  | cons r rs ih => simp [TxnSpec.run, ih]

end LIFTTxn
