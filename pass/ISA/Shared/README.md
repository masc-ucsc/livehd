# LIFT's ISA-independent modules (prefix `LIFT`)

What every ISA's simulators share. Today: `LIFT/Mem.lean`, byte-addressed memory as the reference
models see it (a function from address to byte, with the read-after-write lemmas), and its gate
`LIFT/Audit.lean`. Next: events (bus requests and commits), memory as `ByteArray` pages with a view
to `LIFT.Mem`, program loading on top of `HDLProof.Run.Image`, the run loop, trace formats. See
`../README.md`.
