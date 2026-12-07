# LiveHD native simulation

`lhd sim` compiles the source files, selects a test from the post-uPass LNAST
and prepares the DUT kernels. The LLVM testbench emitter takes the selected
test roots and prepared DUT descriptors. `--setup-only` writes the native
objects and metadata. `--run-only --workdir DIR` loads them directly.
`--list-tests` reads source declarations so it can report defaults when a DUT
cannot compile.

| Package | Responsibility |
| --- | --- |
| `sim/driver` | Launch the runtime, replay observations, tune simulation and generate fuzz harnesses. |
| `sim/dut` | Choose DUT roots, preserve observed state and prepare kernels with the shared `pass/lnast_llvm` emitter. The descriptor target defines the saved interface and state layout. |
| `sim/tb_llvm` | Lower ordered test effects and runtime parameters to LLVM using uPass ranges and the prepared DUT interfaces. Emit native test objects for normal execution and trace replay. |
| `sim/runtime` | Load the prepared image and execute tests. Bazel packages the executable at `//lhd:lhd_simrt`. |
| `sim/observe` | Resolve observation queries and format replay results. |

`drv.tb.json` identifies the testbench and the DUT stems used by its tests.
Each `<stem>.dut.json` names the DUT's native objects, port widths, state word
offsets and kernel schedule. `--setup-only` can pass its descriptors directly
to the emitter. Disk readers use the saved DUT list to locate and validate
the descriptors.

The native state ABI and array layout live in `//core:sim_native_abi`.
The shared kernel emitter also supports the standalone
`lhd pass lnast-llvm` command.

[`sim/formats`](formats/README.md) lists every simulation file format, native and Lean.

## Integer widths

Testbench integer ranges are inferred or bounded at compile time. Integer
test parameters require explicit types because runtime arguments can override
their defaults. A local whose range cannot be bounded needs a type annotation.
The LLVM carrier and native storage widths preserve the value's logical width
and signedness, including for integers wider than 64 bits.
