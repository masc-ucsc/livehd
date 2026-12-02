# LIFT: LiveHD's fast, proved ISA simulators

LIFT (Lean ISA simulator, Fast and Trusted) simulates a RISC-V program at the level of the ISA,
like Spike, not cycle by cycle, like Verilator. Unlike Spike, its meaning is proved:
- route 1 is proved equal to Sail's official RISC-V model, instruction by instruction;
- its PicoRV32 profile is proved against an ISA spec that PicoRV32's RTL is proved to refine with
  stuttering.

So LIFT's event list equals the RTL's with the stutter cycles removed. The goal is to be faster
than Verilator, and as fast as Spike.

Status: each Lean folder holds its first module and its axiom gate. Route 1's reference is in
place: Sail's RISC-V model as executable Lean, with a test oracle (milestone M1,
`RISCV/Sail_Refined_Simulator/Sail`). The proofs come next.

## Layout: one folder per ISA, a generator, and the shared parts

```
pass/ISA/
  Shared/                        prefix LIFT        ISA-independent: byte memory (LIFT.Mem); later events,
                                                    ByteArray pages, program loading, the run loop, traces
  Generator/                     (no prefix yet)    generating an ISA simulator (reference model, fast
                                                    interpreter, proofs) from a formal ISA spec, for any ISA
  RISCV/                                            the RISC-V simulators
    Shared/                      prefix LIFTRV      the RV32 architectural state (LIFTRV.Arch); later decode
                                                    helpers and what both RISC-V routes share
    Sail_Refined_Simulator/      prefix LIFTRVSail  route 1, the main one: Sail's Lean RISC-V model (RV32IMC)
                                                    is the reference; a BitVec model `Arch` is proved equal to
                                                    it, and a fast interpreter `Fast` is proved equal to `Arch`
    RTL_Derived_ILA_Simulator/   prefix LIFTRVIla   route 2: an instruction-level abstraction derived from a
                                                    RISC-V core's certificate, checked against the RTL
  Transaction_Level_Simulator/   prefix LIFTTxn     designs other than CPUs: a spec whose step is one
                                                    transaction (caches, MMUs, crypto cores, FPUs)
```

A further ISA gets its own folder beside `RISCV/` (for example `ARM/`), with its own shared modules
and route folders. Route 2 is per ISA because it derives a model of a core that implements one.
`Generator/` is for what works across ISAs: the first ISA (RISC-V) is built by hand and from
templates, and what proves mechanical is generalized there. Later RISC-V routes get their own
folders under `RISCV/`: a reified spec certificate, block translation, RV64, a timed model.

## Proof policy and trust base

- **LIFT's own theorems are kernel-only.** Each has an `#audit_axioms` line in its prefix's
  `Audit.lean`, which fails the build on any axiom other than `propext`, `Classical.choice` and
  `Quot.sound`.
- **No `bv_decide`:** on this toolchain it needs a native axiom.
- **Facts about an RTL design proved by SAT** (a refinement, an extraction) are named axioms. Each
  records the LRAT proof that LiveHD's verified checker accepted. They are gated where they are used.
- **Tested, not proved:**
  - the RTL → certificate front end (lhd's exporter);
  - the Sail → Lean translation;
  - the Lean compiler and runtime.

## Design consequences of the feasibility probes (milestone M0)

- **Sail's full RISC-V model cannot be executable Lean.** Its `instruction` type has 342
  constructors, above Lean's runtime limit of 243. Route 1 uses a module subset (RV32IMC: 68).
- **Sail's generated model compiles** when generated without `--lean-noncomputable`, including its
  decoder. It runs as a test oracle at about 58k instructions/s. Its state is hash maps and a
  monad, so it is a reference, not the simulator.
- **A certificate's text cannot be decoded inside the kernel.** Every attempt ran out of memory.
  Theorems and named axioms about a certificate name its Lean literal module, not `certOf` of its
  text.
- **Translation validation of a spec certificate of about 1,400 nodes is cheap:** about 36 s, standard axioms.
- **The fast interpreter's shape:**
  - the machine's fields are passed as arguments of a total, tail-recursive loop, so each
    instruction compiles to a jump with no allocation;
  - registers are an `Array UInt32`;
  - memory is `ByteArray` pages;
  - instructions decode into an inductive type;
  - a decode cache is the base for basic blocks;
  - natives are built with `-DNDEBUG`.

  A probe of this shape ran RV32I at 145–206 MIPS, against Spike's 239–324 MIPS and PicoRV32 on
  Verilator at 0.3–1.1 M instructions/s.
- **Sail's model treats memory as present bytes only.** The proofs state that every RAM byte is
  present, rather than patching the runtime.

## Build and tests

- **Prefixes.** Every Lean prefix `.build-proj.sh` can build, and its source root, is listed in
  `formal/lean/Futamura_Projection_Scripts/source_roots.tsv`. The Sail model (`LeanRV32IMC`) and
  its runtime (`Sail`) are lake libraries only. `lean_modules.py`, `.build-proj.sh`,
  `build-opt.sh` and `pass/lean/tools/tests/csimp_gate_check.sh` read it. A new route is one line
  there, plus a `[[lean_lib]]` in `formal/lean/lakefile.toml` for the lake side.
- **`.build-proj.sh`** builds each prefix's `Audit` module and what it imports, with their gate
  lines, and any `sim/*.lean` or `tests/*.lean` under a route.
- **`build-opt.sh`** builds natives. `NO_DEFAULT_ROOTS=1` links a LIFT driver with only its own
  import closure.
- **The quick tier** (`pass/lean/tools/tests/run_tier.sh quick`) covers LIFT's modules through the
  build, the axiom and csimp gates, `no_name_gate.sh`, and the Sail model's text and licences.
- **The full tier** builds the Sail model with lake under its axiom gate. It runs the oracle's
  self-test and the oracle on riscv-tests (`RISCV_TESTS`), and regenerates the model byte for byte
  (`SAIL_ROOT`, `SAIL_RISCV`).

## Rules

- **No firmware or OS image lives in this repository.** Test programs are assembled in Lean at test
  time, or come in through environment variables (`RISCV_TESTS`, `SPIKE`, `SAIL_SIM`).
- **Third-party code:** the generated Sail model is vendored with its BSD-2-Clause licence. lean-sail
  has no licence file, so it is fetched at a pinned commit and patched at build time.
- **Downstream simulator repositories port from LiveHD.** LiveHD never names them
  (`no_name_gate.sh`).
