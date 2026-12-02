# Generating ISA simulators, for any ISA

LIFT's RISC-V route 1 has three layers: Sail's model (the reference), `Arch` (a plain model over
`BitVec`, proved equal to Sail instruction by instruction) and `Fast` (the interpreter over machine
words, proved equal to `Arch`). Much of that is mechanical:
- `Arch` is Sail's semantics without Sail's machinery (the state monad becomes a state function,
  hash-map registers a record, the chain of decode tries one `match`);
- `Fast` is `Arch` with `BitVec` replaced by machine words and the state passed as loop arguments;
- the per-instruction proofs follow a few templates (the M0 probe's ADD proof did).

This folder is for the tools that do it for any ISA with a formal spec: Sail models exist for
RISC-V, Arm (from Arm's ASL), CHERI, MIPS and others. Planned: a generator (a post-processor of
Sail's Lean output, or a Sail backend) that emits `Arch`, `Fast` and the proof scripts, which Lean
then checks. It starts after RISC-V's route 1 has shown, by hand and from templates, which patterns
are mechanical. An ISA without a formal spec gets a hand-written `Arch` as its spec, or route 2
(derive the model from the RTL), which needs no ISA spec.

Status: no code yet (no Lean prefix until there is). See `../README.md`.
