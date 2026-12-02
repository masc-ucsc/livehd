# LIFT's ISA-independent modules (prefix `LIFT`)

What every ISA's simulators share. Nothing here knows about RISC-V.

## What is here

| module | what |
|---|---|
| `LIFT/Mem.lean` | byte-addressed memory as the reference models see it |
| `LIFT/Audit.lean` | the axiom gate lines of this prefix's theorems |

- `LIFT.Mem` is a function from a byte address (`Nat`) to a byte (`BitVec 8`).
- `Mem.write m a b` writes one byte.
- `Mem.write_same`: reading the written address gives the written byte.
- `Mem.write_other`: reading any other address gives the old byte.

Every memory proof starts from these two lemmas. A fast simulator keeps memory differently
(`ByteArray` pages) and is related to `LIFT.Mem` by a view function.

## Next

| item | for |
|---|---|
| events: a bus request, a commit | the traces both routes emit, compared with the RTL's |
| memory as `ByteArray` pages, with a view to `LIFT.Mem` and its lemmas | every `Fast` simulator |
| program loading on top of `HDLProof.Run.Image` (ELF, `.bin`, `.hex`) | every driver |
| the run loop's shell: stop conditions, counters, checkpoints | every driver |
| trace and commit-log formats | differential runs against Spike and Sail's C emulator |

Each comes when the first route needs it (milestone M2 or later).
