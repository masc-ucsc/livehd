# LIFT's RISC-V simulators

| folder | prefix | what |
|---|---|---|
| `Shared/` | `LIFTRV` | the RV32 architectural state (`LIFTRV.Arch`); later what both routes share |
| `Sail_Refined_Simulator/` | `LIFTRVSail` | route 1: Sail's model refined into a fast interpreter, proved |
| `RTL_Derived_ILA_Simulator/` | `LIFTRVIla` | route 2: an instruction-level abstraction derived from a core's RTL |

The link to RTL: Run 3's ISA spec for PicoRV32 (a certificate; PicoRV32's RTL is proved to refine it
with stuttering), re-exported as DCERT4, is the bridge for both routes. See `../README.md`.
