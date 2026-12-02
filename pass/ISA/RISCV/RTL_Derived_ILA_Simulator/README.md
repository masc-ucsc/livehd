# LIFT, RISC-V route 2: an instruction-level abstraction derived from the RTL (prefix `LIFTRVIla`)

A core's certificate is run symbolically from a canonical instruction boundary to the next, with
the bus answers as inputs. Each instruction class yields an update function and an exact cycle
count: an instruction-level abstraction (ILA). LiveHD's verified SAT checker proves the classes
equal to the RTL. Lean code is emitted per class and proved equal to the ILA. Route 2 is compared
with route 1 on speed, proof effort and fidelity.

Status: scaffolding. `LIFTRVIla/Expr.lean` is the ILA's expression language and its meaning;
`LIFTRVIla/Audit.lean` gates the route's Lean theorems. See `../README.md` and `../../README.md`.
