# Generating ISA simulators, for any ISA

This folder is for tools that build a proved ISA simulator from a formal ISA spec, for any ISA.
It has no code yet, and no Lean prefix until it has.

## Why a generator

Route 1 for RISC-V has three layers (`../RISCV/Sail_Refined_Simulator/README.md`):
1. Sail's model, the reference;
2. `Arch`, a plain model over `BitVec`, proved equal to Sail per instruction;
3. `Fast`, the simulator over machine words, proved equal to `Arch`.

Much of that work is mechanical:
- `Arch` is Sail's meaning without Sail's machinery. The state monad becomes a state function. The
  hash-map registers become a record. The chain of decode attempts becomes one `match`.
- `Fast` is `Arch` with `BitVec` replaced by machine words, and the state passed as loop arguments.
- The per-instruction proofs follow a few templates. The M0 probe's proof of ADD did.

Sail models exist for RISC-V, Arm (translated from Arm's ASL), CHERI, MIPS and others. A generator
would give each of them a proved simulator.

## What it will do

- **Input:** Sail's Lean output for an ISA (or Sail's own intermediate form), and a profile (which
  extensions, which trap behaviour).
- **Output:**
  - `Arch` and `Fast` as Lean source;
  - the proof scripts: one lemma per instruction, the decoder lemma, the `Fast ⊑ Arch` lemma.
- **Check:** Lean checks every generated proof. The generator itself is not trusted.
- **Form:** a post-processor of Sail's Lean output, or a new Sail backend.

## When

- It starts after RISC-V's route 1 (milestones M2 to M4). That work shows, by hand and from
  templates, which patterns are mechanical.
- An ISA without a formal spec cannot use it. It gets a hand-written `Arch` as its spec, or
  route 2, which derives the model from the RTL and needs no ISA spec.
