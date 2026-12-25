# `<stem>.dut.json`: the DUT descriptor

`lhd sim` prepares each design under test (DUT) once: native kernel objects, and this file to
describe them. The file names the objects and the order to call their kernels in. It lists every
input, output, register and memory, and where each one lives in the DUT's state words. The
testbench emitter, the runtime, the checkpoint importer and `lnast_llvm_run` all take the layout
from it.

The file is `<stem>.dut.json` in the simulator directory (`<workdir>/sim/`), beside the objects it
names. `drv.tb.json` ([tb.md](tb.md)) lists the stems its tests use.

This page is written from the code. When the two disagree, the code is right: fix this page.

## Code

| Role | Code |
| --- | --- |
| In memory | `sim::Dut` and `sim::Dut_field` in [`sim/dut/descriptor.hpp`](../dut/descriptor.hpp). |
| Writer | `write_dut`, with `emit_field` for each field, in [`sim/dut/descriptor.cpp`](../dut/descriptor.cpp). `describe_kernels` in [`sim/dut/lnast_sim.cpp`](../dut/lnast_sim.cpp) fills a `Dut` from the kernel emitter's result (`lnast_llvm::Result`). Callers: `emit_sim` (same file) for each DUT of `lhd sim`, and `pass_command` ([`lhd/lhd_kernel_passes.cpp`](../../lhd/lhd_kernel_passes.cpp)) for the standalone kernels (below). |
| Reader | `read_dut`, with `decode` and `read_field`, in the same file. Callers: `lhd_simrt`'s `main` ([`sim/runtime/lhd_sim_llvm_rt.cpp`](../runtime/lhd_sim_llvm_rt.cpp)), `compile_cache_restore_sim_artifact` ([`lhd/lhd_compile_cache.cpp`](../../lhd/lhd_compile_cache.cpp)) and `lnast_llvm_run`'s `main` ([`pass/lnast_llvm/lnast_llvm_run.cpp`](../../pass/lnast_llvm/lnast_llvm_run.cpp)). |
| Users of the layout | The testbench emitter: `Test` in [`sim/tb_llvm/elaborated.cpp`](../tb_llvm/elaborated.cpp) and `Module_gen::emit_dut` in [`sim/tb_llvm/sim_tb_module.cpp`](../tb_llvm/sim_tb_module.cpp). The runtime: `power_on`, `put`, `make_catalog`, `undefined_cb` and the VCD writer (`vcd_begin`, `vcd_sample`). |
| Lean reader | `lhd_ckpt import-lhd` (`readSnapState` in [`pass/lean/tools/sim/lhd_ckpt.lean`](../../pass/lean/tools/sim/lhd_ckpt.lean)) reads `layout_version` (it knows 1) and `fields` (`name`, `kind`, `bits`, `word`, `entries`, and a memory's `stride_bits`) to import a native checkpoint ([ckpt.md](ckpt.md)). It takes where a memory's entries lie from `stride_bits`, never from the rule, and matches each certificate flop and memory to the field whose `name` is its `sim` in the certificate's `_io.json` ([Identity](#identity)). |
| Naming rules | [`graph/sim_names.hpp`](../../graph/sim_names.hpp): the names `pass/lg2lnast` declares a module's registers, memories and instances by, which the Lean exporter also records ([Identity](#identity)). |
| Test | [`sim/dut/descriptor_test.cpp`](../dut/descriptor_test.cpp) |

## Version

`schema_version` is 2 (`dut_schema_version` in [`descriptor.hpp`](../dut/descriptor.hpp)) and `kind`
is `"sim_dut"`. `read_dut` refuses any other value of either, and a file whose `stem` is not the stem
it was asked for.

`layout_version` is the version of the rule that places a memory's entries in state words:
`native_layout_version` in [`core/sim_native_abi.hpp`](../../core/sim_native_abi.hpp), 1 for
today's `Native_array_layout`. Each memory field records its layout as computed by that rule (its
storage width, whether it is packed, its stride and its words), so a reader places entries from the
file without the rule. `read_dut` refuses a `layout_version` other than its own, and a memory whose
recorded layout is not the one the rule gives.

Schema 1, the version before, recorded no layout. Every schema 1 file was laid out by layout 1
(the rule and schema 1 came in the same change), but `read_dut` refuses it rather than re-derive
the layout, with an error that names the missing keys. `lhd sim` writes new descriptors when it
prepares a simulation; in the compile cache (`compile_cache_restore_sim_artifact`) a descriptor that
does not read is a miss.

