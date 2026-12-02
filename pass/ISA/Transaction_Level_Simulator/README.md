# LIFT for designs other than CPUs: transaction-level specs (prefix `LIFTTxn`)

For a cache, an MMU, a crypto core or an FPU, the analogue of an ISA is a spec whose step is one
transaction: the architectural state that persists between transactions, and one step per request
that returns the response (flat memory for a cache, the page-table walk for an MMU, FIPS 180-4's
compression for SHA-256, IEEE-754 for an FPU). Refinement with stuttering links the RTL to it, and
a fast Lean transaction simulator is proved equal to it.

Status: scaffolding. `LIFTTxn/Spec.lean` is the spec shape (`TxnSpec`, `run`, `run_append`);
`LIFTTxn/Audit.lean` gates its theorems. See `../README.md`.
