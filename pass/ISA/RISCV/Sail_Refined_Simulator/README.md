# LIFT, RISC-V route 1: Sail's model refined into a fast interpreter (prefix `LIFTRVSail`)

The main route. Three layers:
1. Sail's Lean RISC-V model (RV32IMC module subset, vendored with its recorded patches) is the
   reference.
2. `Arch`, a total model over `BitVec`, is proved equal to it, instruction by instruction, decoder
   included.
3. `Fast`, the interpreter over machine words, is proved equal to `Arch`.

A `pico` profile emits the events of Run 3's ISA spec for PicoRV32 and is proved against that spec,
which links LIFT to the RTL.

Status: scaffolding. `LIFTRVSail/Profile.lean` defines the profiles (`rv32imc`, `rv32i`, `pico`);
`LIFTRVSail/Audit.lean` gates the route's theorems. Next: the Sail intake (milestone M1), then RV32I
proved (M2). See `../README.md` and `../../README.md`.