## Writing

`write_dut` writes one compact JSON object and a newline, atomically
(`file_utils::write_file_atomic`). A file that already holds the same bytes is left untouched. It
refuses a stem that is not a plain file name (empty, `.`, `..`, or holding `/`, `\` or NUL).

## Top-level keys

In the order `write_dut` writes them.

| Key | Type | Meaning |
| --- | --- | --- |
| `schema_version` | number | 2. |
| `kind` | string | `"sim_dut"`. |
| `layout_version` | number | The state layout rule the memories' layouts were computed by: 1 (above). |
| `stem` | string | The file's stem. |
| `module` | string | The DUT's module. A testbench names a DUT by its module or its stem (`resolve_dut_module`). |
| `words` | number | Size of the DUT's state, in 64-bit words. |
| `gate_word` | number | First state word of the activity-gating dirty bits. |
| `gate_bits` | number | Number of dirty bits. 0: the kernels are not gated. |
| `edge` | strings | Edge kernels, in call order. |
| `fall` | strings | Falling-edge kernels, in call order. Empty unless the design has negedge registers or latches open while the clock is high. |
| `settle` | strings | Settle kernels, in call order. |
| `edge_guards` | numbers | Token-region guards: four numbers per `edge` kernel (below). Written only when there are guards. |
| `commit` | string | The rising-edge commit kernel. May be empty. |
| `fall_commit` | string | The falling-edge commit kernel. May be empty. |
| `clocks` | strings | Top inputs that are clocks. A clock has no state word. |
| `sim_init` | string | The simulation-only `initial` program (`$display`, `$value$plusargs`, `$fatal`). The runtime interprets it at each instance's power-on (`run_sv_initial`). Written only when not empty. |
| `objects` | strings | File names of the native objects, in the simulator directory. |
| `fields` | objects | Every input, output, register and memory (below). |
| `undefined_any_word` | number | A state word set non-zero whenever any `undefined` site fires. Written only when there are sites. |
| `checks_on_word` | number | A state word set non-zero at the first clock edge outside reset, from which the checks that are off during reset count. Written only when there are such checks. |
| `undefined` | objects | The sites that can compute an undefined value (below). |

### The kernel schedule

The kernels are functions `void k(uint64_t* state, void**)` over the DUT's state words. One clock
period is (the `Result` comment in [`pass/lnast_llvm/lnast_llvm.hpp`](../../pass/lnast_llvm/lnast_llvm.hpp)):

1. write the inputs;
2. call every `edge` kernel in order (clock low: the next state, memory writes);
3. call `commit` when it is not empty (the rising edge: registers take their next or reset value);
4. call the `fall` kernels, then `fall_commit` (clock high, then the falling edge);
5. call every `settle` kernel in order (clock low again: the outputs, on the new state).

The settle kernels alone settle the outputs on the current state without an edge: at power-on and
after a checkpoint is loaded.

### Activity gating

When `gate_bits` is not 0, kernel number `g`, counting through `edge`, then `fall`, then `settle`,
owns bit `g` of the `gate_bits` dirty bits that start at state word `gate_word`. The caller runs a
kernel only when its bit is set, and clears the bit before the call. The commit kernels always run.
The kernels set bits themselves when they change what another kernel reads. The caller sets every
bit after it wrote state on its own (power-on, a loaded checkpoint), and sets the bits of an
input's `marks` whenever it stores a different value into that input.

### `edge_guards`

A flat array, four numbers per `edge` kernel, in order: `word shift width neg`. A kernel with
`word` -1 is dispatched as usual. A kernel with `word` >= 0 is a token-region kernel: the caller runs
it exactly when bits `[shift, shift + width)` of state word `word` are not all zero (all zero when
`neg` is 1), read right before the call. Its dirty bit is ignored.

## Fields

Each entry of `fields`, keys in the order `emit_field` writes them.

| Key | Type | Meaning |
| --- | --- | --- |
| `name` | string | The field's name, and the field's identity across simulators ([Identity](#identity)). Dots separate hierarchy levels (the VCD writer makes them nested scopes). |
| `bits` | number | Width in bits. For a memory, the width of one entry. |
| `word` | number | First state word. |
| `kind` | number | 0 input, 1 output, 2 register, 3 memory. |
| `sign` | bool | A signed carrier: a negative value is sign-extended to whole words. |
| `entries` | number | A memory's depth. 0 for every other kind. |
| `storage_bits` | number | Memories only: the storage width of one entry (8, 16, 32, or whole 64-bit words). |
| `packed` | bool | Memories only: `true` when entries lie `bits` apart instead of `storage_bits` apart. |
| `stride_bits` | number | Memories only: the bits from one entry's first bit to the next one's: `bits` when `packed`, else `storage_bits`. |
| `state_words` | number | Memories only: the state words the memory takes from `word`. |
| `fill` | number | Power-on value of state without an initializer: 0 zero; 1 unknown, or zero with `sim.init_zero`; 2 unknown. |
| `init` | strings or null | The initial value, as `"0x<hex>"` 64-bit words, low word first. A register has `ceil(bits / 64)` words, sign-extended when `sign`, and so has an input that a test may leave alone but that is not zero then (a hidden activation input). A memory has that many words per entry, entry 0 first. `null` when there is no initializer. |
| `image` | object or null | A memory preloaded from a file (`std.readmemh`, `std.readmemb`): `path`, and `radix` 16 or 2. The runtime reads the file at power-on, so a change to its contents needs no new setup. `null` otherwise. |
| `marks` | numbers | Inputs only, with activity gating: the dirty bits to set when the input changes. Empty otherwise. |

### Identity

A field's `name` is the identity of that input, output, register or memory, and the only one:
`lhd sim --list-signals` prints it after the testbench's instance (`<var>.<name>`), a testbench
names a field by it, and the Lean flow records it. It is composed as:

- a register (flop or latch) of a module: its Q pin's name, else its node's name, else
  `__reg<n>`; a pipeline stage of a register `q`: `q__p<i>`, stage 0 taking `din`; the register a
  memory `m`'s synchronous read port loads: `m__rd<slot>`, the slot counting the memory's port
  blocks that have an address; a memory: its node's name, else `__mem<n>`. The functions are in
  [`graph/sim_names.hpp`](../../graph/sim_names.hpp); `pass/lg2lnast` declares the state under
  them, and the counters `n` are its own;
- a field of an instance: `<instance>.<name>`, the instance named by its node, else `__inst<n>`
  (`pass/lnast_llvm` gives each instance a frame with this prefix; nested: `<a>.<b>.<name>`);
- an input or output: the top's port name.

The Lean exporter writes, in the certificate's `<top>_io.json` (schema 2), each flop's and memory's
`sim`: this name, computed by the same functions on the graph it exports (the header comment of
[`design_io_meta.hpp`](../../pass/lean/Exporter/Frontend/design_io_meta.hpp)), or `null` when that
graph cannot give it (no name: `n` is a counter of lhd sim's lowering). A port's `_io.json` `name`
is this name. A flatten names an instance's state `<instance>.<name>` too, so a certificate of the
flattened design gives the names `lhd sim` gives the hierarchy, for instances whose names are not
empty and have no `\` or backquote. `lhd_ckpt import-lhd` matches by it.

### Where a value lies

- An input, output or register takes `ceil(bits / 64)` whole words from `word`, low word first.
  With `sign`, a negative value fills the unused high bits of its last word with ones (`put`).
- A memory's entry `e` holds `bits` bits, low bits first, from bit `e * stride_bits` of the
  memory, counting from the first bit of word `word`; the memory takes `state_words` words. A
  reader takes these from the file. They are computed by `Native_array_layout(bits, entries)` in
  [`core/sim_native_abi.hpp`](../../core/sim_native_abi.hpp), the rule the kernels and the
  runtime (`put`) use, version `layout_version` 1:
  - an entry's storage width is 8, 16 or 32 bits when `bits` fits, else whole 64-bit words;
  - the memory is packed when the storage width is not `bits` and `entries <= 128 / bits`: then
    entries lie `bits` apart; otherwise they lie one storage width apart;
  - the memory takes `ceil(entries * stride / 64)` words;
  - a width or depth of 0 counts as 1.

### Power-on

`power_on` in [`sim/runtime/lhd_sim_llvm_rt.cpp`](../runtime/lhd_sim_llvm_rt.cpp) sets every word to
zero, then:

- a register or an input with `init` takes it;
- a memory with `image` is read from the file; a memory with `init` takes it;
- any other register or memory with `fill` 0, or `fill` 1 under `sim.init_zero`, stays zero;
- under `sim.unknown_zero`, a register whose name starts with `__unknown` stays zero;
- the rest is drawn from the run's seed and the field's name, never from the layout order.

## `undefined` sites

Each statement that can compute a value the source leaves undefined (a division or remainder by
zero, a memory access outside its array, a read of an `ordering="none"` memory at an address written
in the same cycle), and each assertion of the design, owns one state word. The edge kernels set it
non-zero when that happens, or when the assertion is false. The words are consecutive, in the order of the array. `emit_sim` always asks for
these sites; `sim.warn_undefined` is a run-time switch. After a step, `undefined_cb` clears each
word that is set, and reports its site once. `sim.warn_undefined` turns the reports off, except those
of the assertions.

| Key | Type | Meaning |
| --- | --- | --- |
| `what` | string | What happened, for example `division by zero`. For an assertion its kind (`assert`, `assert_always` or `assume`), with `: ` and its message when it has one. |
| `where` | string | `file:line`, else `module.value`. |
| `word` | number | The site's state word. |
| `fatal` | bool | `true`: an invalid read or a memory collision, which fails the test. Written only when `true`. |

## What `read_dut` checks

An error names the file and the key: `<path>: invalid or missing '<key>' field`.

- The file parses as one JSON object.
- Identity: `stem` is the stem asked for, `kind` is `"sim_dut"`, `schema_version` is 2. Schema 1
  is refused with `schema_version 1 records no state layout (...)`, naming the missing keys; any
  other version with `schema_version <n> is not one this reader knows (2)`.
- `layout_version` is 1; another is refused with
  `layout_version <n> is not a state layout this reader knows (it reads 1)`.
- Required keys: `schema_version`, `kind`, `layout_version`, `stem`, `module`, `words`, `objects`
  and `fields`; in each field `name`, `bits`, `word` and `kind`; in each memory `storage_bits`,
  `packed`, `stride_bits` and `state_words`; in an `image` its `path` and `radix`; in each
  `undefined` site `what`, `where` and `word`. Any other key may be absent: it reads as 0, `false`,
  empty or `null`.
- A memory's `storage_bits`, `packed`, `stride_bits` and `state_words` equal what
  `Native_array_layout(bits, entries)` gives: otherwise
  `memory '<name>': '<key>' is <value>, but layout_version 1 gives <value>`.
- `objects` are plain file names. No name in `edge`, `fall`, `settle`, `clocks` or `objects` is
  empty.
- The gate bits fit inside `words`.
- `edge_guards` has four numbers per `edge` kernel. A guard's `word` is -1, or a state word with
  `shift < 64` and `width <= 64 - shift`.
- `undefined_any_word` and `checks_on_word` are -1 or a state word. Each `undefined` site's `word` is a state word.
- Each field: `bits` is between 1 and 2^32 - 64; `kind` is at most 3; `fill` is at most 2;
  `entries` is not 0 exactly when the field is a memory; `word` is a state word and the field fits
  inside `words`; `image` is on a memory only, with a non-empty path; `init` holds `0x` hex words,
  and a memory's holds `entries` times `ceil(bits / 64)` of them; each mark is below `gate_bits`.

## The standalone kernels: `kernel.dut.json`

`lhd pass lnast-llvm --top T lg:IN --emit-dir sim:OUT` runs the same kernel emitter outside
`lhd sim` (`lnast_llvm::generate`). It writes `OUT/kernel*.llvm.o` and, through `describe_kernels`
and `write_dut`, `OUT/kernel.dut.json`: this format, with stem `kernel` and `module` the top's
name. It has no `sim_init` and no `undefined` sites: the standalone run neither carries `initial`
programs nor instruments undefined values. `lnast_llvm_run OUT CYCLES` reads it with `read_dut` and runs
the kernels with a closed-form stimulus, printing one `TRACE` line per cycle. The tests in
`pass/lnast_llvm/tests/` and their testbench generator `gen_tb.py` read it too.

It replaces `kernel.json`, which `Gen::run` wrote with stream output for `lnast_llvm_run`'s string
scanner: no version, names not escaped, a memory listed among the registers with its whole
footprint as `bits` and no depth. Nothing reads `kernel.json` any more, and nothing writes it.
